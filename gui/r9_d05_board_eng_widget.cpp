// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d05_board_eng_widget.h"

#include "core/board_panel.h"
#include "core/board_panel_registry.h"
#include "core/bounded_json.h"

#include <QCheckBox>
#include <QCloseEvent>
#include <QColor>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPointF>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QStringList>
#include <QTabWidget>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTimer>
#include <QVBoxLayout>
#include <QVector>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <termios.h>
#include <unistd.h>
#endif

namespace octool { namespace gui {

namespace {

constexpr std::size_t kMaxRomFileBytes = 64u * 1024u * 1024u; // 64 MiB upper bound

QString hexByteQ(std::uint8_t v) {
    return QStringLiteral("0x%1").arg(static_cast<unsigned>(v), 2, 16, QLatin1Char('0'));
}

QString hexWordQ(std::uint16_t v) {
    return QStringLiteral("0x%1").arg(static_cast<unsigned>(v), 4, 16, QLatin1Char('0'));
}

QString hexDwordQ(std::uint32_t v) {
    return QStringLiteral("0x%1").arg(static_cast<unsigned>(v), 8, 16, QLatin1Char('0'));
}

QStringList splitNonEmptyTokens(const QString &text) {
    QString normalized = text;
    normalized.replace(QLatin1Char(','), QLatin1Char(' '));
    normalized.replace(QLatin1Char(';'), QLatin1Char(' '));
    normalized.replace(QLatin1Char('\t'), QLatin1Char(' '));
    normalized.replace(QLatin1Char('\r'), QLatin1Char(' '));
    normalized.replace(QLatin1Char('\n'), QLatin1Char(' '));
    const QStringList raw = normalized.split(QLatin1Char(' '));
    QStringList out;
    for (int i = 0; i < raw.size(); ++i) {
        const QString item = raw.at(i).trimmed();
        if (!item.isEmpty()) out.push_back(item);
    }
    return out;
}

bool parseUIntToken(const QString &text,
                    std::uint64_t maxVal,
                    std::uint64_t &out,
                    bool defaultHex) {
    out = 0;
    const QString s = text.trimmed();
    if (s.isEmpty() || s.startsWith(QLatin1Char('-'))) return false;
    int base = defaultHex ? 16 : 10;
    QString digits = s;
    if (s.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)) {
        base = 16;
        digits = s.mid(2);
    }
    if (digits.isEmpty()) return false;
    bool ok = false;
    const qulonglong val = digits.toULongLong(&ok, base);
    if (!ok || static_cast<std::uint64_t>(val) > maxVal) return false;
    out = static_cast<std::uint64_t>(val);
    return true;
}

bool parseHexByteList(const QString &text, std::vector<std::uint8_t> &out) {
    out.clear();
    const QStringList tokens = splitNonEmptyTokens(text);
    for (int i = 0; i < tokens.size(); ++i) {
        std::uint64_t v = 0;
        if (!parseUIntToken(tokens.at(i), 0xFFu, v, true)) return false;
        out.push_back(static_cast<std::uint8_t>(v));
    }
    return true;
}

bool parseDoubleList(const QString &text, std::vector<double> &out) {
    out.clear();
    const QStringList tokens = splitNonEmptyTokens(text);
    for (int i = 0; i < tokens.size(); ++i) {
        bool ok = false;
        const double v = tokens.at(i).toDouble(&ok);
        if (!ok || !std::isfinite(v)) return false;
        out.push_back(v);
    }
    return !out.empty();
}

QString formatByteVectorHex(const std::vector<std::uint8_t> &bytes) {
    QStringList parts;
    parts.reserve(static_cast<int>(bytes.size()));
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        parts.push_back(hexByteQ(bytes[i]));
    }
    return parts.join(QLatin1Char(' '));
}

bool readBoundedBinaryFile(const QString &path,
                           std::vector<std::uint8_t> &out,
                           std::size_t maxBytes,
                           QString *errorOut) {
    out.clear();
    if (errorOut) errorOut->clear();
    if (path.isEmpty()) {
        if (errorOut) *errorOut = QStringLiteral("Empty file path");
        return false;
    }
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (errorOut) *errorOut = f.errorString();
        return false;
    }
    const qint64 sz = f.size();
    if (sz < 0 || static_cast<std::size_t>(sz) > maxBytes) {
        if (errorOut) *errorOut = QStringLiteral("File exceeds bounded maximum size");
        return false;
    }
    const QByteArray bytes = f.read(static_cast<qint64>(maxBytes) + 1);
    if (static_cast<std::size_t>(bytes.size()) > maxBytes) {
        if (errorOut) *errorOut = QStringLiteral("File exceeds bounded maximum size");
        return false;
    }
    out.resize(static_cast<std::size_t>(bytes.size()));
    if (!out.empty()) {
        std::copy(bytes.constBegin(), bytes.constEnd(),
                  reinterpret_cast<char *>(out.data()));
    }
    return true;
}

bool writeBinaryFile(const QString &path,
                     const std::vector<std::uint8_t> &data,
                     QString *errorOut) {
    if (errorOut) errorOut->clear();
    if (path.isEmpty()) {
        if (errorOut) *errorOut = QStringLiteral("Empty output path");
        return false;
    }
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (errorOut) *errorOut = f.errorString();
        return false;
    }
    const qint64 expected = static_cast<qint64>(data.size());
    const qint64 written = data.empty()
                               ? 0
                               : f.write(reinterpret_cast<const char *>(data.data()), expected);
    f.close();
    if (written != expected) {
        if (errorOut) *errorOut = QStringLiteral("Short write");
        return false;
    }
    return true;
}

std::string mapSubcommandToS02bAction(const std::string &name) {
    if (name.compare(0, 5, "s02b-") == 0) return name;
    if (name == "ecsmb") return "s02b-ecsmbus";
    if (name == "pchsmb") return "s02b-pch-smbus";
    if (name == "nct-sio") return "s02b-nct-sio";
    if (name == "peci") return "s02b-peci";
    if (name == "sbrmi") return "s02b-sbrmi";
    if (name == "clkgen") return "s02b-clkgen";
    if (name == "fivr") return "s02b-fivr-vtargets";
    if (name == "ezvalues") return "s02b-ezvalues";
    if (name == "bios-cap") return "s02b-bios-cap";
    if (name == "legacy-vrm" || name == "rawvrm-sa") return "s02b-rawvrm-sa";
    if (name == "vrmread-sa") return "s02b-vrmread-sa";
    if (name == "ir3520-pch") return "s02b-ir3520-pch";
    if (name == "zenith-soc-vrm") return "s02b-zenith-soc-vrm";
    if (name == "mps2971") return "s02b-mps2971";
    if (name == "usb-osc") return "s02b-usb-osc";
    if (name == "osc-clamp") return "s02b-osc-clamp";
    if (name == "get-ac-ll") return "s02b-get-ac-ll";
    if (name == "slipstream-ec") return "s02b-slipstream-ec";
    if (name == "flashec" || name == "flashec-mock") return "s02b-flashec-mock";
    return name;
}

bool decodeS02bOfflineCapture(const QString &jsonText,
                              core::BoardPanelResult &resultOut,
                              QString *errorOut) {
    resultOut = core::BoardPanelResult();
    if (errorOut) errorOut->clear();
    const std::string utf8 = jsonText.toUtf8().toStdString();
    try {
        core::capture_json::Parser parser(utf8, core::BoardPanelCaptureMaxBytes, 8192u);
        const core::capture_json::Json root = parser.parse();
        core::capture_json::check(root.kind == core::capture_json::Json::Object,
                                  "Capture root must be a JSON object");

        std::string board = "global";
        if (root.has("board")) {
            const core::capture_json::Json &b = root.at("board");
            core::capture_json::check(b.kind == core::capture_json::Json::String,
                                      "Capture 'board' must be a string");
            board = b.text;
        }
        core::capture_json::check(board == "global",
                                  "D05 capture expects board='global'");

        std::string rawAction;
        if (root.has("action")) {
            const core::capture_json::Json &a = root.at("action");
            core::capture_json::check(a.kind == core::capture_json::Json::String,
                                      "Capture 'action' must be a string");
            rawAction = a.text;
        } else if (root.has("subcommand")) {
            const core::capture_json::Json &a = root.at("subcommand");
            core::capture_json::check(a.kind == core::capture_json::Json::String,
                                      "Capture 'subcommand' must be a string");
            rawAction = a.text;
        }
        core::capture_json::check(!rawAction.empty(),
                                  "Capture requires 'action' or 'subcommand'");

        const std::string mapped = mapSubcommandToS02bAction(rawAction);
        const core::PanelAction *hit = core::findPanelActionInTable(
            core::r84S02bActions(), "global", mapped);
        core::capture_json::check(hit != nullptr, "Unknown D05/S02b capture action");

        core::capture_json::Json emptyInputs;
        emptyInputs.kind = core::capture_json::Json::Object;
        const core::capture_json::Json &inputs = root.has("inputs") ? root.at("inputs") : emptyInputs;
        core::capture_json::check(inputs.kind == core::capture_json::Json::Object,
                                  "Capture 'inputs' must be a JSON object");

        resultOut.board = board;
        resultOut.action = mapped;
        hit->decode(inputs, resultOut, nullptr);
        if (resultOut.error != 0) {
            if (errorOut) *errorOut = QString::fromStdString(resultOut.detail);
            return false;
        }
        return true;
    } catch (const std::invalid_argument &ex) {
        resultOut.error = -EINVAL;
        resultOut.detail = ex.what();
        if (errorOut) *errorOut = QString::fromStdString(resultOut.detail);
        return false;
    }
}

QWidget *wrapInScrollArea(QWidget *inner, QWidget *parent) {
    auto *scroll = new QScrollArea(parent);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidget(inner);
    return scroll;
}

// ---------------------------------------------------------------------------
// Live Transport Adapters (Constructed Lazily; ZERO Constructor Hardware I/O)
// ---------------------------------------------------------------------------

class LiveEcSmbusAdapter final : public core::IR84EcSmbusTransport {
public:
    LiveEcSmbusAdapter(core::R8SmbusI2cTransport *smbus,
                       core::R8EcSmbusTransport *concrete,
                       core::R8EcTransport *ec,
                       core::R8Clock *clock)
        : smbus_(smbus), concrete_(concrete), ec_(ec), clock_(clock) {}

    int readByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out) override {
        out = 0u;
        return smbus_ ? smbus_->readByte(addr, cmd, out) : -ENODEV;
    }
    int writeByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val) override {
        return smbus_ ? smbus_->writeByte(addr, cmd, val) : -ENODEV;
    }
    int readWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t &out) override {
        out = 0u;
        return smbus_ ? smbus_->readWord(addr, cmd, out) : -ENODEV;
    }
    int writeWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t val) override {
        return smbus_ ? smbus_->writeWord(addr, cmd, val) : -ENODEV;
    }
    int readBlock(std::uint8_t addr, std::uint8_t cmd, std::uint8_t count,
                  std::vector<std::uint8_t> &out) override {
        out.clear();
        if (!smbus_) return -ENODEV;
        const std::size_t n = (count == 0u) ? 1u : static_cast<std::size_t>(count);
        out.assign(n, 0u);
        if (concrete_) {
            return concrete_->readSmbusBlock(addr, cmd, out.data(), out.size());
        }
        return smbus_->readBlock(addr, &cmd, 1u, out.data(), out.size());
    }
    int writeBlock(std::uint8_t addr, std::uint8_t cmd,
                   const std::vector<std::uint8_t> &data, std::uint8_t count) override {
        if (!smbus_) return -ENODEV;
        const std::size_t n = std::min<std::size_t>(data.size(), static_cast<std::size_t>(count));
        if (n == 0u) return -EINVAL;
        if (concrete_) {
            return concrete_->writeSmbusBlock(addr, cmd, data.data(), n);
        }
        return smbus_->writeBlock(addr, &cmd, 1u, data.data(), n);
    }
    int readBlockProcess(std::uint8_t addr, std::uint8_t cmd,
                         const std::vector<std::uint8_t> &txData, std::uint8_t count,
                         std::vector<std::uint8_t> &rxOut) override {
        rxOut.clear();
        core::R8EcTransport *ec = activeEc();
        core::R8Clock *clk = activeClk();
        if (!ec || !clk) return smbus_ ? -EOPNOTSUPP : -ENODEV;
        return core::r84EcSmbusBlockProcess(*ec, *clk, addr, cmd, txData, count, rxOut);
    }
    int writeBlockProcess(std::uint8_t addr, std::uint8_t cmd,
                          const std::vector<std::uint8_t> &txData, std::uint8_t count,
                          std::vector<std::uint8_t> &rxOut) override {
        rxOut.clear();
        core::R8EcTransport *ec = activeEc();
        core::R8Clock *clk = activeClk();
        if (!ec || !clk) return smbus_ ? -EOPNOTSUPP : -ENODEV;
        return core::r84EcSmbusBlockProcess(*ec, *clk, addr, cmd, txData, count, rxOut);
    }
    int processCallRead(std::uint8_t addr, std::uint8_t cmd, std::uint16_t writeVal,
                        std::uint16_t &readOut) override {
        readOut = 0u;
        core::R8EcTransport *ec = activeEc();
        core::R8Clock *clk = activeClk();
        if (!ec || !clk) return smbus_ ? -EOPNOTSUPP : -ENODEV;
        return core::r84EcSmbusProcessCall(*ec, *clk, addr, cmd, writeVal, readOut);
    }
    int processCallWrite(std::uint8_t addr, std::uint8_t cmd, std::uint16_t writeVal,
                         std::uint16_t &readOut) override {
        readOut = 0u;
        core::R8EcTransport *ec = activeEc();
        core::R8Clock *clk = activeClk();
        if (!ec || !clk) return smbus_ ? -EOPNOTSUPP : -ENODEV;
        return core::r84EcSmbusProcessCall(*ec, *clk, addr, cmd, writeVal, readOut);
    }
    int quickRead(std::uint8_t addr) override {
        core::R8EcTransport *ec = activeEc();
        core::R8Clock *clk = activeClk();
        if (ec && clk) return core::r84EcSmbusQuickRead(*ec, *clk, addr);
        if (!smbus_) return -ENODEV;
        return (smbus_->probeAddress(addr) == core::R8BusProbeStatus::Hit) ? 0 : -ENXIO;
    }
    int quickWrite(std::uint8_t addr) override {
        core::R8EcTransport *ec = activeEc();
        core::R8Clock *clk = activeClk();
        if (ec && clk) return core::r84EcSmbusQuickWrite(*ec, *clk, addr);
        if (!smbus_) return -ENODEV;
        return (smbus_->probeAddress(addr) == core::R8BusProbeStatus::Hit) ? 0 : -ENXIO;
    }
    int receiveByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out) override {
        out = 0u;
        core::R8EcTransport *ec = activeEc();
        core::R8Clock *clk = activeClk();
        if (!ec || !clk) return smbus_ ? -EOPNOTSUPP : -ENODEV;
        return core::r84EcSmbusReceiveByte(*ec, *clk, addr, cmd, out);
    }
    int sendByte(std::uint8_t addr, std::uint8_t cmd) override {
        core::R8EcTransport *ec = activeEc();
        core::R8Clock *clk = activeClk();
        if (!ec || !clk) return smbus_ ? -EOPNOTSUPP : -ENODEV;
        return core::r84EcSmbusSendByte(*ec, *clk, addr, cmd);
    }

private:
    core::R8EcTransport *activeEc() const {
        if (concrete_) return &concrete_->ec();
        return ec_;
    }
    core::R8Clock *activeClk() const {
        if (concrete_) return &concrete_->ec().clock();
        return clock_;
    }

    core::R8SmbusI2cTransport *smbus_;
    core::R8EcSmbusTransport *concrete_;
    core::R8EcTransport *ec_;
    core::R8Clock *clock_;
};

bool isAmdHostPlatformD05(const core::R9LiveTransportBundle &bundle) {
    if (!bundle.lowLevel) return false;
    std::uint32_t idReg = 0u;
    if (bundle.lowLevel->pciRead(0u, 0u, 0u, 0x00u, 4, idReg) != 0) {
        return false;
    }
    const std::uint16_t vendor = static_cast<std::uint16_t>(idReg & 0xFFFFu);
    return (vendor == 0x1022u || vendor == 0x1002u);
}

// Per ELF SIO::SIO (0x4c399f..0x4c3a33): auto-probe PCI 0:0.0 for AMD 1022:14B5 / 1022:14D8
// (and AM5 Phoenix 1022:14E8) to enable the Nuvoton SIO AMD quirk automatically.
bool detectAmdSioQuirkD05(core::R8LowLevelBus &bus) {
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

class LivePchSmbusAdapter final : public core::IR84PchSmbusTransport {
public:
    LivePchSmbusAdapter(core::R8SmbusI2cTransport *smbus,
                        core::R8MbSmbTransport *mbSmbConcrete,
                        core::R8LowLevelBus *lowLevel,
                        core::R8AmdFchSmbTransport *amdFchConcrete = nullptr,
                        bool isIntelPch = true,
                        const char *busLabel = "pch")
        : smbus_(smbus),
          mbSmbConcrete_(mbSmbConcrete),
          lowLevel_(lowLevel),
          amdFchConcrete_(amdFchConcrete),
          isIntelPch_(isIntelPch),
          busLabel_(busLabel ? busLabel : "pch") {}

    const char *busLabel() const { return busLabel_; }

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
        out = 0u;
        return smbus_ ? smbus_->readByte(addr, cmd, out) : -ENODEV;
    }
    int writeByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val) override {
        return smbus_ ? smbus_->writeByte(addr, cmd, val) : -ENODEV;
    }
    int readWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t &out) override {
        out = 0u;
        return smbus_ ? smbus_->readWord(addr, cmd, out) : -ENODEV;
    }
    int writeWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t val) override {
        return smbus_ ? smbus_->writeWord(addr, cmd, val) : -ENODEV;
    }
    int readBlock(std::uint8_t addr, std::uint8_t cmd, std::uint8_t count,
                  std::vector<std::uint8_t> &out) override {
        out.clear();
        if (!smbus_) return -ENODEV;
        const std::size_t n = (count == 0u) ? 1u : static_cast<std::size_t>(count);
        out.assign(n, 0u);
        return smbus_->readBlock(addr, &cmd, 1u, out.data(), out.size());
    }
    int writeBlock(std::uint8_t addr, std::uint8_t cmd,
                   const std::vector<std::uint8_t> &data, std::uint8_t count) override {
        if (!smbus_) return -ENODEV;
        const std::size_t n = std::min<std::size_t>(data.size(), static_cast<std::size_t>(count));
        if (n == 0u) return -EINVAL;
        return smbus_->writeBlock(addr, &cmd, 1u, data.data(), n);
    }
    int readBlockProcess(std::uint8_t addr, std::uint8_t cmd,
                         const std::vector<std::uint8_t> &txData, std::uint8_t count,
                         std::vector<std::uint8_t> &rxOut) override {
        rxOut.clear();
        if (!isIntelPch_ || !lowLevel_) return smbus_ ? -EOPNOTSUPP : -ENODEV;
        return core::r84PchSmbusBlockProcess(*lowLevel_, endpoint(), addr, cmd, txData, count, rxOut);
    }
    int writeBlockProcess(std::uint8_t addr, std::uint8_t cmd,
                          const std::vector<std::uint8_t> &txData, std::uint8_t count,
                          std::vector<std::uint8_t> &rxOut) override {
        rxOut.clear();
        if (!isIntelPch_ || !lowLevel_) return smbus_ ? -EOPNOTSUPP : -ENODEV;
        return core::r84PchSmbusBlockProcess(*lowLevel_, endpoint(), addr, cmd, txData, count, rxOut);
    }
    int processCallRead(std::uint8_t addr, std::uint8_t cmd, std::uint16_t writeVal,
                        std::uint16_t &readOut) override {
        readOut = 0u;
        if (!isIntelPch_ || !lowLevel_) return smbus_ ? -EOPNOTSUPP : -ENODEV;
        return core::r84PchSmbusProcessCall(*lowLevel_, endpoint(), addr, cmd, writeVal, readOut);
    }
    int processCallWrite(std::uint8_t addr, std::uint8_t cmd, std::uint16_t writeVal,
                         std::uint16_t &readOut) override {
        readOut = 0u;
        if (!isIntelPch_ || !lowLevel_) return smbus_ ? -EOPNOTSUPP : -ENODEV;
        return core::r84PchSmbusProcessCall(*lowLevel_, endpoint(), addr, cmd, writeVal, readOut);
    }
    int quickRead(std::uint8_t addr) override {
        if (isIntelPch_ && lowLevel_) return core::r84PchSmbusQuick(*lowLevel_, endpoint(), addr, true);
        if (!smbus_) return -ENODEV;
        core::R8BusStatus diag;
        const core::R8BusProbeStatus st = smbus_->probeAddress(addr, &diag);
        if (st == core::R8BusProbeStatus::Hit) return 0;
        if (st == core::R8BusProbeStatus::Miss) return -ENXIO;
        return (diag.error != 0) ? diag.error : -EIO;
    }
    int quickWrite(std::uint8_t addr) override {
        if (isIntelPch_ && lowLevel_) return core::r84PchSmbusQuick(*lowLevel_, endpoint(), addr, false);
        return smbus_ ? -EOPNOTSUPP : -ENODEV;
    }
    int receiveByte(std::uint8_t addr, std::uint8_t &out) override {
        out = 0u;
        if (isIntelPch_ && lowLevel_) {
            return core::r84PchSmbusReceiveByte(*lowLevel_, endpoint(), addr, out);
        }
        if (amdFchConcrete_) {
            return amdFchConcrete_->txRx(addr, nullptr, 0u, &out, 1u);
        }
        return smbus_ ? -EOPNOTSUPP : -ENODEV;
    }
    int sendByte(std::uint8_t addr, std::uint8_t cmd) override {
        if (isIntelPch_ && lowLevel_) {
            return core::r84PchSmbusSendByte(*lowLevel_, endpoint(), addr, cmd);
        }
        if (amdFchConcrete_) {
            return amdFchConcrete_->txRx(addr, &cmd, 1u, nullptr, 0u);
        }
        return smbus_ ? smbus_->writeBlock(addr, &cmd, 1u, nullptr, 0u) : -ENODEV;
    }
    int i2cRead(std::uint8_t addr, std::uint8_t cmd, std::uint16_t len,
                std::vector<std::uint8_t> &out) override {
        out.clear();
        if (isIntelPch_ && lowLevel_) {
            const std::uint16_t ioBase = mbSmbConcrete_
                                             ? mbSmbConcrete_->config().ioBase
                                             : core::R8MbSmbConfig::DefaultIoBase;
            return core::r84PchSmbusI2cReadBounded(*lowLevel_, ioBase, addr, cmd, len, out);
        }
        if (!isIntelPch_ && !amdFchConcrete_ && smbus_) {
            const std::uint8_t n = static_cast<std::uint8_t>(std::min<std::uint16_t>(len, 32u));
            return readBlock(addr, cmd, n, out);
        }
        return smbus_ ? -EOPNOTSUPP : -ENODEV;
    }

private:
    core::R84PchSmbusBusEndpoint endpoint() const {
        core::R84PchSmbusBusEndpoint ep;
        if (mbSmbConcrete_) {
            ep.useMmio = (mbSmbConcrete_->config().accessMode == core::R8MbSmbAccessMode::Mmio);
            ep.ioBase = mbSmbConcrete_->config().ioBase;
            ep.mmioBase = mbSmbConcrete_->config().mmioBase;
        }
        return ep;
    }

    core::R8SmbusI2cTransport *smbus_;
    core::R8MbSmbTransport *mbSmbConcrete_;
    core::R8LowLevelBus *lowLevel_;
    core::R8AmdFchSmbTransport *amdFchConcrete_;
    bool isIntelPch_;
    const char *busLabel_;
};

class LiveLegacyVrmAdapter final : public core::IR84LegacyVrmBackend {
public:
    LiveLegacyVrmAdapter(core::R8EcTransport *ec,
                         core::R8SmbusI2cTransport *ecSmbus,
                         int vrmCode,
                         std::uint8_t addr)
        : ec_(ec), ecSmbus_(ecSmbus), vrmCode_(vrmCode), addr_(addr) {}

    void setConfig(int vrmCode, std::uint8_t addr) {
        vrmCode_ = vrmCode;
        addr_ = addr;
    }

    int checkVrmCode() const override { return vrmCode_; }

    core::R84LegacyVrmType detectType() const override {
        switch (vrmCode_) {
        case 1: return core::R84LegacyVrmType::Vrm1405;
        case 4: return core::R84LegacyVrmType::Vrm2971;
        case 5: return core::R84LegacyVrmType::Vrm6926;
        case 6: return core::R84LegacyVrmType::Vrm132;
        default: return core::R84LegacyVrmType::Unknown;
        }
    }

    int readStatusTable(std::vector<std::pair<std::string, std::uint32_t>> &out) override {
        out.clear();
        if (!ecSmbus_) return -ENODEV;
        const std::size_t count = core::R84ZenithSocVrmController::kStatusItemCount;
        out.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            std::uint8_t val = 0u;
            const int rc = ecSmbus_->readByte(addr_, static_cast<std::uint8_t>(i), val);
            if (rc != 0) {
                out.clear();
                return rc;
            }
            char nameBuf[32];
            std::snprintf(nameBuf, sizeof(nameBuf), "REG_0x%02X", static_cast<unsigned>(i));
            out.push_back(std::make_pair(std::string(nameBuf), static_cast<std::uint32_t>(val)));
        }
        return 0;
    }

    int writeStatusEntry(std::size_t index, std::uint32_t value) override {
        if (!ecSmbus_) return -ENODEV;
        if (index >= core::R84ZenithSocVrmController::kStatusItemCount || value > 0xFFu) {
            return -EINVAL;
        }
        return ecSmbus_->writeByte(addr_,
                                   static_cast<std::uint8_t>(index),
                                   static_cast<std::uint8_t>(value));
    }

    int readSaTelemetry(core::R84VrmTelemetry &out) override {
        out = core::R84VrmTelemetry();
        if (!ecSmbus_) return -ENODEV;
        if (vrmCode_ == 5) {
            std::uint16_t r8b = 0, r8c = 0, r96 = 0, r8d = 0, r88 = 0, r89 = 0, r97 = 0;
            int rc = ecSmbus_->readWord(addr_, 0x8Bu, r8b);
            if (rc == 0) rc = ecSmbus_->readWord(addr_, 0x8Cu, r8c);
            if (rc == 0) rc = ecSmbus_->readWord(addr_, 0x96u, r96);
            if (rc == 0) rc = ecSmbus_->readWord(addr_, 0x8Du, r8d);
            if (rc == 0) rc = ecSmbus_->readWord(addr_, 0x88u, r88);
            if (rc == 0) rc = ecSmbus_->readWord(addr_, 0x89u, r89);
            if (rc == 0) rc = ecSmbus_->readWord(addr_, 0x97u, r97);
            if (rc != 0) return rc;
            out = core::R84VrmReadSaController::computeVrm6926Telemetry(
                r8b, static_cast<std::int16_t>(r8c), r96, r8d, r88, r89, r97);
            return 0;
        }
        if (vrmCode_ == 6) {
            // Matches ELF vrm132::get_{v,i,p,t,vin,iin,pin} (0x3be380..0x3be592): Page 7 regs
            // 0x16 (Vout), 0x18 (Iout), 0x2C (Pout), 0x1A (Temp), 0x10 (Vin), 0x12 (Iin), 0x2E (Pin).
            std::uint16_t rV = 0u, rI = 0u, rP = 0u, rT = 0u, rVin = 0u, rIin = 0u, rPin = 0u;
            int rc = ecSmbus_->writeByte(addr_, 0xFFu, 7u);
            if (rc == 0) rc = ecSmbus_->readWord(addr_, 0x16u, rV);
            if (rc == 0) rc = ecSmbus_->readWord(addr_, 0x18u, rI);
            if (rc == 0) rc = ecSmbus_->readWord(addr_, 0x2Cu, rP);
            if (rc == 0) rc = ecSmbus_->readWord(addr_, 0x1Au, rT);
            if (rc == 0) rc = ecSmbus_->readWord(addr_, 0x10u, rVin);
            if (rc == 0) rc = ecSmbus_->readWord(addr_, 0x12u, rIin);
            if (rc == 0) rc = ecSmbus_->readWord(addr_, 0x2Eu, rPin);
            if (rc != 0) return rc;
            out = core::R84VrmReadSaController::computeVrm132Telemetry(
                rV, rI, rP, rT, rVin, rIin, rPin);
            return 0;
        }
        std::uint8_t rv = 0, ri = 0, rt = 0, rvin = 0, riin = 0;
        int rc = ecSmbus_->readByte(addr_, 0x8Bu, rv);
        if (rc == 0) rc = ecSmbus_->readByte(addr_, 0x8Cu, ri);
        if (rc == 0) rc = ecSmbus_->readByte(addr_, 0x8Du, rt);
        if (rc == 0) rc = ecSmbus_->readByte(addr_, 0x88u, rvin);
        if (rc == 0) rc = ecSmbus_->readByte(addr_, 0x89u, riin);
        if (rc != 0) return rc;
        out = core::R84VrmReadSaController::computeVrm1405Telemetry(rv, ri, rt, rvin, riin);
        return 0;
    }

    int mps2971SetLoadline(int level1To8) override {
        if (!ec_ || !ecSmbus_) return -ENODEV;
        LiveEcSmbusAdapter adapter(ecSmbus_, nullptr, ec_, nullptr);
        core::R84Mps2971Controller ctrl(*ec_, adapter, vrmCode_, addr_);
        return ctrl.setLoadline(level1To8, true);
    }
    int mps2971SetVcoreMv(int mv1To2000) override {
        if (!ec_ || !ecSmbus_) return -ENODEV;
        LiveEcSmbusAdapter adapter(ecSmbus_, nullptr, ec_, nullptr);
        core::R84Mps2971Controller ctrl(*ec_, adapter, vrmCode_, addr_);
        return ctrl.setVcoreMv(mv1To2000, true);
    }
    int mps2971DisableOcp() override {
        if (!ec_ || !ecSmbus_) return -ENODEV;
        LiveEcSmbusAdapter adapter(ecSmbus_, nullptr, ec_, nullptr);
        core::R84Mps2971Controller ctrl(*ec_, adapter, vrmCode_, addr_);
        return ctrl.disableOcp();
    }
    int mps2971DisableOtp() override {
        if (!ec_ || !ecSmbus_) return -ENODEV;
        LiveEcSmbusAdapter adapter(ecSmbus_, nullptr, ec_, nullptr);
        core::R84Mps2971Controller ctrl(*ec_, adapter, vrmCode_, addr_);
        return ctrl.disableOtp();
    }

private:
    core::R8EcTransport *ec_;
    core::R8SmbusI2cTransport *ecSmbus_;
    int vrmCode_;
    std::uint8_t addr_;
};

#if defined(__linux__)
// Linux /dev/ttyACM* USB Oscilloscope adapter (Artery AT32 VID 0x2E3C / PID 0x5740).
// ZERO I/O in constructor; cleanly returns -ENODEV when absent (H03: NEVER exit(0)!).
class LiveLinuxUsbOscAdapter final : public core::IR84UsbOscTransport {
public:
    LiveLinuxUsbOscAdapter() : fd_(-1) {}
    LiveLinuxUsbOscAdapter(const LiveLinuxUsbOscAdapter &) = delete;
    LiveLinuxUsbOscAdapter &operator=(const LiveLinuxUsbOscAdapter &) = delete;
    ~LiveLinuxUsbOscAdapter() override { (void)closePort(); }

    int probeComPort(int &portOut) override {
        portOut = 0xFF;
        DIR *dir = ::opendir("/sys/class/tty");
        if (!dir) return -ENODEV;
        struct dirent *ent = nullptr;
        while ((ent = ::readdir(dir)) != nullptr) {
            const std::string name(ent->d_name);
            if (name.compare(0u, 6u, "ttyACM") != 0) continue;
            const std::string suffix = name.substr(6u);
            bool allDigits = !suffix.empty();
            for (std::size_t i = 0; i < suffix.size(); ++i) {
                if (suffix[i] < '0' || suffix[i] > '9') {
                    allDigits = false;
                    break;
                }
            }
            if (!allDigits) continue;
            const std::string base = "/sys/class/tty/" + name + "/device/../";
            std::ifstream vf((base + "idVendor").c_str());
            std::ifstream pf((base + "idProduct").c_str());
            std::string vidStr, pidStr;
            if (!vf || !pf || !(vf >> vidStr) || !(pf >> pidStr)) continue;
            std::uint64_t vid = 0u, pid = 0u;
            if (!parseUIntToken(QString::fromStdString(vidStr), 0xFFFFu, vid, true) ||
                !parseUIntToken(QString::fromStdString(pidStr), 0xFFFFu, pid, true)) {
                continue;
            }
            if (vid == kUsbVid && pid == kUsbPid) {
                std::uint64_t idx = 0u;
                if (parseUIntToken(QString::fromStdString(suffix), 254u, idx, false)) {
                    portOut = static_cast<int>(idx);
                    ::closedir(dir);
                    return 0;
                }
            }
        }
        ::closedir(dir);
        return -ENODEV;
    }

    int openPort(int port) override {
        if (port < 0 || port > 254) return -EINVAL;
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
    }

    int setSampleRate(double rate, std::uint32_t *prescalerOut) override {
        const std::uint32_t p = core::R84UsbOscController::prescalerForSampleRate(rate);
        if (prescalerOut) *prescalerOut = p;
        if (fd_ < 0) return -ENODEV;
        const std::array<std::uint8_t, 7> pkt =
            core::R84UsbOscController::buildPrescalerPacket(rate);
        const ssize_t wr = ::write(fd_, pkt.data(), pkt.size());
        return (wr == static_cast<ssize_t>(pkt.size())) ? 0 : -EIO;
    }

    int readChannel1Mv(std::size_t sampleCount, std::vector<int> &samplesMv) override {
        samplesMv.clear();
        if (sampleCount == 0u || sampleCount > 65536u) return -EINVAL;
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
    }

    int closePort() override {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
        return 0;
    }

private:
    int fd_;
};
#else
// Default absent USB Oscilloscope transport (H03: ALWAYS returns -ENODEV, NEVER exit(0)!).
class AbsentUsbOscAdapter final : public core::IR84UsbOscTransport {
public:
    int probeComPort(int &portOut) override {
        portOut = 0xFF;
        return -ENODEV;
    }
    int openPort(int) override { return -ENODEV; }
    int setSampleRate(double, std::uint32_t *) override { return -ENODEV; }
    int readChannel1Mv(std::size_t, std::vector<int> &samplesMv) override {
        samplesMv.clear();
        return -ENODEV;
    }
    int closePort() override { return 0; }
};
#endif

// Permanent live hardware refusal sentinel for H01 FlashEC defense-in-depth.
class LiveHardwareFlashRefusalDevice final : public core::IR84VirtualFlashDevice {
public:
    bool isOfflineMockDevice() const override { return false; }
    int readCurrentVersion(std::string &verOut, std::uint8_t &brdOut) override {
        verOut.clear();
        brdOut = 0u;
        return -EPERM;
    }
    int readImage128k(std::vector<std::uint8_t> &out) override {
        out.clear();
        return -EPERM;
    }
    int eraseAndProgram128k(const std::vector<std::uint8_t> &,
                            const std::string &,
                            int,
                            bool) override {
        return -EPERM;
    }
};

} // namespace

// ============================================================================
// 1. R9D05BoardEngPanel Implementation
// ============================================================================

R9D05BoardEngPanel::R9D05BoardEngPanel(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      suppressDialogs_(ctx.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")),
      lastError_(0),
      liveSioInitialized_(false),
      liveSbRmiInitialized_(false),
      ecSmbOverride_(nullptr),
      pchSmbOverride_(nullptr),
      sioOverride_(nullptr),
      peciOverride_(nullptr),
      sbRmiOverride_(nullptr),
      legacyVrmOverride_(nullptr),
      usbOscOverride_(nullptr),
      getAcLlPlatformOverride_(nullptr),
      statusBanner_(nullptr),
      pollToggleBtn_(nullptr),
      subTabs_(nullptr),
      resultsTable_(nullptr),
      pollTimer_(nullptr),
      ecSmbPortCombo_(nullptr),
      ecSmbProtoCombo_(nullptr),
      ecSmbAddrEdit_(nullptr),
      ecSmbCmdEdit_(nullptr),
      ecSmbValEdit_(nullptr),
      ecSmbCountSpin_(nullptr),
      ecSmbHexCheck_(nullptr),
      ecSmbBlockRowSpin_(nullptr),
      ecSmbBlockValEdit_(nullptr),
      ecSmbBlockView_(nullptr),
      pchSmbProtoCombo_(nullptr),
      pchSmbAddrEdit_(nullptr),
      pchSmbCmdEdit_(nullptr),
      pchSmbValEdit_(nullptr),
      pchSmbCountSpin_(nullptr),
      pchSmbHexCheck_(nullptr),
      pchSmbBlockRowSpin_(nullptr),
      pchSmbBlockValEdit_(nullptr),
      pchSmbBlockView_(nullptr),
      sioNvlCheck_(nullptr),
      sioEcPresentCheck_(nullptr),
      sioKoopCheck_(nullptr),
      sioItAsusCheck_(nullptr),
      sioLdnEdit_(nullptr),
      sioCfgRegEdit_(nullptr),
      sioCfgValEdit_(nullptr),
      sioHwmBankSpin_(nullptr),
      sioHwmRegEdit_(nullptr),
      sioHwmValEdit_(nullptr),
      sioSmbProtoCombo_(nullptr),
      sioSmbAddrEdit_(nullptr),
      sioSmbRegEdit_(nullptr),
      sioSmbValEdit_(nullptr),
      sioSmbCfgCombo_(nullptr),
      sioSmbCfgValEdit_(nullptr),
      peciPresetCombo_(nullptr),
      peciWriteDirCheck_(nullptr),
      peciAddrEdit_(nullptr),
      peciCmdEdit_(nullptr),
      peciWrLenSpin_(nullptr),
      peciRdLenSpin_(nullptr),
      peciWrDataEdit_(nullptr),
      peciScanStartMsrEdit_(nullptr),
      peciScanEndMsrEdit_(nullptr),
      peciReplyLabel_(nullptr),
      sbRmiAddrEdit_(nullptr),
      sbRmiRegEdit_(nullptr),
      sbRmiValEdit_(nullptr),
      sbRmiTsiMaskSpin_(nullptr),
      sbRmiMbPresetCombo_(nullptr),
      sbRmiMbCmdEdit_(nullptr),
      sbRmiMbDataEdit_(nullptr),
      sbRmiPcPresetCombo_(nullptr),
      sbRmiPcCmdEdit_(nullptr),
      sbRmiPcDataEdit_(nullptr),
      sbRmiReplyLabel_(nullptr),
      clkGenModeCombo_(nullptr),
      clkGenNSpin_(nullptr),
      clkGenDivSpin_(nullptr),
      clkGenImmediateCheck_(nullptr),
      clkGenReadoutLabel_(nullptr),
      fivrDomainCombo_(nullptr),
      fivrTargetMvSpin_(nullptr),
      fivrResetRegCheck_(nullptr),
      fivrSummaryLabel_(nullptr),
      ezDwordEdit_(nullptr),
      ezStartBitSpin_(nullptr),
      ezEndOrWidthSpin_(nullptr),
      ezUseWidthCheck_(nullptr),
      ezInsertValEdit_(nullptr),
      ezOutputLabel_(nullptr),
      biosHeaderPathEdit_(nullptr),
      biosBinPathEdit_(nullptr),
      biosOutPathEdit_(nullptr),
      biosCapStatusLabel_(nullptr),
      legacyVrmModeCombo_(nullptr),
      legacyVrmBoardEdit_(nullptr),
      legacyVrmPageSpin_(nullptr),
      legacyVrmCodeSpin_(nullptr),
      legacyVrmEntryIdxSpin_(nullptr),
      legacyVrmEntryValEdit_(nullptr),
      legacyVrmWriteBtn_(nullptr),
      legacyVrmReadoutLabel_(nullptr),
      mpsCheckVrmSpin_(nullptr),
      mpsAddrEdit_(nullptr),
      mpsLoadlineSpin_(nullptr),
      mpsLutLabel_(nullptr),
      mpsVcoreMvSpin_(nullptr),
      usbOscRateSpin_(nullptr),
      usbOscPrescalerLabel_(nullptr),
      usbOscSamplesSpin_(nullptr),
      usbOscMinThreshSpin_(nullptr),
      usbOscMaxThreshSpin_(nullptr),
      usbOscStatsLabel_(nullptr),
      usbOscCurve_(nullptr),
      oscClampBoardEdit_(nullptr),
      oscClampAmdCheck_(nullptr),
      oscClampAdcFallbackCheck_(nullptr),
      oscClampColdMarginSpin_(nullptr),
      oscClampHotMarginSpin_(nullptr),
      oscClampHighVMarginSpin_(nullptr),
      oscClampLowVMarginSpin_(nullptr),
      oscClampLightVEdit_(nullptr),
      oscClampLightTEdit_(nullptr),
      oscClampHeavyVEdit_(nullptr),
      oscClampHeavyTEdit_(nullptr),
      oscClampCurve_(nullptr),
      acLlCheckVrmSpin_(nullptr),
      acLlEcF1Edit_(nullptr),
      acLlVrmRdLlSpin_(nullptr),
      acLlTargetVMvSpin_(nullptr),
      acLlMinOscMvSpin_(nullptr),
      acLlMinSioMvSpin_(nullptr),
      acLlMaxCurrentSpin_(nullptr),
      acLlPulseCountSpin_(nullptr),
      acLlResultLabel_(nullptr),
      slipBiosPathEdit_(nullptr),
      slipEcPathEdit_(nullptr),
      slipOutPathEdit_(nullptr),
      slipVerEdit_(nullptr),
      slipBrdSpin_(nullptr),
      slipStatusLabel_(nullptr) {
    setObjectName(QStringLiteral("r9D05BoardEngPanel"));
    setWindowTitle(QStringLiteral("D05 Engineering Bus, SIO, PECI, SB-RMI & OSC Suite"));

    ecSmbBlockBuf_.fill(0u);
    pchSmbBlockBuf_.fill(0u);

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(8, 8, 8, 8);
    root->setSpacing(6);

    const QString hwSummary = QStringLiteral(
        "D05 Engineering Suite (r9-board-eng: 15 tools) | Transports: lowLevel=%1, ec=%2, ecSmb=%3, mbSmb=%4 | All hardware writes explicitly confirmed.")
        .arg(ctx_.transports.hasLowLevel() ? QStringLiteral("ready") : QStringLiteral("offline"))
        .arg(ctx_.hasEc() ? QStringLiteral("ready") : QStringLiteral("offline"))
        .arg(ctx_.hasEcSmbus() ? QStringLiteral("ready") : QStringLiteral("offline"))
        .arg(ctx_.hasMbSmb() ? QStringLiteral("ready") : QStringLiteral("offline"));
    statusBanner_ = r9MakeStatusBanner(this, QStringLiteral("r9D05BoardEngBanner"), hwSummary);
    r9SetStatusBanner(statusBanner_, hwSummary, false);
    root->addWidget(statusBanner_);

    auto *toolbar = new QHBoxLayout();
    auto *loadCapBtn = new QPushButton(QStringLiteral("Load Offline Capture JSON..."), this);
    loadCapBtn->setObjectName(QStringLiteral("r9D05LoadCaptureBtn"));
    connect(loadCapBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onLoadCaptureClicked);
    toolbar->addWidget(loadCapBtn);

    auto *expJsonBtn = new QPushButton(QStringLiteral("Export Results JSON"), this);
    expJsonBtn->setObjectName(QStringLiteral("r9D05ExportJsonBtn"));
    connect(expJsonBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onExportJsonClicked);
    toolbar->addWidget(expJsonBtn);

    auto *expCsvBtn = new QPushButton(QStringLiteral("Export Results CSV"), this);
    expCsvBtn->setObjectName(QStringLiteral("r9D05ExportCsvBtn"));
    connect(expCsvBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onExportCsvClicked);
    toolbar->addWidget(expCsvBtn);

    pollToggleBtn_ = new QPushButton(QStringLiteral("Start Telemetry Poll"), this);
    pollToggleBtn_->setObjectName(QStringLiteral("r9D05PollToggleBtn"));
    connect(pollToggleBtn_, &QPushButton::clicked, this, &R9D05BoardEngPanel::onTogglePollClicked);
    toolbar->addWidget(pollToggleBtn_);

    toolbar->addStretch(1);
    root->addLayout(toolbar);

    subTabs_ = new QTabWidget(this);
    subTabs_->setObjectName(QStringLiteral("r9D05SubTabs"));
    subTabs_->addTab(buildEcSmbTab(), QStringLiteral("EC SMBus"));
    subTabs_->addTab(buildPchSmbTab(), QStringLiteral("PCH SMBus"));
    subTabs_->addTab(buildNctSioTab(), QStringLiteral("NCT SIO"));
    subTabs_->addTab(buildPeciTab(), QStringLiteral("PECI"));
    subTabs_->addTab(buildSbRmiTab(), QStringLiteral("SB-RMI"));
    subTabs_->addTab(buildClkGenTab(), QStringLiteral("ClockGen"));
    subTabs_->addTab(buildFivrTab(), QStringLiteral("FIVR"));
    subTabs_->addTab(buildEzValuesTab(), QStringLiteral("EZ Values"));
    subTabs_->addTab(buildBiosCapTab(), QStringLiteral("BIOS CAP"));
    subTabs_->addTab(buildLegacyVrmTab(), QStringLiteral("Legacy VRM"));
    subTabs_->addTab(buildMps2971Tab(), QStringLiteral("MPS2971"));
    subTabs_->addTab(buildUsbOscTab(), QStringLiteral("USB OSC"));
    subTabs_->addTab(buildOscClampTab(), QStringLiteral("OSC-Clamp"));
    subTabs_->addTab(buildGetAcLlTab(), QStringLiteral("Get AC-LL"));
    subTabs_->addTab(buildSlipstreamTab(), QStringLiteral("Slipstream EC"));
    root->addWidget(subTabs_, 3);

    resultsTable_ = new QTableWidget(0, 4, this);
    resultsTable_->setObjectName(QStringLiteral("r9D05ResultsTable"));
    resultsTable_->setHorizontalHeaderLabels(
        QStringList() << QStringLiteral("Subcommand")
                      << QStringLiteral("Field")
                      << QStringLiteral("Value")
                      << QStringLiteral("Detail"));
    resultsTable_->horizontalHeader()->setStretchLastSection(true);
    resultsTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    resultsTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    resultsTable_->setMinimumHeight(130);
    root->addWidget(resultsTable_, 2);

    // Optional poll timer: OFF by default (zero I/O in constructor!).
    pollTimer_ = new QTimer(this);
    pollTimer_->setInterval(500);
    connect(pollTimer_, &QTimer::timeout, this, &R9D05BoardEngPanel::onPollTimerTick);
}

R9D05BoardEngPanel::~R9D05BoardEngPanel() {
    stopTelemetryPoll();
}

void R9D05BoardEngPanel::closeEvent(QCloseEvent *event) {
    stopTelemetryPoll();
    QWidget::closeEvent(event);
}

void R9D05BoardEngPanel::setUsbOscOverride(core::IR84UsbOscTransport *osc) {
    usbOscOverride_ = osc;
    usbOscController_.reset();
}

bool R9D05BoardEngPanel::confirmWrite(const QString &title, const QString &details) {
    const bool ok = r9ConfirmHardwareWrite(this, title, details, suppressDialogs_, true, confirmHook_);
    if (!ok) {
        lastError_ = -ECANCELED;
        setStatus(QStringLiteral("Write cancelled by user: %1").arg(title), true);
    }
    return ok;
}

void R9D05BoardEngPanel::setStatus(const QString &text, bool isError) {
    r9SetStatusBanner(statusBanner_, text, isError);
}

QString R9D05BoardEngPanel::statusText() const {
    return statusBanner_ ? statusBanner_->text() : QString();
}

void R9D05BoardEngPanel::clearResults() {
    if (resultsTable_) resultsTable_->setRowCount(0);
}

void R9D05BoardEngPanel::appendResultRow(const QString &subcommand,
                                         const QString &field,
                                         const QString &value,
                                         const QString &detail) {
    if (!resultsTable_) return;
    const int row = resultsTable_->rowCount();
    resultsTable_->insertRow(row);
    resultsTable_->setItem(row, 0, new QTableWidgetItem(subcommand));
    resultsTable_->setItem(row, 1, new QTableWidgetItem(field));
    resultsTable_->setItem(row, 2, new QTableWidgetItem(value));
    resultsTable_->setItem(row, 3, new QTableWidgetItem(detail));
}

core::R8Clock &R9D05BoardEngPanel::activeClock() {
    if (ctx_.transports.clock) return *ctx_.transports.clock;
    return fallbackClock_;
}

core::IR84EcSmbusTransport *R9D05BoardEngPanel::activeEcSmbus() {
    if (ecSmbOverride_) return ecSmbOverride_;
    if (!ctx_.transports.ecSmbus) return nullptr;
    if (!liveEcSmbAdapter_) {
        liveEcSmbAdapter_.reset(new LiveEcSmbusAdapter(
            ctx_.transports.ecSmbus.get(), ctx_.transports.ecSmbusConcrete.get(),
            ctx_.transports.ec.get(), &activeClock()));
    }
    return liveEcSmbAdapter_.get();
}

core::IR84PchSmbusTransport *R9D05BoardEngPanel::activePchSmbus() {
    if (pchSmbOverride_) return pchSmbOverride_;
    if (livePchSmbAdapter_) return livePchSmbAdapter_.get();

    QComboBox *busCombo = findChild<QComboBox *>(QStringLiteral("r9D05PchSmbBusCombo"));
    const int busMode = busCombo ? busCombo->currentData().toInt() : 0;

    if (busMode == 3) { // Linux I2C-Dev
        if (!ctx_.transports.i2cDev) return nullptr;
        livePchSmbAdapter_.reset(new LivePchSmbusAdapter(
            ctx_.transports.i2cDev.get(), nullptr, nullptr, nullptr, false, "i2c-dev"));
        return livePchSmbAdapter_.get();
    }

    const bool useAmdFch = (busMode == 1) ||
                           (busMode == 0 && isAmdHostPlatformD05(ctx_.transports));
    if (useAmdFch) {
        if (!ctx_.transports.amdFchSmb) {
            (void)core::ensureAmdFchSmb(ctx_.transports);
        }
        if (!ctx_.transports.amdFchSmb) return nullptr; // NEVER fall back to Intel 0xefa0 on AMD!
        livePchSmbAdapter_.reset(new LivePchSmbusAdapter(
            ctx_.transports.amdFchSmb.get(), nullptr, nullptr,
            ctx_.transports.amdFchSmbConcrete.get(), false, "amd-fch-smb"));
        return livePchSmbAdapter_.get();
    }

    if (!ctx_.transports.mbSmb && !ctx_.transports.lowLevel) return nullptr;
    const bool hasExplicitMbSmbOverride =
        ctx_.transports.mbSmbConcrete &&
        ((ctx_.transports.mbSmbConcrete->config().accessMode == core::R8MbSmbAccessMode::Mmio &&
          ctx_.transports.mbSmbConcrete->config().mmioBase != 0u) ||
         ctx_.transports.mbSmbConcrete->config().ioBase != core::R8MbSmbConfig::DefaultIoBase);
    if (ctx_.transports.lowLevel && !ctx_.transports.mbSmbDiscovered && !hasExplicitMbSmbOverride) {
        (void)core::ensureMbSmb(ctx_.transports);
    }
    livePchSmbAdapter_.reset(new LivePchSmbusAdapter(
        ctx_.transports.mbSmb.get(),
        ctx_.transports.mbSmbConcrete.get(),
        ctx_.transports.lowLevel.get(),
        nullptr,
        true,
        "pch"));
    return livePchSmbAdapter_.get();
}

core::IR84SioTransport *R9D05BoardEngPanel::activeSio(int *initErrOut) {
    if (initErrOut) *initErrOut = 0;
    if (sioOverride_) return sioOverride_;
    if (!ctx_.transports.lowLevel) {
        if (initErrOut) *initErrOut = -ENODEV;
        return nullptr;
    }
    if (!liveSioTransport_) {
        liveSioTransport_.reset(new core::R84SioLowLevelTransport(
            *ctx_.transports.lowLevel, core::R84S02bMode::SafeHardwareWrite));
        liveSioInitialized_ = false;
    }
    if (!liveSioInitialized_) {
        QComboBox *quirkCombo = findChild<QComboBox *>(QStringLiteral("r9D05NctSioAmdQuirkCombo"));
        const int quirkMode = quirkCombo ? quirkCombo->currentData().toInt() : 0;
        const bool autoDetected = detectAmdSioQuirkD05(*ctx_.transports.lowLevel);
        const bool amdQuirk = (quirkMode == 1)
                                  ? true
                                  : ((quirkMode == 2) ? false : autoDetected);
        const int rc = liveSioTransport_->initialize(amdQuirk);
        if (rc != 0) {
            if (initErrOut) *initErrOut = rc;
            return nullptr;
        }
        setProperty("r9D05ResolvedAmdQuirk", amdQuirk);
        setProperty("r9D05AutoDetectedAmdQuirk", autoDetected);
        setProperty("r9D05ResolvedAmdQuirkMode", quirkMode);
        liveSioInitialized_ = true;
    }
    return liveSioTransport_.get();
}

core::IR84PeciTransport *R9D05BoardEngPanel::activePeci(int *initErrOut) {
    if (initErrOut) *initErrOut = 0;
    if (peciOverride_) return peciOverride_;
    core::IR84SioTransport *sio = activeSio(initErrOut);
    if (!sio) return nullptr;
    if (!livePeciTransport_) {
        livePeciTransport_.reset(new core::R84SioPeciTransport(
            *sio, ctx_.transports.ec.get(), activeClock()));
    }
    return livePeciTransport_.get();
}

core::IR84SbRmiTransport *R9D05BoardEngPanel::activeSbRmi(int *initErrOut) {
    if (initErrOut) *initErrOut = 0;
    if (sbRmiOverride_) return sbRmiOverride_;
    core::IR84SioTransport *sio = activeSio(initErrOut);
    if (!sio || !ctx_.transports.lowLevel) {
        if (initErrOut && *initErrOut == 0) *initErrOut = -ENODEV;
        return nullptr;
    }
    if (!liveSbRmiTransport_) {
        liveSbRmiTransport_.reset(new core::R84SioSbRmiTransport(
            *ctx_.transports.lowLevel, *sio));
        liveSbRmiInitialized_ = false;
    }
    if (!liveSbRmiInitialized_) {
        const int rc = liveSbRmiTransport_->initialize();
        if (rc != 0) {
            if (initErrOut) *initErrOut = rc;
            return nullptr;
        }
        liveSbRmiInitialized_ = true;
    }
    return liveSbRmiTransport_.get();
}

core::IR84LegacyVrmBackend *R9D05BoardEngPanel::activeLegacyVrm() {
    if (legacyVrmOverride_) return legacyVrmOverride_;
    if (!ctx_.transports.ecSmbus) return nullptr;
    const int code = legacyVrmCodeSpin_ ? legacyVrmCodeSpin_->value() : 1;
    const bool isZenith = legacyVrmModeCombo_ && legacyVrmModeCombo_->currentIndex() == 3;
    const std::uint8_t addr = isZenith ? core::R84ZenithSocVrmController::kEcSmbusAddr : 0x40u;
    if (!liveLegacyVrmAdapter_) {
        liveLegacyVrmAdapter_.reset(new LiveLegacyVrmAdapter(
            ctx_.transports.ec.get(), ctx_.transports.ecSmbus.get(), code, addr));
    } else {
        static_cast<LiveLegacyVrmAdapter *>(liveLegacyVrmAdapter_.get())->setConfig(code, addr);
    }
    return liveLegacyVrmAdapter_.get();
}

core::IR84UsbOscTransport *R9D05BoardEngPanel::activeUsbOsc() {
    if (usbOscOverride_) return usbOscOverride_;
    if (!liveUsbOscAdapter_) {
#if defined(__linux__)
        liveUsbOscAdapter_.reset(new LiveLinuxUsbOscAdapter());
#else
        liveUsbOscAdapter_.reset(new AbsentUsbOscAdapter());
#endif
    }
    return liveUsbOscAdapter_.get();
}

// ---------------------------------------------------------------------------
// Offline Capture JSON / Export / Poll Controls
// ---------------------------------------------------------------------------

bool R9D05BoardEngPanel::loadOfflineCaptureJson(const QString &jsonText, QString *errorOut) {
    core::BoardPanelResult decoded;
    QString err;
    const bool ok = decodeS02bOfflineCapture(jsonText, decoded, &err);
    if (!ok) {
        lastError_ = (decoded.error != 0) ? decoded.error : -EINVAL;
        if (errorOut) *errorOut = err;
        setStatus(QStringLiteral("Offline capture decode failed: %1").arg(err), true);
        return false;
    }

    lastError_ = 0;
    clearResults();
    const QString actionStr = QString::fromStdString(decoded.action);
    const QString panelStr = QString::fromStdString(decoded.panel);
    for (std::size_t i = 0; i < decoded.fields.size(); ++i) {
        const core::BoardPanelField &f = decoded.fields[i];
        appendResultRow(actionStr,
                        QString::fromStdString(f.label),
                        QString::fromStdString(f.display),
                        QStringLiteral("panel=%1 control=%2").arg(panelStr, QString::fromStdString(f.control)));
    }
    setStatus(QStringLiteral("Loaded offline capture '%1' (%2 fields).")
                  .arg(actionStr)
                  .arg(static_cast<int>(decoded.fields.size())),
              false);
    return true;
}

bool R9D05BoardEngPanel::loadOfflineCaptureFile(const QString &path, QString *errorOut) {
    QString text;
    QString err;
    if (!r9ReadBoundedUtf8File(path, text, core::BoardPanelCaptureMaxBytes, &err)) {
        lastError_ = -EIO;
        if (errorOut) *errorOut = err;
        setStatus(QStringLiteral("Failed to read capture file: %1").arg(err), true);
        return false;
    }
    return loadOfflineCaptureJson(text, errorOut);
}

QString R9D05BoardEngPanel::exportResultsCsv() const {
    return r9ExportTableToCsv(resultsTable_);
}

QString R9D05BoardEngPanel::exportResultsJson() const {
    return r9ExportTableToJson(resultsTable_);
}

void R9D05BoardEngPanel::startTelemetryPoll(int intervalMs) {
    if (!pollTimer_) return;
    pollTimer_->setInterval(std::max(50, intervalMs));
    pollTimer_->start();
    if (pollToggleBtn_) pollToggleBtn_->setText(QStringLiteral("Stop Telemetry Poll"));
}

void R9D05BoardEngPanel::stopTelemetryPoll() {
    if (pollTimer_ && pollTimer_->isActive()) pollTimer_->stop();
    if (pollToggleBtn_) pollToggleBtn_->setText(QStringLiteral("Start Telemetry Poll"));
}

bool R9D05BoardEngPanel::isPollingActive() const {
    return pollTimer_ && pollTimer_->isActive();
}

void R9D05BoardEngPanel::onLoadCaptureClicked() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) {
        setStatus(QStringLiteral("File dialog suppressed; call loadOfflineCaptureFile() or loadOfflineCaptureJson()."), false);
        return;
    }
    const QString path = QFileDialog::getOpenFileName(
        this, QStringLiteral("Load D05 Offline Capture JSON"), QString(),
        QStringLiteral("JSON Files (*.json);;All Files (*)"));
    if (path.isEmpty()) return;
    (void)loadOfflineCaptureFile(path);
}

void R9D05BoardEngPanel::onExportJsonClicked() {
    QString err;
    if (r9SaveTextFileOrPrompt(this, QStringLiteral("Export D05 Results JSON"),
                               QStringLiteral("JSON (*.json)"), exportResultsJson(),
                               QString(), suppressDialogs_, &err)) {
        setStatus(QStringLiteral("Exported results table as JSON."), false);
    } else if (!err.isEmpty()) {
        setStatus(QStringLiteral("JSON export skipped/failed: %1").arg(err), true);
    }
}

void R9D05BoardEngPanel::onExportCsvClicked() {
    QString err;
    if (r9SaveTextFileOrPrompt(this, QStringLiteral("Export D05 Results CSV"),
                               QStringLiteral("CSV (*.csv)"), exportResultsCsv(),
                               QString(), suppressDialogs_, &err)) {
        setStatus(QStringLiteral("Exported results table as CSV."), false);
    } else if (!err.isEmpty()) {
        setStatus(QStringLiteral("CSV export skipped/failed: %1").arg(err), true);
    }
}

void R9D05BoardEngPanel::onTogglePollClicked() {
    if (isPollingActive()) {
        stopTelemetryPoll();
        setStatus(QStringLiteral("Telemetry polling stopped."), false);
    } else {
        startTelemetryPoll(500);
        setStatus(QStringLiteral("Telemetry polling started (500 ms interval)."), false);
    }
}

void R9D05BoardEngPanel::onPollTimerTick() {
    if (!subTabs_) return;
    const int idx = subTabs_->currentIndex();
    if (idx == 2) {
        (void)onNctSioInitAndPoll();
    } else if (idx == 9) {
        (void)onLegacyVrmRefresh();
    } else if (idx == 6) {
        (void)onFivrRefresh();
    }
}

// ---------------------------------------------------------------------------
// Tab 1: EC SMBus (ecsmb)
// ---------------------------------------------------------------------------

QWidget *R9D05BoardEngPanel::buildEcSmbTab() {
    auto *w = new QWidget(this);
    w->setObjectName(QStringLiteral("r9D05TabEcSmb"));
    auto *lay = new QVBoxLayout(w);

    auto *grid = new QGridLayout();
    ecSmbPortCombo_ = new QComboBox(w);
    ecSmbPortCombo_->setObjectName(QStringLiteral("r9D05EcSmbPortCombo"));
    ecSmbPortCombo_->addItem(QStringLiteral("Port 1 (EC[0,0x28]=0)"), 1);
    ecSmbPortCombo_->addItem(QStringLiteral("Port 2 (EC[0,0x28]=1)"), 2);

    ecSmbProtoCombo_ = new QComboBox(w);
    ecSmbProtoCombo_->setObjectName(QStringLiteral("r9D05EcSmbProtoCombo"));
    ecSmbProtoCombo_->addItem(QStringLiteral("Byte"), 0);
    ecSmbProtoCombo_->addItem(QStringLiteral("Word"), 1);
    ecSmbProtoCombo_->addItem(QStringLiteral("Block"), 2);
    ecSmbProtoCombo_->addItem(QStringLiteral("Block Process"), 3);
    ecSmbProtoCombo_->addItem(QStringLiteral("Process Call"), 4);
    ecSmbProtoCombo_->addItem(QStringLiteral("Quick"), 5);
    ecSmbProtoCombo_->addItem(QStringLiteral("Send/Receive Byte"), 6);

    ecSmbAddrEdit_ = new QLineEdit(QStringLiteral("0x40"), w);
    ecSmbAddrEdit_->setObjectName(QStringLiteral("r9D05EcSmbAddrEdit"));
    ecSmbCmdEdit_ = new QLineEdit(QStringLiteral("0x00"), w);
    ecSmbCmdEdit_->setObjectName(QStringLiteral("r9D05EcSmbCmdEdit"));
    ecSmbValEdit_ = new QLineEdit(QStringLiteral("0x00"), w);
    ecSmbValEdit_->setObjectName(QStringLiteral("r9D05EcSmbValEdit"));
    ecSmbCountSpin_ = new QSpinBox(w);
    ecSmbCountSpin_->setObjectName(QStringLiteral("r9D05EcSmbCountSpin"));
    ecSmbCountSpin_->setRange(1, 32);
    ecSmbCountSpin_->setValue(8);
    ecSmbHexCheck_ = new QCheckBox(QStringLiteral("Hex Output"), w);
    ecSmbHexCheck_->setChecked(true);

    grid->addWidget(new QLabel(QStringLiteral("Port:"), w), 0, 0);
    grid->addWidget(ecSmbPortCombo_, 0, 1);
    grid->addWidget(new QLabel(QStringLiteral("Protocol:"), w), 0, 2);
    grid->addWidget(ecSmbProtoCombo_, 0, 3);
    grid->addWidget(new QLabel(QStringLiteral("Address (hex):"), w), 1, 0);
    grid->addWidget(ecSmbAddrEdit_, 1, 1);
    grid->addWidget(new QLabel(QStringLiteral("Command (hex):"), w), 1, 2);
    grid->addWidget(ecSmbCmdEdit_, 1, 3);
    grid->addWidget(new QLabel(QStringLiteral("Value / Write Word:"), w), 2, 0);
    grid->addWidget(ecSmbValEdit_, 2, 1);
    grid->addWidget(new QLabel(QStringLiteral("Block Count:"), w), 2, 2);
    grid->addWidget(ecSmbCountSpin_, 2, 3);
    grid->addWidget(ecSmbHexCheck_, 3, 0, 1, 2);
    lay->addLayout(grid);

    auto *btnRow = new QHBoxLayout();
    auto *scanBtn = new QPushButton(QStringLiteral("Scan Addresses"), w);
    scanBtn->setObjectName(QStringLiteral("r9D05EcSmbScanBtn"));
    connect(scanBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onEcSmbScan);
    auto *readBtn = new QPushButton(QStringLiteral("Read Transfer"), w);
    readBtn->setObjectName(QStringLiteral("r9D05EcSmbReadBtn"));
    connect(readBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onEcSmbRead);
    auto *writeBtn = new QPushButton(QStringLiteral("Write Transfer (Confirm)"), w);
    writeBtn->setObjectName(QStringLiteral("r9D05EcSmbWriteBtn"));
    connect(writeBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onEcSmbWrite);
    btnRow->addWidget(scanBtn);
    btnRow->addWidget(readBtn);
    btnRow->addWidget(writeBtn);
    btnRow->addStretch(1);
    lay->addLayout(btnRow);

    auto *blkRow = new QHBoxLayout();
    ecSmbBlockRowSpin_ = new QSpinBox(w);
    ecSmbBlockRowSpin_->setRange(0, 31);
    ecSmbBlockValEdit_ = new QLineEdit(QStringLiteral("0x00"), w);
    auto *setBlkBtn = new QPushButton(QStringLiteral("Set Block Byte"), w);
    setBlkBtn->setObjectName(QStringLiteral("r9D05EcSmbSetBlockBtn"));
    connect(setBlkBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onEcSmbSetBlockByte);
    blkRow->addWidget(new QLabel(QStringLiteral("Block Row (0..31):"), w));
    blkRow->addWidget(ecSmbBlockRowSpin_);
    blkRow->addWidget(new QLabel(QStringLiteral("Byte (hex):"), w));
    blkRow->addWidget(ecSmbBlockValEdit_);
    blkRow->addWidget(setBlkBtn);
    blkRow->addStretch(1);
    lay->addLayout(blkRow);

    ecSmbBlockView_ = new QPlainTextEdit(w);
    ecSmbBlockView_->setReadOnly(true);
    ecSmbBlockView_->setMaximumHeight(90);
    refreshEcSmbBlockPreview();
    lay->addWidget(ecSmbBlockView_);
    lay->addStretch(1);
    return wrapInScrollArea(w, this);
}

void R9D05BoardEngPanel::refreshEcSmbBlockPreview() {
    if (!ecSmbBlockView_) return;
    QStringList lines;
    for (std::size_t i = 0; i < ecSmbBlockBuf_.size(); i += 8u) {
        QStringList row;
        for (std::size_t j = 0; j < 8u && (i + j) < ecSmbBlockBuf_.size(); ++j) {
            row.push_back(QStringLiteral("[%1]=%2")
                              .arg(static_cast<unsigned>(i + j), 2, 10, QLatin1Char('0'))
                              .arg(hexByteQ(ecSmbBlockBuf_[i + j])));
        }
        lines.push_back(row.join(QLatin1Char(' ')));
    }
    ecSmbBlockView_->setPlainText(lines.join(QLatin1Char('\n')));
}

void R9D05BoardEngPanel::onEcSmbSetBlockByte() {
    std::uint64_t val = 0;
    if (!parseUIntToken(ecSmbBlockValEdit_->text(), 0xFFu, val, true)) {
        lastError_ = -EINVAL;
        setStatus(QStringLiteral("Invalid EC SMBus block byte."), true);
        return;
    }
    const int row = ecSmbBlockRowSpin_->value();
    if (row < 0 || row >= 32) {
        lastError_ = -EINVAL;
        return;
    }
    ecSmbBlockBuf_[static_cast<std::size_t>(row)] = static_cast<std::uint8_t>(val);
    refreshEcSmbBlockPreview();
    lastError_ = 0;
    setStatus(QStringLiteral("EC SMBus block[%1] = %2").arg(row).arg(hexByteQ(static_cast<std::uint8_t>(val))), false);
}

int R9D05BoardEngPanel::onEcSmbScan() {
    core::IR84EcSmbusTransport *smb = activeEcSmbus();
    if (!ctx_.transports.ec || !smb) {
        lastError_ = -ENODEV;
        setStatus(QStringLiteral("EC / EC-SMBus transport unavailable."), true);
        return lastError_;
    }
    const int port = ecSmbPortCombo_->currentData().toInt();
    core::R84EcSmbusController ctrl(*ctx_.transports.ec, *smb);
    std::vector<std::uint8_t> addrs;
    const int rc = ctrl.populateValidAddresses(port, addrs);
    lastError_ = rc;
    clearResults();
    appendResultRow(QStringLiteral("ecsmb"), QStringLiteral("port"), QString::number(port),
                    rc == 0 ? QStringLiteral("scan ok") : QStringLiteral("error=%1").arg(rc));
    appendResultRow(QStringLiteral("ecsmb"), QStringLiteral("valid_addresses"),
                    addrs.empty() ? QStringLiteral("(none)") : formatByteVectorHex(addrs),
                    QStringLiteral("count=%1").arg(static_cast<int>(addrs.size())));
    setStatus(rc == 0 ? QStringLiteral("EC SMBus port %1 scan complete: %2 device(s).")
                            .arg(port).arg(static_cast<int>(addrs.size()))
                      : QStringLiteral("EC SMBus scan failed (%1).").arg(rc),
              rc != 0);
    return rc;
}

int R9D05BoardEngPanel::onEcSmbRead() {
    core::IR84EcSmbusTransport *smb = activeEcSmbus();
    if (!ctx_.transports.ec || !smb) {
        lastError_ = -ENODEV;
        setStatus(QStringLiteral("EC / EC-SMBus transport unavailable."), true);
        return lastError_;
    }
    std::uint64_t addr = 0, cmd = 0, val = 0;
    if (!parseUIntToken(ecSmbAddrEdit_->text(), 0xFFu, addr, true) ||
        !parseUIntToken(ecSmbCmdEdit_->text(), 0xFFu, cmd, true) ||
        !parseUIntToken(ecSmbValEdit_->text(), 0xFFFFu, val, true)) {
        lastError_ = -EINVAL;
        setStatus(QStringLiteral("Invalid EC SMBus address/command/value."), true);
        return lastError_;
    }
    core::R84EcSmbusController ctrl(*ctx_.transports.ec, *smb);
    for (int i = 0; i < 32; ++i) {
        (void)ctrl.setBlockByte(i, ecSmbBlockBuf_[static_cast<std::size_t>(i)]);
    }
    const int port = ecSmbPortCombo_->currentData().toInt();
    const auto proto = static_cast<core::R84EcSmbusProtocol>(ecSmbProtoCombo_->currentData().toInt());
    const core::R84EcSmbusTransferResult res = ctrl.readTransfer(
        port, proto, static_cast<std::uint8_t>(addr), static_cast<std::uint8_t>(cmd),
        ecSmbCountSpin_->value(), static_cast<std::uint16_t>(val), ecSmbHexCheck_->isChecked());
    ecSmbBlockBuf_ = ctrl.blockBuffer();
    refreshEcSmbBlockPreview();
    lastError_ = res.error;
    clearResults();
    appendResultRow(QStringLiteral("ecsmb"), QStringLiteral("read_value"),
                    res.formattedValue.empty() ? hexWordQ(res.value) : QString::fromStdString(res.formattedValue),
                    QString::fromStdString(res.statusText));
    if (!res.blockBytes.empty()) {
        appendResultRow(QStringLiteral("ecsmb"), QStringLiteral("block_rx"),
                        formatByteVectorHex(res.blockBytes),
                        QStringLiteral("%1 bytes").arg(static_cast<int>(res.blockBytes.size())));
    }
    setStatus(res.error == 0 ? QStringLiteral("EC SMBus read OK: %1").arg(QString::fromStdString(res.formattedValue))
                             : QStringLiteral("EC SMBus read failed (%1): %2").arg(res.error).arg(QString::fromStdString(res.statusText)),
              res.error != 0);
    return res.error;
}

int R9D05BoardEngPanel::onEcSmbWrite() {
    core::IR84EcSmbusTransport *smb = activeEcSmbus();
    if (!ctx_.transports.ec || !smb) {
        lastError_ = -ENODEV;
        setStatus(QStringLiteral("EC / EC-SMBus transport unavailable."), true);
        return lastError_;
    }
    std::uint64_t addr = 0, cmd = 0, val = 0;
    if (!parseUIntToken(ecSmbAddrEdit_->text(), 0xFFu, addr, true) ||
        !parseUIntToken(ecSmbCmdEdit_->text(), 0xFFu, cmd, true) ||
        !parseUIntToken(ecSmbValEdit_->text(), 0xFFFFu, val, true)) {
        lastError_ = -EINVAL;
        setStatus(QStringLiteral("Invalid EC SMBus write parameters."), true);
        return lastError_;
    }
    const int port = ecSmbPortCombo_->currentData().toInt();
    const QString details = QStringLiteral("Write EC SMBus port %1 addr %2 cmd %3 val %4 (%5)?")
                                .arg(port)
                                .arg(hexByteQ(static_cast<std::uint8_t>(addr)))
                                .arg(hexByteQ(static_cast<std::uint8_t>(cmd)))
                                .arg(hexWordQ(static_cast<std::uint16_t>(val)))
                                .arg(ecSmbProtoCombo_->currentText());
    if (!confirmWrite(QStringLiteral("Confirm EC SMBus Write"), details)) {
        return -ECANCELED;
    }

    core::R84EcSmbusController ctrl(*ctx_.transports.ec, *smb);
    for (int i = 0; i < 32; ++i) {
        (void)ctrl.setBlockByte(i, ecSmbBlockBuf_[static_cast<std::size_t>(i)]);
    }
    const auto proto = static_cast<core::R84EcSmbusProtocol>(ecSmbProtoCombo_->currentData().toInt());
    const core::R84EcSmbusTransferResult res = ctrl.writeTransfer(
        port, proto, static_cast<std::uint8_t>(addr), static_cast<std::uint8_t>(cmd),
        ecSmbCountSpin_->value(), static_cast<std::uint16_t>(val));
    ecSmbBlockBuf_ = ctrl.blockBuffer();
    refreshEcSmbBlockPreview();
    lastError_ = res.error;
    clearResults();
    appendResultRow(QStringLiteral("ecsmb"), QStringLiteral("write_status"),
                    QString::fromStdString(res.statusText),
                    QStringLiteral("rc=%1").arg(res.error));
    setStatus(res.error == 0 ? QStringLiteral("EC SMBus write applied.")
                             : QStringLiteral("EC SMBus write failed (%1): %2").arg(res.error).arg(QString::fromStdString(res.statusText)),
              res.error != 0);
    return res.error;
}

// ---------------------------------------------------------------------------
// Tab 2: PCH SMBus (pchsmb)
// ---------------------------------------------------------------------------

QWidget *R9D05BoardEngPanel::buildPchSmbTab() {
    auto *w = new QWidget(this);
    w->setObjectName(QStringLiteral("r9D05TabPchSmb"));
    auto *lay = new QVBoxLayout(w);

    auto *grid = new QGridLayout();
    auto *pchBusCombo = new QComboBox(w);
    pchBusCombo->setObjectName(QStringLiteral("r9D05PchSmbBusCombo"));
    pchBusCombo->addItem(QStringLiteral("Auto (AMD FCH / Intel PCH)"), 0);
    pchBusCombo->addItem(QStringLiteral("AMD FCH-SMB (0x0B00)"), 1);
    pchBusCombo->addItem(QStringLiteral("Intel PCH (MB_SMB)"), 2);
    pchBusCombo->addItem(QStringLiteral("Linux I2C-Dev (/dev/i2c)"), 3);
    connect(pchBusCombo, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, [this](int) { livePchSmbAdapter_.reset(); });

    pchSmbProtoCombo_ = new QComboBox(w);
    pchSmbProtoCombo_->setObjectName(QStringLiteral("r9D05PchSmbProtoCombo"));
    pchSmbProtoCombo_->addItem(QStringLiteral("Byte"), 0);
    pchSmbProtoCombo_->addItem(QStringLiteral("Word"), 1);
    pchSmbProtoCombo_->addItem(QStringLiteral("Block"), 2);
    pchSmbProtoCombo_->addItem(QStringLiteral("Block Process"), 3);
    pchSmbProtoCombo_->addItem(QStringLiteral("Process Call"), 4);
    pchSmbProtoCombo_->addItem(QStringLiteral("Quick"), 5);
    pchSmbProtoCombo_->addItem(QStringLiteral("Send/Receive Byte"), 6);
    pchSmbProtoCombo_->addItem(QStringLiteral("I2C Read (Bounded 32B)"), 7);

    pchSmbAddrEdit_ = new QLineEdit(QStringLiteral("0x76"), w);
    pchSmbAddrEdit_->setObjectName(QStringLiteral("r9D05PchSmbAddrEdit"));
    pchSmbCmdEdit_ = new QLineEdit(QStringLiteral("0xFC"), w);
    pchSmbCmdEdit_->setObjectName(QStringLiteral("r9D05PchSmbCmdEdit"));
    pchSmbValEdit_ = new QLineEdit(QStringLiteral("0x00"), w);
    pchSmbValEdit_->setObjectName(QStringLiteral("r9D05PchSmbValEdit"));
    pchSmbCountSpin_ = new QSpinBox(w);
    pchSmbCountSpin_->setRange(1, 32);
    pchSmbCountSpin_->setValue(8);
    pchSmbHexCheck_ = new QCheckBox(QStringLiteral("Hex Output"), w);
    pchSmbHexCheck_->setChecked(true);

    grid->addWidget(new QLabel(QStringLiteral("Bus:"), w), 0, 0);
    grid->addWidget(pchBusCombo, 0, 1);
    grid->addWidget(new QLabel(QStringLiteral("Protocol:"), w), 0, 2);
    grid->addWidget(pchSmbProtoCombo_, 0, 3);
    grid->addWidget(new QLabel(QStringLiteral("Address (hex):"), w), 1, 0);
    grid->addWidget(pchSmbAddrEdit_, 1, 1);
    grid->addWidget(new QLabel(QStringLiteral("Command (hex):"), w), 1, 2);
    grid->addWidget(pchSmbCmdEdit_, 1, 3);
    grid->addWidget(new QLabel(QStringLiteral("Value / Write Word:"), w), 2, 0);
    grid->addWidget(pchSmbValEdit_, 2, 1);
    grid->addWidget(new QLabel(QStringLiteral("Block/I2C Count:"), w), 2, 2);
    grid->addWidget(pchSmbCountSpin_, 2, 3);
    grid->addWidget(pchSmbHexCheck_, 3, 0, 1, 2);
    lay->addLayout(grid);

    auto *btnRow = new QHBoxLayout();
    auto *scanBtn = new QPushButton(QStringLiteral("Scan Addresses"), w);
    scanBtn->setObjectName(QStringLiteral("r9D05PchSmbScanBtn"));
    connect(scanBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onPchSmbScan);
    auto *readBtn = new QPushButton(QStringLiteral("Read Transfer"), w);
    readBtn->setObjectName(QStringLiteral("r9D05PchSmbReadBtn"));
    connect(readBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onPchSmbRead);
    auto *writeBtn = new QPushButton(QStringLiteral("Write Transfer (Confirm)"), w);
    writeBtn->setObjectName(QStringLiteral("r9D05PchSmbWriteBtn"));
    connect(writeBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onPchSmbWrite);
    btnRow->addWidget(scanBtn);
    btnRow->addWidget(readBtn);
    btnRow->addWidget(writeBtn);
    btnRow->addStretch(1);
    lay->addLayout(btnRow);

    auto *blkRow = new QHBoxLayout();
    pchSmbBlockRowSpin_ = new QSpinBox(w);
    pchSmbBlockRowSpin_->setRange(0, 31);
    pchSmbBlockValEdit_ = new QLineEdit(QStringLiteral("0x00"), w);
    auto *setBlkBtn = new QPushButton(QStringLiteral("Set Block Byte"), w);
    connect(setBlkBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onPchSmbSetBlockByte);
    blkRow->addWidget(new QLabel(QStringLiteral("Block Row (0..31):"), w));
    blkRow->addWidget(pchSmbBlockRowSpin_);
    blkRow->addWidget(new QLabel(QStringLiteral("Byte (hex):"), w));
    blkRow->addWidget(pchSmbBlockValEdit_);
    blkRow->addWidget(setBlkBtn);
    blkRow->addStretch(1);
    lay->addLayout(blkRow);

    pchSmbBlockView_ = new QPlainTextEdit(w);
    pchSmbBlockView_->setReadOnly(true);
    pchSmbBlockView_->setMaximumHeight(90);
    refreshPchSmbBlockPreview();
    lay->addWidget(pchSmbBlockView_);
    lay->addStretch(1);
    return wrapInScrollArea(w, this);
}

void R9D05BoardEngPanel::refreshPchSmbBlockPreview() {
    if (!pchSmbBlockView_) return;
    QStringList lines;
    for (std::size_t i = 0; i < pchSmbBlockBuf_.size(); i += 8u) {
        QStringList row;
        for (std::size_t j = 0; j < 8u && (i + j) < pchSmbBlockBuf_.size(); ++j) {
            row.push_back(QStringLiteral("[%1]=%2")
                              .arg(static_cast<unsigned>(i + j), 2, 10, QLatin1Char('0'))
                              .arg(hexByteQ(pchSmbBlockBuf_[i + j])));
        }
        lines.push_back(row.join(QLatin1Char(' ')));
    }
    pchSmbBlockView_->setPlainText(lines.join(QLatin1Char('\n')));
}

void R9D05BoardEngPanel::onPchSmbSetBlockByte() {
    std::uint64_t val = 0;
    if (!parseUIntToken(pchSmbBlockValEdit_->text(), 0xFFu, val, true)) {
        lastError_ = -EINVAL;
        setStatus(QStringLiteral("Invalid PCH SMBus block byte."), true);
        return;
    }
    const int row = pchSmbBlockRowSpin_->value();
    if (row < 0 || row >= 32) {
        lastError_ = -EINVAL;
        return;
    }
    pchSmbBlockBuf_[static_cast<std::size_t>(row)] = static_cast<std::uint8_t>(val);
    refreshPchSmbBlockPreview();
    lastError_ = 0;
}

int R9D05BoardEngPanel::onPchSmbScan() {
    core::IR84PchSmbusTransport *pch = activePchSmbus();
    if (!pch) {
        lastError_ = -ENODEV;
        setStatus(QStringLiteral("PCH / AMD FCH SMBus transport unavailable."), true);
        return lastError_;
    }
    const QString busLabel = (!pchSmbOverride_ && livePchSmbAdapter_)
                                 ? QString::fromLatin1(static_cast<LivePchSmbusAdapter *>(livePchSmbAdapter_.get())->busLabel())
                                 : QStringLiteral("override");
    core::R84PchSmbusController ctrl(*pch, core::R84S02bMode::SafeHardwareWrite);
    std::vector<std::uint8_t> addrs;
    const int rc = ctrl.populateValidAddresses(addrs);
    lastError_ = rc;
    clearResults();
    appendResultRow(QStringLiteral("pchsmb"), QStringLiteral("bus"), busLabel, QStringLiteral("active_smbus"));
    appendResultRow(QStringLiteral("pchsmb"), QStringLiteral("valid_addresses"),
                    addrs.empty() ? QStringLiteral("(none)") : formatByteVectorHex(addrs),
                    QStringLiteral("bus=%1 count=%2 rc=%3").arg(busLabel).arg(static_cast<int>(addrs.size())).arg(rc));
    setStatus(rc == 0 ? QStringLiteral("SMBus (%1) scan complete: %2 device(s).")
                            .arg(busLabel).arg(static_cast<int>(addrs.size()))
                      : QStringLiteral("SMBus (%1) scan failed (%2).").arg(busLabel).arg(rc),
              rc != 0);
    return rc;
}

int R9D05BoardEngPanel::onPchSmbRead() {
    core::IR84PchSmbusTransport *pch = activePchSmbus();
    if (!pch) {
        lastError_ = -ENODEV;
        setStatus(QStringLiteral("PCH / AMD FCH SMBus transport unavailable."), true);
        return lastError_;
    }
    const QString busLabel = (!pchSmbOverride_ && livePchSmbAdapter_)
                                 ? QString::fromLatin1(static_cast<LivePchSmbusAdapter *>(livePchSmbAdapter_.get())->busLabel())
                                 : QStringLiteral("override");
    std::uint64_t addr = 0, cmd = 0, val = 0;
    if (!parseUIntToken(pchSmbAddrEdit_->text(), 0xFFu, addr, true) ||
        !parseUIntToken(pchSmbCmdEdit_->text(), 0xFFu, cmd, true) ||
        !parseUIntToken(pchSmbValEdit_->text(), 0xFFFFu, val, true)) {
        lastError_ = -EINVAL;
        setStatus(QStringLiteral("Invalid PCH SMBus read parameters."), true);
        return lastError_;
    }
    core::R84PchSmbusController ctrl(*pch, core::R84S02bMode::SafeHardwareWrite);
    for (int i = 0; i < 32; ++i) {
        (void)ctrl.setBlockByte(i, pchSmbBlockBuf_[static_cast<std::size_t>(i)]);
    }
    const auto proto = static_cast<core::R84PchSmbusProtocol>(pchSmbProtoCombo_->currentData().toInt());
    const core::R84PchSmbusTransferResult res = ctrl.readTransfer(
        proto, static_cast<std::uint8_t>(addr), static_cast<std::uint8_t>(cmd),
        pchSmbCountSpin_->value(), static_cast<std::uint16_t>(val), pchSmbHexCheck_->isChecked());
    pchSmbBlockBuf_ = ctrl.blockBuffer();
    refreshPchSmbBlockPreview();
    lastError_ = res.error;
    clearResults();
    appendResultRow(QStringLiteral("pchsmb"), QStringLiteral("bus"), busLabel, QStringLiteral("active_smbus"));
    appendResultRow(QStringLiteral("pchsmb"), QStringLiteral("read_value"),
                    res.formattedValue.empty() ? hexWordQ(res.value) : QString::fromStdString(res.formattedValue),
                    QString::fromStdString(res.statusText));
    if (!res.blockBytes.empty()) {
        appendResultRow(QStringLiteral("pchsmb"), QStringLiteral("block_rx"),
                        formatByteVectorHex(res.blockBytes),
                        QStringLiteral("%1 bytes").arg(static_cast<int>(res.blockBytes.size())));
    }
    setStatus(res.error == 0 ? QStringLiteral("SMBus (%1) read OK.").arg(busLabel)
                             : QStringLiteral("SMBus (%1) read failed (%2): %3")
                                   .arg(busLabel).arg(res.error).arg(QString::fromStdString(res.statusText)),
              res.error != 0);
    return res.error;
}

int R9D05BoardEngPanel::onPchSmbWrite() {
    if (!pchSmbOverride_ && !ctx_.transports.mbSmb && !ctx_.transports.amdFchSmb &&
        !ctx_.transports.i2cDev && !ctx_.transports.lowLevel) {
        lastError_ = -ENODEV;
        setStatus(QStringLiteral("PCH / AMD FCH SMBus transport unavailable."), true);
        return lastError_;
    }
    const auto proto = static_cast<core::R84PchSmbusProtocol>(pchSmbProtoCombo_->currentData().toInt());
    if (proto == core::R84PchSmbusProtocol::I2cRead) {
        lastError_ = -EINVAL;
        setStatus(QStringLiteral("Choose Read! I2C Read protocol cannot be written."), true);
        return lastError_;
    }
    std::uint64_t addr = 0, cmd = 0, val = 0;
    if (!parseUIntToken(pchSmbAddrEdit_->text(), 0xFFu, addr, true) ||
        !parseUIntToken(pchSmbCmdEdit_->text(), 0xFFu, cmd, true) ||
        !parseUIntToken(pchSmbValEdit_->text(), 0xFFFFu, val, true)) {
        lastError_ = -EINVAL;
        setStatus(QStringLiteral("Invalid PCH SMBus write parameters."), true);
        return lastError_;
    }
    if (!confirmWrite(QStringLiteral("Confirm PCH SMBus Write"),
                      QStringLiteral("Write PCH/FCH SMBus addr %1 cmd %2 val %3 (%4)?")
                          .arg(hexByteQ(static_cast<std::uint8_t>(addr)))
                          .arg(hexByteQ(static_cast<std::uint8_t>(cmd)))
                          .arg(hexWordQ(static_cast<std::uint16_t>(val)))
                          .arg(pchSmbProtoCombo_->currentText()))) {
        return -ECANCELED;
    }

    core::IR84PchSmbusTransport *pch = activePchSmbus();
    if (!pch) {
        lastError_ = -ENODEV;
        setStatus(QStringLiteral("PCH / AMD FCH SMBus transport unavailable."), true);
        return lastError_;
    }
    const QString busLabel = (!pchSmbOverride_ && livePchSmbAdapter_)
                                 ? QString::fromLatin1(static_cast<LivePchSmbusAdapter *>(livePchSmbAdapter_.get())->busLabel())
                                 : QStringLiteral("override");

    core::R84PchSmbusController ctrl(*pch, core::R84S02bMode::SafeHardwareWrite);
    for (int i = 0; i < 32; ++i) {
        (void)ctrl.setBlockByte(i, pchSmbBlockBuf_[static_cast<std::size_t>(i)]);
    }
    const core::R84PchSmbusTransferResult res = ctrl.writeTransfer(
        proto, static_cast<std::uint8_t>(addr), static_cast<std::uint8_t>(cmd),
        pchSmbCountSpin_->value(), static_cast<std::uint16_t>(val));
    pchSmbBlockBuf_ = ctrl.blockBuffer();
    refreshPchSmbBlockPreview();
    lastError_ = res.error;
    clearResults();
    appendResultRow(QStringLiteral("pchsmb"), QStringLiteral("bus"), busLabel, QStringLiteral("active_smbus"));
    appendResultRow(QStringLiteral("pchsmb"), QStringLiteral("write_status"),
                    QString::fromStdString(res.statusText),
                    QStringLiteral("bus=%1 rc=%2").arg(busLabel).arg(res.error));
    setStatus(res.error == 0 ? QStringLiteral("SMBus (%1) write applied.").arg(busLabel)
                             : QStringLiteral("SMBus (%1) write failed (%2): %3")
                                   .arg(busLabel).arg(res.error).arg(QString::fromStdString(res.statusText)),
              res.error != 0);
    return res.error;
}

// ---------------------------------------------------------------------------
// Tab 3: NCT SIO (nct-sio)
// ---------------------------------------------------------------------------

QWidget *R9D05BoardEngPanel::buildNctSioTab() {
    auto *w = new QWidget(this);
    w->setObjectName(QStringLiteral("r9D05TabNctSio"));
    auto *lay = new QVBoxLayout(w);

    auto *flagsRow = new QHBoxLayout();
    sioNvlCheck_ = new QCheckBox(QStringLiteral("NVL (22 Voltage Rails)"), w);
    sioEcPresentCheck_ = new QCheckBox(QStringLiteral("EC Present"), w);
    sioEcPresentCheck_->setChecked(true);
    sioKoopCheck_ = new QCheckBox(QStringLiteral("KOOP"), w);
    sioItAsusCheck_ = new QCheckBox(QStringLiteral("IT ASUS"), w);
    sioItAsusCheck_->setChecked(true);
    auto *amdQuirkCombo = new QComboBox(w);
    amdQuirkCombo->setObjectName(QStringLiteral("r9D05NctSioAmdQuirkCombo"));
    amdQuirkCombo->addItem(QStringLiteral("AMD Quirk: Auto (1022:14B5/14D8/14E8)"), 0);
    amdQuirkCombo->addItem(QStringLiteral("AMD Quirk: Force On"), 1);
    amdQuirkCombo->addItem(QStringLiteral("AMD Quirk: Force Off"), 2);
    connect(amdQuirkCombo, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, [this](int) {
                liveSioInitialized_ = false;
                liveSbRmiInitialized_ = false;
            });
    auto *pollBtn = new QPushButton(QStringLiteral("Check Gate & Poll Telemetry"), w);
    pollBtn->setObjectName(QStringLiteral("r9D05NctSioPollBtn"));
    connect(pollBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onNctSioInitAndPoll);
    flagsRow->addWidget(sioNvlCheck_);
    flagsRow->addWidget(sioEcPresentCheck_);
    flagsRow->addWidget(sioKoopCheck_);
    flagsRow->addWidget(sioItAsusCheck_);
    flagsRow->addWidget(amdQuirkCombo);
    flagsRow->addWidget(pollBtn);
    flagsRow->addStretch(1);
    lay->addLayout(flagsRow);

    auto *grid = new QGridLayout();
    sioLdnEdit_ = new QLineEdit(QStringLiteral("0x0B"), w);
    sioCfgRegEdit_ = new QLineEdit(QStringLiteral("0x60"), w);
    sioCfgValEdit_ = new QLineEdit(QStringLiteral("0x00"), w);
    auto *rdCfgBtn = new QPushButton(QStringLiteral("Read Config"), w);
    connect(rdCfgBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onNctSioReadCfg);
    auto *wrCfgBtn = new QPushButton(QStringLiteral("Write Config (Confirm)"), w);
    wrCfgBtn->setObjectName(QStringLiteral("r9D05NctSioWriteCfgBtn"));
    connect(wrCfgBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onNctSioWriteCfg);
    grid->addWidget(new QLabel(QStringLiteral("SIO Cfg LDN / Reg / Val:"), w), 0, 0);
    grid->addWidget(sioLdnEdit_, 0, 1);
    grid->addWidget(sioCfgRegEdit_, 0, 2);
    grid->addWidget(sioCfgValEdit_, 0, 3);
    grid->addWidget(rdCfgBtn, 0, 4);
    grid->addWidget(wrCfgBtn, 0, 5);

    sioHwmBankSpin_ = new QSpinBox(w);
    sioHwmBankSpin_->setRange(0, 7);
    sioHwmBankSpin_->setValue(4);
    sioHwmRegEdit_ = new QLineEdit(QStringLiteral("0x80"), w);
    sioHwmValEdit_ = new QLineEdit(QStringLiteral("0x00"), w);
    auto *rdHwmBtn = new QPushButton(QStringLiteral("Read HWM"), w);
    connect(rdHwmBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onNctSioReadHwm);
    auto *wrHwmBtn = new QPushButton(QStringLiteral("Write HWM (Confirm)"), w);
    wrHwmBtn->setObjectName(QStringLiteral("r9D05NctSioWriteHwmBtn"));
    connect(wrHwmBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onNctSioWriteHwm);
    grid->addWidget(new QLabel(QStringLiteral("HWM Bank / Reg / Val:"), w), 1, 0);
    grid->addWidget(sioHwmBankSpin_, 1, 1);
    grid->addWidget(sioHwmRegEdit_, 1, 2);
    grid->addWidget(sioHwmValEdit_, 1, 3);
    grid->addWidget(rdHwmBtn, 1, 4);
    grid->addWidget(wrHwmBtn, 1, 5);

    sioSmbProtoCombo_ = new QComboBox(w);
    sioSmbProtoCombo_->setObjectName(QStringLiteral("r9D05NctSioSmbProtoCombo"));
    sioSmbProtoCombo_->addItem(QStringLiteral("Byte"), 0);
    sioSmbProtoCombo_->addItem(QStringLiteral("Word"), 1);
    sioSmbProtoCombo_->addItem(QStringLiteral("Block (RO)"), 2);
    sioSmbAddrEdit_ = new QLineEdit(QStringLiteral("0x78"), w);
    sioSmbRegEdit_ = new QLineEdit(QStringLiteral("0x00"), w);
    sioSmbValEdit_ = new QLineEdit(QStringLiteral("0x0000"), w);
    auto *scanSmbBtn = new QPushButton(QStringLiteral("Scan SIO SMB"), w);
    connect(scanSmbBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onNctSioScanSmb);
    auto *rdSmbBtn = new QPushButton(QStringLiteral("Read SIO SMB"), w);
    connect(rdSmbBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onNctSioReadSmb);
    auto *wrSmbBtn = new QPushButton(QStringLiteral("Write SIO SMB (Confirm)"), w);
    wrSmbBtn->setObjectName(QStringLiteral("r9D05NctSioWriteSmbBtn"));
    connect(wrSmbBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onNctSioWriteSmb);
    grid->addWidget(new QLabel(QStringLiteral("SIO SMB Proto / Addr / Reg / Val:"), w), 2, 0);
    grid->addWidget(sioSmbProtoCombo_, 2, 1);
    grid->addWidget(sioSmbAddrEdit_, 2, 2);
    grid->addWidget(sioSmbRegEdit_, 2, 3);
    grid->addWidget(sioSmbValEdit_, 2, 4);
    auto *smbBtns = new QHBoxLayout();
    smbBtns->addWidget(scanSmbBtn);
    smbBtns->addWidget(rdSmbBtn);
    smbBtns->addWidget(wrSmbBtn);
    grid->addLayout(smbBtns, 3, 1, 1, 5);

    sioSmbCfgCombo_ = new QComboBox(w);
    const auto &cmds = core::R84NctSioController::smbCommandTable();
    for (std::size_t i = 0; i < cmds.size(); ++i) {
        sioSmbCfgCombo_->addItem(
            QStringLiteral("%1 (%2)").arg(QString::fromLatin1(cmds[i].name), hexByteQ(cmds[i].offset)),
            static_cast<int>(cmds[i].offset));
    }
    sioSmbCfgValEdit_ = new QLineEdit(QStringLiteral("0x00"), w);
    auto *rdSmbCfgBtn = new QPushButton(QStringLiteral("Read SMB Cfg"), w);
    connect(rdSmbCfgBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onNctSioReadSmbCfg);
    auto *wrSmbCfgBtn = new QPushButton(QStringLiteral("Write SMB Cfg (Confirm)"), w);
    connect(wrSmbCfgBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onNctSioWriteSmbCfg);
    grid->addWidget(new QLabel(QStringLiteral("SIO SMB Cfg Reg / Val:"), w), 4, 0);
    grid->addWidget(sioSmbCfgCombo_, 4, 1, 1, 2);
    grid->addWidget(sioSmbCfgValEdit_, 4, 3);
    grid->addWidget(rdSmbCfgBtn, 4, 4);
    grid->addWidget(wrSmbCfgBtn, 4, 5);
    lay->addLayout(grid);
    lay->addStretch(1);
    return wrapInScrollArea(w, this);
}

int R9D05BoardEngPanel::onNctSioInitAndPoll() {
    int initRc = 0;
    core::IR84SioTransport *sio = activeSio(&initRc);
    if (!sio) {
        lastError_ = (initRc != 0) ? initRc : -ENODEV;
        setStatus(QStringLiteral("SIO transport unavailable / init failed (%1).").arg(lastError_), true);
        return lastError_;
    }
    core::R84NctSioController ctrl(*sio, ctx_.transports.ec.get(), core::R84S02bMode::SafeHardwareWrite);
    std::string gateErr;
    const int gateRc = ctrl.checkEntryGate(&gateErr);
    if (gateRc != 0) {
        lastError_ = gateRc;
        setStatus(QStringLiteral("NCT SIO entry gate failed (%1): %2").arg(gateRc).arg(QString::fromStdString(gateErr)), true);
        return gateRc;
    }
    const core::R84NctSioSnapshot snap = ctrl.pollTelemetry(
        sioNvlCheck_->isChecked(), sioEcPresentCheck_->isChecked(),
        sioKoopCheck_->isChecked(), sioItAsusCheck_->isChecked());
    lastError_ = snap.error;
    clearResults();
    QComboBox *quirkCombo = findChild<QComboBox *>(QStringLiteral("r9D05NctSioAmdQuirkCombo"));
    const int quirkMode = quirkCombo ? quirkCombo->currentData().toInt() : 0;
    bool resolvedAmdQuirk = (quirkMode == 1);
    bool autoDetectedAmdQuirk = false;
    if (!sioOverride_ && liveSioInitialized_) {
        resolvedAmdQuirk = property("r9D05ResolvedAmdQuirk").toBool();
        autoDetectedAmdQuirk = property("r9D05AutoDetectedAmdQuirk").toBool();
    }
    const QString quirkModeLabel =
        (quirkMode == 1) ? QStringLiteral("force_on")
                         : ((quirkMode == 2) ? QStringLiteral("force_off") : QStringLiteral("auto"));
    appendResultRow(QStringLiteral("nct-sio"), QStringLiteral("amd_quirk"),
                    resolvedAmdQuirk ? QStringLiteral("true") : QStringLiteral("false"),
                    QStringLiteral("mode=%1 auto_detected=%2")
                        .arg(quirkModeLabel,
                             autoDetectedAmdQuirk ? QStringLiteral("true") : QStringLiteral("false")));
    appendResultRow(QStringLiteral("nct-sio"), QStringLiteral("smb_base"),
                    QString::fromStdString(snap.smbBaseHex), QStringLiteral("vendor_id_hi=0xA3"));
    for (std::size_t i = 0; i < snap.voltages.size(); ++i) {
        const core::R84SioVoltageReading &v = snap.voltages[i];
        appendResultRow(QStringLiteral("nct-sio"), QString::fromLatin1(v.name),
                        QStringLiteral("%1 mV").arg(v.mv),
                        QStringLiteral("reg=%1 raw=%2").arg(hexByteQ(v.bank4Reg), hexByteQ(v.raw)));
    }
    for (std::size_t i = 0; i < snap.temps.size(); ++i) {
        const core::R84SioTempReading &t = snap.temps[i];
        appendResultRow(QStringLiteral("nct-sio"), QString::fromLatin1(t.name),
                        QStringLiteral("%1 C").arg(t.tempC),
                        QStringLiteral("reg=%1").arg(hexByteQ(t.bank4Reg)));
    }
    if (snap.hasEcCpuTemp) {
        appendResultRow(QStringLiteral("nct-sio"), QStringLiteral("EC_CPU_TEMP"),
                        QStringLiteral("%1 C").arg(snap.ecCpuTempC), QStringLiteral("EC[0,0x3B]"));
    }
    setStatus(snap.error == 0 ? QStringLiteral("NCT SIO poll complete (%1 voltages, %2 temps).")
                                    .arg(static_cast<int>(snap.voltages.size()))
                                    .arg(static_cast<int>(snap.temps.size()))
                              : QStringLiteral("NCT SIO telemetry error (%1).").arg(snap.error),
              snap.error != 0);
    return snap.error;
}

int R9D05BoardEngPanel::onNctSioReadCfg() {
    int initRc = 0;
    core::IR84SioTransport *sio = activeSio(&initRc);
    if (!sio) {
        lastError_ = (initRc != 0) ? initRc : -ENODEV;
        setStatus(QStringLiteral("SIO transport unavailable / init failed (%1).").arg(lastError_), true);
        return lastError_;
    }
    std::uint64_t ldn = 0, reg = 0;
    if (!parseUIntToken(sioLdnEdit_->text(), 0xFFu, ldn, true) ||
        !parseUIntToken(sioCfgRegEdit_->text(), 0xFFu, reg, true)) {
        lastError_ = -EINVAL;
        return lastError_;
    }
    core::R84NctSioController ctrl(*sio, ctx_.transports.ec.get(), core::R84S02bMode::SafeHardwareWrite);
    std::uint8_t out = 0u;
    const int rc = ctrl.readConfig(static_cast<std::uint8_t>(ldn), static_cast<std::uint8_t>(reg), out);
    lastError_ = rc;
    if (rc == 0) {
        sioCfgValEdit_->setText(hexByteQ(out));
        appendResultRow(QStringLiteral("nct-sio"), QStringLiteral("cfg_read"), hexByteQ(out),
                        QStringLiteral("LDN=%1 reg=%2").arg(hexByteQ(static_cast<std::uint8_t>(ldn)),
                                                            hexByteQ(static_cast<std::uint8_t>(reg))));
    }
    setStatus(rc == 0 ? QStringLiteral("SIO config read: %1").arg(hexByteQ(out))
                      : QStringLiteral("SIO config read failed (%1).").arg(rc), rc != 0);
    return rc;
}

int R9D05BoardEngPanel::onNctSioWriteCfg() {
    if (!sioOverride_ && !ctx_.transports.lowLevel) { lastError_ = -ENODEV; return lastError_; }
    std::uint64_t ldn = 0, reg = 0, val = 0;
    if (!parseUIntToken(sioLdnEdit_->text(), 0xFFu, ldn, true) ||
        !parseUIntToken(sioCfgRegEdit_->text(), 0xFFu, reg, true) ||
        !parseUIntToken(sioCfgValEdit_->text(), 0xFFu, val, true)) {
        lastError_ = -EINVAL;
        return lastError_;
    }
    if (!confirmWrite(QStringLiteral("Confirm SIO Config Write"),
                      QStringLiteral("Write SIO Config LDN %1 reg %2 = %3?")
                          .arg(hexByteQ(static_cast<std::uint8_t>(ldn)))
                          .arg(hexByteQ(static_cast<std::uint8_t>(reg)))
                          .arg(hexByteQ(static_cast<std::uint8_t>(val))))) {
        return -ECANCELED;
    }
    int initRc = 0;
    core::IR84SioTransport *sio = activeSio(&initRc);
    if (!sio) {
        lastError_ = (initRc != 0) ? initRc : -ENODEV;
        setStatus(QStringLiteral("SIO init failed (%1).").arg(lastError_), true);
        return lastError_;
    }
    core::R84NctSioController ctrl(*sio, ctx_.transports.ec.get(), core::R84S02bMode::SafeHardwareWrite);
    const int rc = ctrl.writeConfig(static_cast<std::uint8_t>(ldn),
                                    static_cast<std::uint8_t>(reg),
                                    static_cast<std::uint8_t>(val));
    lastError_ = rc;
    setStatus(rc == 0 ? QStringLiteral("SIO config written.")
                      : QStringLiteral("SIO config write failed (%1).").arg(rc), rc != 0);
    return rc;
}

int R9D05BoardEngPanel::onNctSioReadHwm() {
    int initRc = 0;
    core::IR84SioTransport *sio = activeSio(&initRc);
    if (!sio) {
        lastError_ = (initRc != 0) ? initRc : -ENODEV;
        setStatus(QStringLiteral("SIO transport unavailable / init failed (%1).").arg(lastError_), true);
        return lastError_;
    }
    std::uint64_t reg = 0;
    if (!parseUIntToken(sioHwmRegEdit_->text(), 0xFFu, reg, true)) {
        lastError_ = -EINVAL;
        return lastError_;
    }
    core::R84NctSioController ctrl(*sio, ctx_.transports.ec.get(), core::R84S02bMode::SafeHardwareWrite);
    std::uint8_t out = 0u;
    const int rc = ctrl.readHwm(static_cast<std::uint8_t>(sioHwmBankSpin_->value()),
                                static_cast<std::uint8_t>(reg), out);
    lastError_ = rc;
    if (rc == 0) {
        sioHwmValEdit_->setText(hexByteQ(out));
        appendResultRow(QStringLiteral("nct-sio"), QStringLiteral("hwm_read"), hexByteQ(out),
                        QStringLiteral("bank=%1 reg=%2").arg(sioHwmBankSpin_->value())
                            .arg(hexByteQ(static_cast<std::uint8_t>(reg))));
    }
    setStatus(rc == 0 ? QStringLiteral("SIO HWM read: %1").arg(hexByteQ(out))
                      : QStringLiteral("SIO HWM read failed (%1).").arg(rc), rc != 0);
    return rc;
}

int R9D05BoardEngPanel::onNctSioWriteHwm() {
    if (!sioOverride_ && !ctx_.transports.lowLevel) { lastError_ = -ENODEV; return lastError_; }
    std::uint64_t reg = 0, val = 0;
    if (!parseUIntToken(sioHwmRegEdit_->text(), 0xFFu, reg, true) ||
        !parseUIntToken(sioHwmValEdit_->text(), 0xFFu, val, true)) {
        lastError_ = -EINVAL;
        return lastError_;
    }
    if (!confirmWrite(QStringLiteral("Confirm SIO HWM Write"),
                      QStringLiteral("Write SIO HWM bank %1 reg %2 = %3?")
                          .arg(sioHwmBankSpin_->value())
                          .arg(hexByteQ(static_cast<std::uint8_t>(reg)))
                          .arg(hexByteQ(static_cast<std::uint8_t>(val))))) {
        return -ECANCELED;
    }
    int initRc = 0;
    core::IR84SioTransport *sio = activeSio(&initRc);
    if (!sio) {
        lastError_ = (initRc != 0) ? initRc : -ENODEV;
        setStatus(QStringLiteral("SIO init failed (%1).").arg(lastError_), true);
        return lastError_;
    }
    core::R84NctSioController ctrl(*sio, ctx_.transports.ec.get(), core::R84S02bMode::SafeHardwareWrite);
    const int rc = ctrl.writeHwm(static_cast<std::uint8_t>(sioHwmBankSpin_->value()),
                                 static_cast<std::uint8_t>(reg),
                                 static_cast<std::uint8_t>(val));
    lastError_ = rc;
    setStatus(rc == 0 ? QStringLiteral("SIO HWM written.")
                      : QStringLiteral("SIO HWM write failed (%1).").arg(rc), rc != 0);
    return rc;
}

int R9D05BoardEngPanel::onNctSioScanSmb() {
    int initRc = 0;
    core::IR84SioTransport *sio = activeSio(&initRc);
    if (!sio) {
        lastError_ = (initRc != 0) ? initRc : -ENODEV;
        setStatus(QStringLiteral("SIO transport unavailable / init failed (%1).").arg(lastError_), true);
        return lastError_;
    }
    core::R84NctSioController ctrl(*sio, ctx_.transports.ec.get(), core::R84S02bMode::SafeHardwareWrite);
    std::vector<std::uint8_t> addrs;
    const int rc = ctrl.populateValidSmbAddresses(addrs);
    lastError_ = rc;
    appendResultRow(QStringLiteral("nct-sio"), QStringLiteral("smb_scan"),
                    addrs.empty() ? QStringLiteral("(none)") : formatByteVectorHex(addrs),
                    QStringLiteral("rc=%1").arg(rc));
    setStatus(rc == 0 ? QStringLiteral("SIO SMBus scan complete: %1 hit(s).").arg(static_cast<int>(addrs.size()))
                      : QStringLiteral("SIO SMBus scan failed (%1).").arg(rc), rc != 0);
    return rc;
}

int R9D05BoardEngPanel::onNctSioReadSmb() {
    int initRc = 0;
    core::IR84SioTransport *sio = activeSio(&initRc);
    if (!sio) {
        lastError_ = (initRc != 0) ? initRc : -ENODEV;
        setStatus(QStringLiteral("SIO transport unavailable / init failed (%1).").arg(lastError_), true);
        return lastError_;
    }
    std::uint64_t addr = 0, reg = 0;
    if (!parseUIntToken(sioSmbAddrEdit_->text(), 0xFFu, addr, true) ||
        !parseUIntToken(sioSmbRegEdit_->text(), 0xFFu, reg, true)) {
        lastError_ = -EINVAL;
        return lastError_;
    }
    core::R84NctSioController ctrl(*sio, ctx_.transports.ec.get(), core::R84S02bMode::SafeHardwareWrite);
    const auto proto = static_cast<core::R84SioSmbProtocol>(sioSmbProtoCombo_->currentData().toInt());
    std::uint32_t out = 0u;
    std::string errMsg;
    const int rc = ctrl.readSmb(proto, static_cast<std::uint8_t>(addr),
                                static_cast<std::uint8_t>(reg), out, &errMsg);
    lastError_ = rc;
    if (rc == 0) {
        sioSmbValEdit_->setText(hexDwordQ(out));
        appendResultRow(QStringLiteral("nct-sio"), QStringLiteral("smb_read"), hexDwordQ(out),
                        sioSmbProtoCombo_->currentText());
    }
    setStatus(rc == 0 ? QStringLiteral("SIO SMBus read: %1").arg(hexDwordQ(out))
                      : QStringLiteral("SIO SMBus read failed (%1): %2").arg(rc).arg(QString::fromStdString(errMsg)),
              rc != 0);
    return rc;
}

int R9D05BoardEngPanel::onNctSioWriteSmb() {
    if (!sioOverride_ && !ctx_.transports.lowLevel) { lastError_ = -ENODEV; return lastError_; }
    const auto proto = static_cast<core::R84SioSmbProtocol>(sioSmbProtoCombo_->currentData().toInt());
    if (proto == core::R84SioSmbProtocol::Block) {
        lastError_ = -ENOTSUP;
        setStatus(QStringLiteral("SIO SMBus BLOCK Write Not Supported (-ENOTSUP, H07)."), true);
        return lastError_;
    }
    std::uint64_t addr = 0, reg = 0, val = 0;
    if (!parseUIntToken(sioSmbAddrEdit_->text(), 0xFFu, addr, true) ||
        !parseUIntToken(sioSmbRegEdit_->text(), 0xFFu, reg, true) ||
        !parseUIntToken(sioSmbValEdit_->text(), 0xFFFFu, val, true)) {
        lastError_ = -EINVAL;
        return lastError_;
    }
    if (!confirmWrite(QStringLiteral("Confirm SIO SMBus Write"),
                      QStringLiteral("Write SIO SMBus %1 addr %2 reg %3 = %4?")
                          .arg(sioSmbProtoCombo_->currentText())
                          .arg(hexByteQ(static_cast<std::uint8_t>(addr)))
                          .arg(hexByteQ(static_cast<std::uint8_t>(reg)))
                          .arg(hexWordQ(static_cast<std::uint16_t>(val))))) {
        return -ECANCELED;
    }
    int initRc = 0;
    core::IR84SioTransport *sio = activeSio(&initRc);
    if (!sio) {
        lastError_ = (initRc != 0) ? initRc : -ENODEV;
        setStatus(QStringLiteral("SIO init failed (%1).").arg(lastError_), true);
        return lastError_;
    }
    core::R84NctSioController ctrl(*sio, ctx_.transports.ec.get(), core::R84S02bMode::SafeHardwareWrite);
    std::string errMsg;
    const int rc = ctrl.writeSmb(proto, static_cast<std::uint8_t>(addr),
                                 static_cast<std::uint8_t>(reg),
                                 static_cast<std::uint16_t>(val), &errMsg);
    lastError_ = rc;
    setStatus(rc == 0 ? QStringLiteral("SIO SMBus write applied.")
                      : QStringLiteral("SIO SMBus write failed (%1): %2").arg(rc).arg(QString::fromStdString(errMsg)),
              rc != 0);
    return rc;
}

int R9D05BoardEngPanel::onNctSioReadSmbCfg() {
    int initRc = 0;
    core::IR84SioTransport *sio = activeSio(&initRc);
    if (!sio) {
        lastError_ = (initRc != 0) ? initRc : -ENODEV;
        setStatus(QStringLiteral("SIO transport unavailable / init failed (%1).").arg(lastError_), true);
        return lastError_;
    }
    const std::uint8_t off = static_cast<std::uint8_t>(sioSmbCfgCombo_->currentData().toInt());
    core::R84NctSioController ctrl(*sio, ctx_.transports.ec.get(), core::R84S02bMode::SafeHardwareWrite);
    std::uint8_t out = 0u;
    const int rc = ctrl.readSmbCfg(off, out);
    lastError_ = rc;
    if (rc == 0) {
        sioSmbCfgValEdit_->setText(hexByteQ(out));
        appendResultRow(QStringLiteral("nct-sio"), QStringLiteral("smb_cfg_read"),
                        hexByteQ(out), sioSmbCfgCombo_->currentText());
    }
    setStatus(rc == 0 ? QStringLiteral("SIO SMB Cfg[%1] = %2").arg(hexByteQ(off), hexByteQ(out))
                      : QStringLiteral("SIO SMB Cfg read failed (%1).").arg(rc), rc != 0);
    return rc;
}

int R9D05BoardEngPanel::onNctSioWriteSmbCfg() {
    if (!sioOverride_ && !ctx_.transports.lowLevel) { lastError_ = -ENODEV; return lastError_; }
    const std::uint8_t off = static_cast<std::uint8_t>(sioSmbCfgCombo_->currentData().toInt());
    std::uint64_t val = 0;
    if (!parseUIntToken(sioSmbCfgValEdit_->text(), 0xFFu, val, true)) {
        lastError_ = -EINVAL;
        return lastError_;
    }
    if (!confirmWrite(QStringLiteral("Confirm SIO SMB Cfg Write"),
                      QStringLiteral("Write SIO SMB Cfg %1 = %2?")
                          .arg(sioSmbCfgCombo_->currentText(), hexByteQ(static_cast<std::uint8_t>(val))))) {
        return -ECANCELED;
    }
    int initRc = 0;
    core::IR84SioTransport *sio = activeSio(&initRc);
    if (!sio) {
        lastError_ = (initRc != 0) ? initRc : -ENODEV;
        setStatus(QStringLiteral("SIO init failed (%1).").arg(lastError_), true);
        return lastError_;
    }
    core::R84NctSioController ctrl(*sio, ctx_.transports.ec.get(), core::R84S02bMode::SafeHardwareWrite);
    const int rc = ctrl.writeSmbCfg(off, static_cast<std::uint8_t>(val));
    lastError_ = rc;
    setStatus(rc == 0 ? QStringLiteral("SIO SMB Cfg written.")
                      : QStringLiteral("SIO SMB Cfg write failed (%1).").arg(rc), rc != 0);
    return rc;
}

// ---------------------------------------------------------------------------
// Tab 4: PECI (peci)
// ---------------------------------------------------------------------------

QWidget *R9D05BoardEngPanel::buildPeciTab() {
    auto *w = new QWidget(this);
    w->setObjectName(QStringLiteral("r9D05TabPeci"));
    auto *lay = new QVBoxLayout(w);

    auto *grid = new QGridLayout();
    peciPresetCombo_ = new QComboBox(w);
    peciPresetCombo_->setObjectName(QStringLiteral("r9D05PeciPresetCombo"));
    peciPresetCombo_->addItem(QStringLiteral("PkgConfig (0xA1 / 0xA5)"), 0);
    peciPresetCombo_->addItem(QStringLiteral("IA MSR (0xB1 / 0xB5)"), 1);
    peciPresetCombo_->addItem(QStringLiteral("PCI Config Local (0xE1 / 0xE5)"), 2);
    peciPresetCombo_->addItem(QStringLiteral("PCI Config (0x61 / 0x65)"), 3);
    peciWriteDirCheck_ = new QCheckBox(QStringLiteral("Write Preset"), w);
    connect(peciPresetCombo_, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D05BoardEngPanel::onPeciPresetChanged);
    connect(peciWriteDirCheck_, &QCheckBox::toggled, this, &R9D05BoardEngPanel::onPeciPresetChanged);

    peciAddrEdit_ = new QLineEdit(QStringLiteral("0x30"), w);
    peciCmdEdit_ = new QLineEdit(QStringLiteral("0xA1"), w);
    peciWrLenSpin_ = new QSpinBox(w);
    peciWrLenSpin_->setObjectName(QStringLiteral("r9D05PeciWrLenSpin"));
    peciWrLenSpin_->setRange(-1, static_cast<int>(core::R84SioPeciTransport::kMaxWrLen));
    peciWrLenSpin_->setValue(-1);
    peciWrLenSpin_->setSpecialValueText(QStringLiteral("Auto (-1)"));
    peciRdLenSpin_ = new QSpinBox(w);
    peciRdLenSpin_->setRange(0, 9);
    peciRdLenSpin_->setValue(5);
    peciWrDataEdit_ = new QLineEdit(QStringLiteral("0x00 0x00 0x00 0x00"), w);
    peciScanStartMsrEdit_ = new QLineEdit(QStringLiteral("0x0000"), w);
    peciScanEndMsrEdit_ = new QLineEdit(QStringLiteral("0x000F"), w);

    grid->addWidget(new QLabel(QStringLiteral("Preset:"), w), 0, 0);
    grid->addWidget(peciPresetCombo_, 0, 1);
    grid->addWidget(peciWriteDirCheck_, 0, 2);
    grid->addWidget(new QLabel(QStringLiteral("Client Addr:"), w), 1, 0);
    grid->addWidget(peciAddrEdit_, 1, 1);
    grid->addWidget(new QLabel(QStringLiteral("Command:"), w), 1, 2);
    grid->addWidget(peciCmdEdit_, 1, 3);
    grid->addWidget(new QLabel(QStringLiteral("WrLen (-1=Auto..14):"), w), 2, 0);
    grid->addWidget(peciWrLenSpin_, 2, 1);
    grid->addWidget(new QLabel(QStringLiteral("RdLen (0..9):"), w), 2, 2);
    grid->addWidget(peciRdLenSpin_, 2, 3);
    grid->addWidget(new QLabel(QStringLiteral("WrData (hex bytes):"), w), 3, 0);
    grid->addWidget(peciWrDataEdit_, 3, 1, 1, 3);
    grid->addWidget(new QLabel(QStringLiteral("Scan MSR Start..End:"), w), 4, 0);
    grid->addWidget(peciScanStartMsrEdit_, 4, 1);
    grid->addWidget(peciScanEndMsrEdit_, 4, 2);
    lay->addLayout(grid);

    auto *btnRow = new QHBoxLayout();
    auto *initBtn = new QPushButton(QStringLiteral("Init PECI (Confirm)"), w);
    initBtn->setObjectName(QStringLiteral("r9D05PeciInitBtn"));
    connect(initBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onPeciInit);
    auto *dibBtn = new QPushButton(QStringLiteral("Get DIB"), w);
    dibBtn->setObjectName(QStringLiteral("r9D05PeciGetDibBtn"));
    connect(dibBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onPeciGetDib);
    auto *tempBtn = new QPushButton(QStringLiteral("Get Temp"), w);
    tempBtn->setObjectName(QStringLiteral("r9D05PeciGetTempBtn"));
    connect(tempBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onPeciGetTemp);
    auto *rdBtn = new QPushButton(QStringLiteral("Custom Read"), w);
    rdBtn->setObjectName(QStringLiteral("r9D05PeciReadBtn"));
    connect(rdBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onPeciCustomRead);
    auto *wrBtn = new QPushButton(QStringLiteral("Custom Write (Single-Shot, Confirm)"), w);
    wrBtn->setObjectName(QStringLiteral("r9D05PeciWriteBtn"));
    connect(wrBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onPeciCustomWrite);
    auto *scanBtn = new QPushButton(QStringLiteral("Scan MSRs"), w);
    connect(scanBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onPeciScanMsrs);
    btnRow->addWidget(initBtn);
    btnRow->addWidget(dibBtn);
    btnRow->addWidget(tempBtn);
    btnRow->addWidget(rdBtn);
    btnRow->addWidget(wrBtn);
    btnRow->addWidget(scanBtn);
    lay->addLayout(btnRow);

    peciReplyLabel_ = new QLabel(QStringLiteral("PECI reply: idle"), w);
    peciReplyLabel_->setWordWrap(true);
    lay->addWidget(peciReplyLabel_);
    lay->addStretch(1);
    return wrapInScrollArea(w, this);
}

void R9D05BoardEngPanel::onPeciPresetChanged() {
    const auto group = static_cast<core::R84PeciPresetGroup>(peciPresetCombo_->currentData().toInt());
    const core::R84PeciPresetParams p = core::R84PeciController::presetParams(group, peciWriteDirCheck_->isChecked());
    peciCmdEdit_->setText(hexByteQ(p.cmd));
    if (peciWrLenSpin_) peciWrLenSpin_->setValue(static_cast<int>(p.wrLen));
    peciRdLenSpin_->setValue(static_cast<int>(p.rdLen));
}

int R9D05BoardEngPanel::onPeciInit() {
    if (!peciOverride_ && !sioOverride_ && !ctx_.transports.lowLevel) {
        lastError_ = -ENODEV;
        setStatus(QStringLiteral("PECI transport unavailable."), true);
        return lastError_;
    }
    if (!confirmWrite(QStringLiteral("Confirm PECI Init"),
                      QStringLiteral("Stop EC PECI polling (EC[1,0x38]=0) and enable SIO virtual temp (Bank 7 Reg 0x04)?"))) {
        return -ECANCELED;
    }
    std::string cpuVendor;
    const int intelRc = core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor);
    if (intelRc != 0) {
        lastError_ = intelRc;
        const QString msg = QStringLiteral("PECI is Intel-only; refused on non-Intel host (%1).")
                                .arg(QString::fromStdString(cpuVendor.empty() ? std::string("unknown") : cpuVendor));
        if (peciReplyLabel_) peciReplyLabel_->setText(msg);
        setStatus(msg, true);
        return intelRc;
    }
    int initRc = 0;
    core::IR84PeciTransport *peci = activePeci(&initRc);
    if (!peci) {
        lastError_ = (initRc != 0) ? initRc : -ENODEV;
        setStatus(QStringLiteral("PECI / SIO init failed (%1).").arg(lastError_), true);
        return lastError_;
    }
    core::R84PeciController ctrl(*peci, core::R84S02bMode::SafeHardwareWrite);
    const int rc = ctrl.initialize();
    lastError_ = rc;
    setStatus(rc == 0 ? QStringLiteral("PECI initialized.") : QStringLiteral("PECI init failed (%1).").arg(rc), rc != 0);
    return rc;
}

int R9D05BoardEngPanel::onPeciGetDib() {
    std::string cpuVendor;
    const int intelRc = core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor);
    if (intelRc != 0) {
        lastError_ = intelRc;
        const QString msg = QStringLiteral("PECI is Intel-only; refused on non-Intel host (%1).")
                                .arg(QString::fromStdString(cpuVendor.empty() ? std::string("unknown") : cpuVendor));
        if (peciReplyLabel_) peciReplyLabel_->setText(msg);
        setStatus(msg, true);
        return intelRc;
    }
    int initRc = 0;
    core::IR84PeciTransport *peci = activePeci(&initRc);
    if (!peci) {
        lastError_ = (initRc != 0) ? initRc : -ENODEV;
        setStatus(QStringLiteral("PECI transport unavailable / init failed (%1).").arg(lastError_), true);
        return lastError_;
    }
    std::uint64_t addr = 0;
    if (!parseUIntToken(peciAddrEdit_->text(), 0xFFu, addr, true)) { lastError_ = -EINVAL; return lastError_; }
    core::R84PeciController ctrl(*peci, core::R84S02bMode::SafeHardwareWrite);
    const core::R84PeciReply r = ctrl.getDib(static_cast<std::uint8_t>(addr));
    lastError_ = r.error;
    const QString ccText = QString::fromLatin1(core::R84PeciController::decodeCompletionCode(r.completionCode));
    const core::R84PeciFcsDecoded fcs = core::R84PeciController::decodeFcsStatus(r.fcsStatus);
    const QString summary = QStringLiteral("DIB: CC=%1 (%2) EAX=%3 EDX=%4 %5")
                                .arg(hexByteQ(r.completionCode), ccText, hexDwordQ(r.eax), hexDwordQ(r.edx),
                                     QString::fromStdString(fcs.summary));
    peciReplyLabel_->setText(summary);
    clearResults();
    appendResultRow(QStringLiteral("peci"), QStringLiteral("get_dib"), hexDwordQ(r.eax), summary);
    if (r.error == 0) {
        const std::uint8_t dibDomains = static_cast<std::uint8_t>(r.eax & 0xFFu);
        const std::uint8_t dibRevision = static_cast<std::uint8_t>((r.eax >> 8u) & 0xFFu);
        appendResultRow(QStringLiteral("peci"), QStringLiteral("dib_domains"), QString::number(dibDomains),
                        QStringLiteral("dib_revision=%1").arg(hexByteQ(dibRevision)));
        setStatus(summary, false);
    } else {
        setStatus(QStringLiteral("PECI Get DIB failed (%1): CC=%2 (%3) %4")
                      .arg(r.error).arg(hexByteQ(r.completionCode), ccText, QString::fromStdString(fcs.summary)),
                  true);
    }
    return r.error;
}

int R9D05BoardEngPanel::onPeciGetTemp() {
    std::string cpuVendor;
    const int intelRc = core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor);
    if (intelRc != 0) {
        lastError_ = intelRc;
        const QString msg = QStringLiteral("PECI is Intel-only; refused on non-Intel host (%1).")
                                .arg(QString::fromStdString(cpuVendor.empty() ? std::string("unknown") : cpuVendor));
        if (peciReplyLabel_) peciReplyLabel_->setText(msg);
        setStatus(msg, true);
        return intelRc;
    }
    int initRc = 0;
    core::IR84PeciTransport *peci = activePeci(&initRc);
    if (!peci) {
        lastError_ = (initRc != 0) ? initRc : -ENODEV;
        setStatus(QStringLiteral("PECI transport unavailable / init failed (%1).").arg(lastError_), true);
        return lastError_;
    }
    std::uint64_t addr = 0;
    if (!parseUIntToken(peciAddrEdit_->text(), 0xFFu, addr, true)) { lastError_ = -EINVAL; return lastError_; }
    core::R84PeciController ctrl(*peci, core::R84S02bMode::SafeHardwareWrite);
    int tempC = 0;
    unsigned shots = 0;
    const int rc = ctrl.getTempC(static_cast<std::uint8_t>(addr), tempC, &shots);
    lastError_ = rc;
    clearResults();
    if (rc == 0) {
        const QString msg = QStringLiteral("PECI Temp = %1 C (shots=%2)").arg(tempC).arg(shots);
        peciReplyLabel_->setText(msg);
        appendResultRow(QStringLiteral("peci"), QStringLiteral("temp_c"), QString::number(tempC), msg);
        setStatus(msg, false);
    } else {
        const QString errMsg = QStringLiteral("PECI GetTemp failed (%1): no response / sensor error").arg(rc);
        peciReplyLabel_->setText(errMsg);
        appendResultRow(QStringLiteral("peci"), QStringLiteral("error"), QString::number(rc), errMsg);
        setStatus(errMsg, true);
    }
    return rc;
}

int R9D05BoardEngPanel::onPeciCustomRead() {
    std::string cpuVendor;
    const int intelRc = core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor);
    if (intelRc != 0) {
        lastError_ = intelRc;
        const QString msg = QStringLiteral("PECI is Intel-only; refused on non-Intel host (%1).")
                                .arg(QString::fromStdString(cpuVendor.empty() ? std::string("unknown") : cpuVendor));
        if (peciReplyLabel_) peciReplyLabel_->setText(msg);
        setStatus(msg, true);
        return intelRc;
    }
    int initRc = 0;
    core::IR84PeciTransport *peci = activePeci(&initRc);
    if (!peci) {
        lastError_ = (initRc != 0) ? initRc : -ENODEV;
        setStatus(QStringLiteral("PECI transport unavailable / init failed (%1).").arg(lastError_), true);
        return lastError_;
    }
    std::uint64_t addr = 0, cmd = 0;
    std::vector<std::uint8_t> wrData;
    if (!parseUIntToken(peciAddrEdit_->text(), 0xFFu, addr, true) ||
        !parseUIntToken(peciCmdEdit_->text(), 0xFFu, cmd, true) ||
        !parseHexByteList(peciWrDataEdit_->text(), wrData)) {
        lastError_ = -EINVAL;
        setStatus(QStringLiteral("Invalid PECI read parameters."), true);
        return lastError_;
    }
    core::R84PeciController ctrl(*peci, core::R84S02bMode::SafeHardwareWrite);
    const int wrLen = peciWrLenSpin_ ? peciWrLenSpin_->value() : -1;
    const core::R84PeciReply r = ctrl.customRead(
        static_cast<std::uint8_t>(addr), static_cast<std::uint8_t>(cmd),
        wrData, static_cast<std::uint8_t>(peciRdLenSpin_->value()), wrLen);
    lastError_ = r.error;
    const QString ccText = QString::fromLatin1(core::R84PeciController::decodeCompletionCode(r.completionCode));
    const QString summary = QStringLiteral("Read CC=%1 (%2) EAX=%3 EDX=%4 FCS=%5 shots=%6")
                                .arg(hexByteQ(r.completionCode), ccText, hexDwordQ(r.eax), hexDwordQ(r.edx),
                                     hexByteQ(r.fcsStatus))
                                .arg(r.shotsExecuted);
    peciReplyLabel_->setText(summary);
    clearResults();
    appendResultRow(QStringLiteral("peci"), QStringLiteral("custom_read"), hexDwordQ(r.eax), summary);
    setStatus(r.error == 0 ? summary
                           : QStringLiteral("PECI read failed (%1): CC=%2 (%3) FCS=%4")
                                 .arg(r.error).arg(hexByteQ(r.completionCode), ccText, hexByteQ(r.fcsStatus)),
              r.error != 0);
    return r.error;
}

int R9D05BoardEngPanel::onPeciCustomWrite() {
    if (!peciOverride_ && !sioOverride_ && !ctx_.transports.lowLevel) {
        lastError_ = -ENODEV;
        setStatus(QStringLiteral("PECI transport unavailable."), true);
        return lastError_;
    }
    std::uint64_t addr = 0, cmd = 0;
    std::vector<std::uint8_t> wrData;
    if (!parseUIntToken(peciAddrEdit_->text(), 0xFFu, addr, true) ||
        !parseUIntToken(peciCmdEdit_->text(), 0xFFu, cmd, true) ||
        !parseHexByteList(peciWrDataEdit_->text(), wrData)) {
        lastError_ = -EINVAL;
        setStatus(QStringLiteral("Invalid PECI write parameters."), true);
        return lastError_;
    }
    if (!confirmWrite(QStringLiteral("Confirm PECI Single-Shot Write"),
                      QStringLiteral("Send single-shot PECI write addr=%1 cmd=%2 bytes=[%3]?")
                          .arg(hexByteQ(static_cast<std::uint8_t>(addr)),
                               hexByteQ(static_cast<std::uint8_t>(cmd)),
                               formatByteVectorHex(wrData)))) {
        return -ECANCELED;
    }
    std::string cpuVendor;
    const int intelRc = core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor);
    if (intelRc != 0) {
        lastError_ = intelRc;
        const QString msg = QStringLiteral("PECI is Intel-only; refused on non-Intel host (%1).")
                                .arg(QString::fromStdString(cpuVendor.empty() ? std::string("unknown") : cpuVendor));
        if (peciReplyLabel_) peciReplyLabel_->setText(msg);
        setStatus(msg, true);
        return intelRc;
    }
    int initRc = 0;
    core::IR84PeciTransport *peci = activePeci(&initRc);
    if (!peci) {
        lastError_ = (initRc != 0) ? initRc : -ENODEV;
        setStatus(QStringLiteral("PECI / SIO init failed (%1).").arg(lastError_), true);
        return lastError_;
    }
    core::R84PeciController ctrl(*peci, core::R84S02bMode::SafeHardwareWrite);
    const int wrLen = peciWrLenSpin_ ? peciWrLenSpin_->value() : -1;
    const std::uint8_t rdLen = (peciWriteDirCheck_ && peciWriteDirCheck_->isChecked() && peciRdLenSpin_)
                                   ? static_cast<std::uint8_t>(peciRdLenSpin_->value())
                                   : 1u;
    const core::R84PeciReply r = ctrl.customWrite(
        static_cast<std::uint8_t>(addr), static_cast<std::uint8_t>(cmd), wrData, wrLen, rdLen);
    lastError_ = r.error;
    const QString ccText = QString::fromLatin1(core::R84PeciController::decodeCompletionCode(r.completionCode));
    const QString summary = QStringLiteral("Write CC=%1 (%2) FCS=%3 shots=%4")
                                .arg(hexByteQ(r.completionCode), ccText, hexByteQ(r.fcsStatus)).arg(r.shotsExecuted);
    peciReplyLabel_->setText(summary);
    clearResults();
    appendResultRow(QStringLiteral("peci"), QStringLiteral("custom_write"), hexByteQ(r.completionCode), summary);
    setStatus(r.error == 0 ? summary
                           : QStringLiteral("PECI write failed (%1): CC=%2 (%3) FCS=%4")
                                 .arg(r.error).arg(hexByteQ(r.completionCode), ccText, hexByteQ(r.fcsStatus)),
              r.error != 0);
    return r.error;
}

int R9D05BoardEngPanel::onPeciScanMsrs() {
    std::string cpuVendor;
    const int intelRc = core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor);
    if (intelRc != 0) {
        lastError_ = intelRc;
        const QString msg = QStringLiteral("PECI is Intel-only; refused on non-Intel host (%1).")
                                .arg(QString::fromStdString(cpuVendor.empty() ? std::string("unknown") : cpuVendor));
        if (peciReplyLabel_) peciReplyLabel_->setText(msg);
        setStatus(msg, true);
        return intelRc;
    }
    int initRc = 0;
    core::IR84PeciTransport *peci = activePeci(&initRc);
    if (!peci) {
        lastError_ = (initRc != 0) ? initRc : -ENODEV;
        setStatus(QStringLiteral("PECI transport unavailable / init failed (%1).").arg(lastError_), true);
        return lastError_;
    }
    std::uint64_t addr = 0, startMsr = 0, endMsr = 0;
    if (!parseUIntToken(peciAddrEdit_->text(), 0xFFu, addr, true) ||
        !parseUIntToken(peciScanStartMsrEdit_->text(), 0xFFFFu, startMsr, true) ||
        !parseUIntToken(peciScanEndMsrEdit_->text(), 0xFFFFu, endMsr, true)) {
        lastError_ = -EINVAL;
        return lastError_;
    }
    core::R84PeciController ctrl(*peci, core::R84S02bMode::SafeHardwareWrite);
    std::vector<std::uint16_t> supported;
    const int rc = ctrl.scanSupportedMsrs(static_cast<std::uint8_t>(addr),
                                          static_cast<std::uint16_t>(startMsr),
                                          static_cast<std::uint16_t>(endMsr),
                                          supported);
    lastError_ = rc;
    clearResults();
    QStringList hits;
    for (std::size_t i = 0; i < supported.size(); ++i) hits.push_back(hexWordQ(supported[i]));
    appendResultRow(QStringLiteral("peci"), QStringLiteral("supported_msrs"),
                    hits.isEmpty() ? QStringLiteral("(none)") : hits.join(QLatin1Char(' ')),
                    QStringLiteral("count=%1 rc=%2").arg(hits.size()).arg(rc));
    setStatus(rc == 0 ? QStringLiteral("PECI MSR scan found %1 supported MSR(s).").arg(hits.size())
                      : QStringLiteral("PECI MSR scan failed (%1).").arg(rc), rc != 0);
    return rc;
}

// ---------------------------------------------------------------------------
// Tab 5: SB-RMI (sbrmi)
// ---------------------------------------------------------------------------

QWidget *R9D05BoardEngPanel::buildSbRmiTab() {
    auto *w = new QWidget(this);
    w->setObjectName(QStringLiteral("r9D05TabSbRmi"));
    auto *lay = new QVBoxLayout(w);

    auto *grid = new QGridLayout();
    sbRmiAddrEdit_ = new QLineEdit(QStringLiteral("0x78"), w);
    sbRmiRegEdit_ = new QLineEdit(QStringLiteral("0x00"), w);
    sbRmiValEdit_ = new QLineEdit(QStringLiteral("0x00"), w);
    sbRmiTsiMaskSpin_ = new QSpinBox(w);
    sbRmiTsiMaskSpin_->setRange(0, 3);

    sbRmiMbPresetCombo_ = new QComboBox(w);
    const auto &mbPresets = core::R84SbRmiController::mailboxPresets();
    for (std::size_t i = 0; i < mbPresets.size(); ++i) {
        sbRmiMbPresetCombo_->addItem(
            QStringLiteral("%1 (%2)").arg(QString::fromLatin1(mbPresets[i].name), hexByteQ(mbPresets[i].cmd)),
            static_cast<int>(mbPresets[i].cmd));
    }
    sbRmiMbCmdEdit_ = new QLineEdit(QStringLiteral("0x31"), w);
    sbRmiMbDataEdit_ = new QLineEdit(QStringLiteral("0x00 0x00 0x00 0x00"), w);
    connect(sbRmiMbPresetCombo_, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D05BoardEngPanel::onSbRmiMailboxPresetChanged);

    sbRmiPcPresetCombo_ = new QComboBox(w);
    const auto &pcPresets = core::R84SbRmiController::processCallPresets();
    for (std::size_t i = 0; i < pcPresets.size(); ++i) {
        sbRmiPcPresetCombo_->addItem(
            QStringLiteral("%1 (cmd=%2)").arg(QString::fromLatin1(pcPresets[i].name), hexByteQ(pcPresets[i].cmd)),
            static_cast<int>(i));
    }
    sbRmiPcCmdEdit_ = new QLineEdit(QStringLiteral("0x73"), w);
    sbRmiPcDataEdit_ = new QLineEdit(QStringLiteral("0x86 0x00 0x00 0x00 0x00 0x00 0x00"), w);
    connect(sbRmiPcPresetCombo_, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D05BoardEngPanel::onSbRmiProcessPresetChanged);

    grid->addWidget(new QLabel(QStringLiteral("Addr / Reg / Val:"), w), 0, 0);
    grid->addWidget(sbRmiAddrEdit_, 0, 1);
    grid->addWidget(sbRmiRegEdit_, 0, 2);
    grid->addWidget(sbRmiValEdit_, 0, 3);
    grid->addWidget(new QLabel(QStringLiteral("TSI Agent Mask (0..3):"), w), 1, 0);
    grid->addWidget(sbRmiTsiMaskSpin_, 1, 1);
    grid->addWidget(new QLabel(QStringLiteral("Mailbox Preset / Cmd / 4B Data:"), w), 2, 0);
    grid->addWidget(sbRmiMbPresetCombo_, 2, 1);
    grid->addWidget(sbRmiMbCmdEdit_, 2, 2);
    grid->addWidget(sbRmiMbDataEdit_, 2, 3);
    grid->addWidget(new QLabel(QStringLiteral("ProcessCall Preset / Cmd / Data:"), w), 3, 0);
    grid->addWidget(sbRmiPcPresetCombo_, 3, 1);
    grid->addWidget(sbRmiPcCmdEdit_, 3, 2);
    grid->addWidget(sbRmiPcDataEdit_, 3, 3);
    lay->addLayout(grid);

    auto *btnRow = new QHBoxLayout();
    auto *initBtn = new QPushButton(QStringLiteral("Init SB-RMI (Confirm)"), w);
    connect(initBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onSbRmiInit);
    auto *tsiBtn = new QPushButton(QStringLiteral("Toggle TSI (Confirm)"), w);
    connect(tsiBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onSbRmiToggleTsi);
    auto *rdBtn = new QPushButton(QStringLiteral("Read Byte"), w);
    connect(rdBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onSbRmiReadByte);
    auto *wrBtn = new QPushButton(QStringLiteral("Write Byte (Confirm)"), w);
    wrBtn->setObjectName(QStringLiteral("r9D05SbRmiWriteBtn"));
    connect(wrBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onSbRmiWriteByte);
    auto *mbBtn = new QPushButton(QStringLiteral("Send Mailbox (Confirm)"), w);
    mbBtn->setObjectName(QStringLiteral("r9D05SbRmiMailboxBtn"));
    connect(mbBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onSbRmiSendMailbox);
    auto *pcBtn = new QPushButton(QStringLiteral("Send ProcessCall (Confirm)"), w);
    connect(pcBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onSbRmiSendProcessCall);
    auto *scanBtn = new QPushButton(QStringLiteral("Scan Addrs"), w);
    connect(scanBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onSbRmiScanAddrs);
    btnRow->addWidget(initBtn);
    btnRow->addWidget(tsiBtn);
    btnRow->addWidget(rdBtn);
    btnRow->addWidget(wrBtn);
    btnRow->addWidget(mbBtn);
    btnRow->addWidget(pcBtn);
    btnRow->addWidget(scanBtn);
    lay->addLayout(btnRow);

    sbRmiReplyLabel_ = new QLabel(QStringLiteral("SB-RMI reply: idle"), w);
    sbRmiReplyLabel_->setWordWrap(true);
    lay->addWidget(sbRmiReplyLabel_);
    lay->addStretch(1);
    return wrapInScrollArea(w, this);
}

void R9D05BoardEngPanel::onSbRmiMailboxPresetChanged() {
    const std::uint8_t cmd = static_cast<std::uint8_t>(sbRmiMbPresetCombo_->currentData().toInt());
    if (cmd != 0u) sbRmiMbCmdEdit_->setText(hexByteQ(cmd));
}

void R9D05BoardEngPanel::onSbRmiProcessPresetChanged() {
    const int idx = sbRmiPcPresetCombo_->currentData().toInt();
    const auto &presets = core::R84SbRmiController::processCallPresets();
    if (idx >= 0 && static_cast<std::size_t>(idx) < presets.size()) {
        const core::R84SbRmiProcessPreset &p = presets[static_cast<std::size_t>(idx)];
        if (p.cmd != 0u) sbRmiPcCmdEdit_->setText(hexByteQ(p.cmd));
    }
}

int R9D05BoardEngPanel::onSbRmiInit() {
    if (!sbRmiOverride_ && !ctx_.transports.lowLevel) {
        lastError_ = -ENODEV;
        setStatus(QStringLiteral("SB-RMI transport unavailable."), true);
        return lastError_;
    }
    if (!confirmWrite(QStringLiteral("Confirm SB-RMI Init"),
                      QStringLiteral("Write EC[0,0x28]=0 to initialize SB-RMI routing?"))) {
        return -ECANCELED;
    }
    std::string cpuVendor;
    const int amdRc = core::r9RequireAmdLiveHost(ctx_.transports, &cpuVendor);
    if (amdRc != 0) {
        lastError_ = amdRc;
        const QString msg = QStringLiteral("SB-RMI is AMD-only; refused on non-AMD host (%1).")
                                .arg(QString::fromStdString(cpuVendor.empty() ? std::string("unknown") : cpuVendor));
        if (sbRmiReplyLabel_) sbRmiReplyLabel_->setText(msg);
        setStatus(msg, true);
        return amdRc;
    }
    int initRc = 0;
    core::IR84SbRmiTransport *sb = activeSbRmi(&initRc);
    if (!sb) {
        lastError_ = (initRc != 0) ? initRc : -ENODEV;
        setStatus(QStringLiteral("SB-RMI init failed (%1).").arg(lastError_), true);
        return lastError_;
    }
    core::R84SbRmiController ctrl(*sb, ctx_.transports.ec.get(), core::R84S02bMode::SafeHardwareWrite);
    const int rc = ctrl.initialize();
    lastError_ = rc;
    setStatus(rc == 0 ? QStringLiteral("SB-RMI initialized.") : QStringLiteral("SB-RMI init failed (%1).").arg(rc), rc != 0);
    return rc;
}

int R9D05BoardEngPanel::onSbRmiToggleTsi() {
    if (!sbRmiOverride_ && !ctx_.transports.lowLevel) { lastError_ = -ENODEV; return lastError_; }
    const std::uint8_t mask = static_cast<std::uint8_t>(sbRmiTsiMaskSpin_->value());
    if (!confirmWrite(QStringLiteral("Confirm SB-RMI Toggle TSI"),
                      QStringLiteral("Set SB-RMI TSI agent mask to %1?").arg(hexByteQ(mask)))) {
        return -ECANCELED;
    }
    std::string cpuVendor;
    const int amdRc = core::r9RequireAmdLiveHost(ctx_.transports, &cpuVendor);
    if (amdRc != 0) {
        lastError_ = amdRc;
        const QString msg = QStringLiteral("SB-RMI is AMD-only; refused on non-AMD host (%1).")
                                .arg(QString::fromStdString(cpuVendor.empty() ? std::string("unknown") : cpuVendor));
        if (sbRmiReplyLabel_) sbRmiReplyLabel_->setText(msg);
        setStatus(msg, true);
        return amdRc;
    }
    int initRc = 0;
    core::IR84SbRmiTransport *sb = activeSbRmi(&initRc);
    if (!sb) {
        lastError_ = (initRc != 0) ? initRc : -ENODEV;
        setStatus(QStringLiteral("SB-RMI init failed (%1).").arg(lastError_), true);
        return lastError_;
    }
    core::R84SbRmiController ctrl(*sb, ctx_.transports.ec.get(), core::R84S02bMode::SafeHardwareWrite);
    const int rc = ctrl.toggleTsiAgents(mask);
    lastError_ = rc;
    setStatus(rc == 0 ? QStringLiteral("SB-RMI TSI mask applied.") : QStringLiteral("Toggle TSI failed (%1).").arg(rc), rc != 0);
    return rc;
}

int R9D05BoardEngPanel::onSbRmiReadByte() {
    std::string cpuVendor;
    const int amdRc = core::r9RequireAmdLiveHost(ctx_.transports, &cpuVendor);
    if (amdRc != 0) {
        lastError_ = amdRc;
        const QString msg = QStringLiteral("SB-RMI is AMD-only; refused on non-AMD host (%1).")
                                .arg(QString::fromStdString(cpuVendor.empty() ? std::string("unknown") : cpuVendor));
        if (sbRmiReplyLabel_) sbRmiReplyLabel_->setText(msg);
        setStatus(msg, true);
        return amdRc;
    }
    int initRc = 0;
    core::IR84SbRmiTransport *sb = activeSbRmi(&initRc);
    if (!sb) {
        lastError_ = (initRc != 0) ? initRc : -ENODEV;
        setStatus(QStringLiteral("SB-RMI transport unavailable / init failed (%1).").arg(lastError_), true);
        return lastError_;
    }
    std::uint64_t addr = 0, reg = 0;
    if (!parseUIntToken(sbRmiAddrEdit_->text(), 0xFFu, addr, true) ||
        !parseUIntToken(sbRmiRegEdit_->text(), 0xFFu, reg, true)) {
        lastError_ = -EINVAL;
        return lastError_;
    }
    core::R84SbRmiController ctrl(*sb, ctx_.transports.ec.get(), core::R84S02bMode::SafeHardwareWrite);
    std::uint8_t out = 0u;
    const int rc = ctrl.readByte(static_cast<std::uint8_t>(addr), static_cast<std::uint8_t>(reg), out);
    lastError_ = rc;
    if (rc == 0) {
        sbRmiValEdit_->setText(hexByteQ(out));
        appendResultRow(QStringLiteral("sbrmi"), QStringLiteral("read_byte"), hexByteQ(out),
                        QStringLiteral("addr=%1 reg=%2").arg(hexByteQ(static_cast<std::uint8_t>(addr)),
                                                             hexByteQ(static_cast<std::uint8_t>(reg))));
    }
    setStatus(rc == 0 ? QStringLiteral("SB-RMI read: %1").arg(hexByteQ(out))
                      : QStringLiteral("SB-RMI read failed (%1).").arg(rc), rc != 0);
    return rc;
}

int R9D05BoardEngPanel::onSbRmiWriteByte() {
    if (!sbRmiOverride_ && !ctx_.transports.lowLevel) { lastError_ = -ENODEV; return lastError_; }
    std::uint64_t addr = 0, reg = 0, val = 0;
    if (!parseUIntToken(sbRmiAddrEdit_->text(), 0xFFu, addr, true) ||
        !parseUIntToken(sbRmiRegEdit_->text(), 0xFFu, reg, true) ||
        !parseUIntToken(sbRmiValEdit_->text(), 0xFFu, val, true)) {
        lastError_ = -EINVAL;
        return lastError_;
    }
    if (!confirmWrite(QStringLiteral("Confirm SB-RMI Byte Write"),
                      QStringLiteral("Write SB-RMI addr %1 reg %2 = %3?")
                          .arg(hexByteQ(static_cast<std::uint8_t>(addr)),
                               hexByteQ(static_cast<std::uint8_t>(reg)),
                               hexByteQ(static_cast<std::uint8_t>(val))))) {
        return -ECANCELED;
    }
    std::string cpuVendor;
    const int amdRc = core::r9RequireAmdLiveHost(ctx_.transports, &cpuVendor);
    if (amdRc != 0) {
        lastError_ = amdRc;
        const QString msg = QStringLiteral("SB-RMI is AMD-only; refused on non-AMD host (%1).")
                                .arg(QString::fromStdString(cpuVendor.empty() ? std::string("unknown") : cpuVendor));
        if (sbRmiReplyLabel_) sbRmiReplyLabel_->setText(msg);
        setStatus(msg, true);
        return amdRc;
    }
    int initRc = 0;
    core::IR84SbRmiTransport *sb = activeSbRmi(&initRc);
    if (!sb) {
        lastError_ = (initRc != 0) ? initRc : -ENODEV;
        setStatus(QStringLiteral("SB-RMI init failed (%1).").arg(lastError_), true);
        return lastError_;
    }
    core::R84SbRmiController ctrl(*sb, ctx_.transports.ec.get(), core::R84S02bMode::SafeHardwareWrite);
    const int rc = ctrl.writeByte(static_cast<std::uint8_t>(addr),
                                  static_cast<std::uint8_t>(reg),
                                  static_cast<std::uint8_t>(val));
    lastError_ = rc;
    setStatus(rc == 0 ? QStringLiteral("SB-RMI byte written.")
                      : QStringLiteral("SB-RMI byte write failed (%1).").arg(rc), rc != 0);
    return rc;
}

int R9D05BoardEngPanel::onSbRmiSendMailbox() {
    if (!sbRmiOverride_ && !ctx_.transports.lowLevel) { lastError_ = -ENODEV; return lastError_; }
    std::uint64_t addr = 0, cmd = 0;
    std::vector<std::uint8_t> bytes;
    if (!parseUIntToken(sbRmiAddrEdit_->text(), 0xFFu, addr, true) ||
        !parseUIntToken(sbRmiMbCmdEdit_->text(), 0xFFu, cmd, true) ||
        !parseHexByteList(sbRmiMbDataEdit_->text(), bytes) ||
        bytes.size() > 4u) {
        lastError_ = -EINVAL;
        setStatus(QStringLiteral("Invalid SB-RMI mailbox parameters (max 4 data bytes)."), true);
        return lastError_;
    }
    std::array<std::uint8_t, 4> dataIn = {{0u, 0u, 0u, 0u}};
    for (std::size_t i = 0; i < bytes.size(); ++i) dataIn[i] = bytes[i];
    if (!confirmWrite(QStringLiteral("Confirm SB-RMI Mailbox"),
                      QStringLiteral("Send SB-RMI mailbox cmd=%1 to addr=%2?")
                          .arg(hexByteQ(static_cast<std::uint8_t>(cmd)),
                               hexByteQ(static_cast<std::uint8_t>(addr))))) {
        return -ECANCELED;
    }
    std::string cpuVendor;
    const int amdRc = core::r9RequireAmdLiveHost(ctx_.transports, &cpuVendor);
    if (amdRc != 0) {
        lastError_ = amdRc;
        const QString msg = QStringLiteral("SB-RMI is AMD-only; refused on non-AMD host (%1).")
                                .arg(QString::fromStdString(cpuVendor.empty() ? std::string("unknown") : cpuVendor));
        if (sbRmiReplyLabel_) sbRmiReplyLabel_->setText(msg);
        setStatus(msg, true);
        return amdRc;
    }
    int initRc = 0;
    core::IR84SbRmiTransport *sb = activeSbRmi(&initRc);
    if (!sb) {
        lastError_ = (initRc != 0) ? initRc : -ENODEV;
        setStatus(QStringLiteral("SB-RMI init failed (%1).").arg(lastError_), true);
        return lastError_;
    }
    core::R84SbRmiController ctrl(*sb, ctx_.transports.ec.get(), core::R84S02bMode::SafeHardwareWrite);
    const core::R84SbRmiReply r = ctrl.sendMailbox(
        static_cast<std::uint8_t>(addr), static_cast<std::uint8_t>(cmd), dataIn);
    lastError_ = r.error;
    const QString txt = QStringLiteral("Mailbox status=%1 (%2) payload=[%3]")
                            .arg(hexByteQ(r.statusCode),
                                 QString::fromStdString(r.statusText),
                                 formatByteVectorHex(r.payload));
    sbRmiReplyLabel_->setText(txt);
    clearResults();
    appendResultRow(QStringLiteral("sbrmi"), QStringLiteral("mailbox"),
                    formatByteVectorHex(r.payload), txt);
    setStatus(r.error == 0 ? txt : QStringLiteral("SB-RMI mailbox failed (%1): %2").arg(r.error).arg(txt), r.error != 0);
    return r.error;
}

int R9D05BoardEngPanel::onSbRmiSendProcessCall() {
    if (!sbRmiOverride_ && !ctx_.transports.lowLevel) { lastError_ = -ENODEV; return lastError_; }
    std::uint64_t addr = 0, cmd = 0;
    std::vector<std::uint8_t> wrData;
    if (!parseUIntToken(sbRmiAddrEdit_->text(), 0xFFu, addr, true) ||
        !parseUIntToken(sbRmiPcCmdEdit_->text(), 0xFFu, cmd, true) ||
        !parseHexByteList(sbRmiPcDataEdit_->text(), wrData) ||
        wrData.empty()) {
        lastError_ = -EINVAL;
        setStatus(QStringLiteral("Invalid SB-RMI process call parameters."), true);
        return lastError_;
    }
    if (!confirmWrite(QStringLiteral("Confirm SB-RMI Process Call"),
                      QStringLiteral("Execute SB-RMI process call cmd=%1 on addr=%2 (%3 bytes)?")
                          .arg(hexByteQ(static_cast<std::uint8_t>(cmd)),
                               hexByteQ(static_cast<std::uint8_t>(addr)))
                          .arg(static_cast<int>(wrData.size())))) {
        return -ECANCELED;
    }
    std::string cpuVendor;
    const int amdRc = core::r9RequireAmdLiveHost(ctx_.transports, &cpuVendor);
    if (amdRc != 0) {
        lastError_ = amdRc;
        const QString msg = QStringLiteral("SB-RMI is AMD-only; refused on non-AMD host (%1).")
                                .arg(QString::fromStdString(cpuVendor.empty() ? std::string("unknown") : cpuVendor));
        if (sbRmiReplyLabel_) sbRmiReplyLabel_->setText(msg);
        setStatus(msg, true);
        return amdRc;
    }
    int initRc = 0;
    core::IR84SbRmiTransport *sb = activeSbRmi(&initRc);
    if (!sb) {
        lastError_ = (initRc != 0) ? initRc : -ENODEV;
        setStatus(QStringLiteral("SB-RMI init failed (%1).").arg(lastError_), true);
        return lastError_;
    }
    core::R84SbRmiController ctrl(*sb, ctx_.transports.ec.get(), core::R84S02bMode::SafeHardwareWrite);
    const core::R84SbRmiReply r = ctrl.sendProcessCall(
        static_cast<std::uint8_t>(addr), static_cast<std::uint8_t>(cmd), wrData);
    lastError_ = r.error;
    const QString txt = QStringLiteral("ProcessCall status=%1 (%2) attempts=%3 payload=[%4]")
                            .arg(hexByteQ(r.statusCode), QString::fromStdString(r.statusText))
                            .arg(r.attempts)
                            .arg(formatByteVectorHex(r.payload));
    sbRmiReplyLabel_->setText(txt);
    clearResults();
    appendResultRow(QStringLiteral("sbrmi"), QStringLiteral("process_call"),
                    formatByteVectorHex(r.payload), txt);
    setStatus(r.error == 0 ? txt : QStringLiteral("SB-RMI process call failed (%1).").arg(r.error), r.error != 0);
    return r.error;
}

int R9D05BoardEngPanel::onSbRmiScanAddrs() {
    std::string cpuVendor;
    const int amdRc = core::r9RequireAmdLiveHost(ctx_.transports, &cpuVendor);
    if (amdRc != 0) {
        lastError_ = amdRc;
        const QString msg = QStringLiteral("SB-RMI is AMD-only; refused on non-AMD host (%1).")
                                .arg(QString::fromStdString(cpuVendor.empty() ? std::string("unknown") : cpuVendor));
        if (sbRmiReplyLabel_) sbRmiReplyLabel_->setText(msg);
        setStatus(msg, true);
        return amdRc;
    }
    int initRc = 0;
    core::IR84SbRmiTransport *sb = activeSbRmi(&initRc);
    if (!sb) {
        lastError_ = (initRc != 0) ? initRc : -ENODEV;
        setStatus(QStringLiteral("SB-RMI transport unavailable / init failed (%1).").arg(lastError_), true);
        return lastError_;
    }
    core::R84SbRmiController ctrl(*sb, ctx_.transports.ec.get(), core::R84S02bMode::SafeHardwareWrite);
    std::vector<std::uint8_t> addrs;
    const int rc = ctrl.populateValidAddresses(addrs);
    lastError_ = rc;
    clearResults();
    appendResultRow(QStringLiteral("sbrmi"), QStringLiteral("valid_addresses"),
                    addrs.empty() ? QStringLiteral("(none)") : formatByteVectorHex(addrs),
                    QStringLiteral("rc=%1").arg(rc));
    setStatus(rc == 0 ? QStringLiteral("SB-RMI scan found %1 address(es).").arg(static_cast<int>(addrs.size()))
                      : QStringLiteral("SB-RMI scan failed (%1).").arg(rc), rc != 0);
    return rc;
}

// ---------------------------------------------------------------------------
// Tab 6: ClockGen (clkgen)
// ---------------------------------------------------------------------------

QWidget *R9D05BoardEngPanel::buildClkGenTab() {
    auto *w = new QWidget(this);
    w->setObjectName(QStringLiteral("r9D05TabClkGen"));
    auto *lay = new QVBoxLayout(w);

    auto *form = new QFormLayout();
    clkGenModeCombo_ = new QComboBox(w);
    clkGenModeCombo_->setObjectName(QStringLiteral("r9D05ClkGenModeCombo"));
    clkGenModeCombo_->addItem(QStringLiteral("Mode 0: EC Bank 2 (0xC3/0xC4)"), 0);
    clkGenModeCombo_->addItem(QStringLiteral("Mode 1: ADL+ EC-I2C 0xD2"), 1);

    clkGenNSpin_ = new QSpinBox(w);
    clkGenNSpin_->setObjectName(QStringLiteral("r9D05ClkGenNSpin"));
    clkGenNSpin_->setRange(0, 4095);
    clkGenNSpin_->setValue(1000);

    clkGenDivSpin_ = new QDoubleSpinBox(w);
    clkGenDivSpin_->setObjectName(QStringLiteral("r9D05ClkGenDivSpin"));
    clkGenDivSpin_->setDecimals(6);
    clkGenDivSpin_->setRange(0.001, 255.999);
    clkGenDivSpin_->setValue(10.0);

    clkGenImmediateCheck_ = new QCheckBox(QStringLiteral("Apply Immediately (EC[2,0xC0]=1 vs deferred=2)"), w);
    clkGenImmediateCheck_->setChecked(true);

    form->addRow(QStringLiteral("ClockGen Mode:"), clkGenModeCombo_);
    form->addRow(QStringLiteral("N Value (0..4095):"), clkGenNSpin_);
    form->addRow(QStringLiteral("Divider:"), clkGenDivSpin_);
    form->addRow(QString(), clkGenImmediateCheck_);
    lay->addLayout(form);

    auto *btnRow = new QHBoxLayout();
    auto *rdBtn = new QPushButton(QStringLiteral("Read ClockGen State"), w);
    rdBtn->setObjectName(QStringLiteral("r9D05ClkGenReadBtn"));
    connect(rdBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onClkGenRead);
    auto *apNBtn = new QPushButton(QStringLiteral("Apply N (Confirm)"), w);
    apNBtn->setObjectName(QStringLiteral("r9D05ClkGenApplyNBtn"));
    connect(apNBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onClkGenApplyN);
    auto *apDivBtn = new QPushButton(QStringLiteral("Apply Divider (Confirm)"), w);
    apDivBtn->setObjectName(QStringLiteral("r9D05ClkGenApplyDivBtn"));
    connect(apDivBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onClkGenApplyDiv);
    btnRow->addWidget(rdBtn);
    btnRow->addWidget(apNBtn);
    btnRow->addWidget(apDivBtn);
    btnRow->addStretch(1);
    lay->addLayout(btnRow);

    clkGenReadoutLabel_ = new QLabel(QStringLiteral("ClockGen: idle"), w);
    lay->addWidget(clkGenReadoutLabel_);
    lay->addStretch(1);
    return wrapInScrollArea(w, this);
}

int R9D05BoardEngPanel::onClkGenRead() {
    if (!ctx_.transports.ec) {
        lastError_ = -ENODEV;
        setStatus(QStringLiteral("EC transport unavailable for ClockGen."), true);
        return lastError_;
    }
    const bool isAdl = (clkGenModeCombo_->currentData().toInt() == 1);
    core::R84ClkGenController ctrl(*ctx_.transports.ec, isAdl);
    const core::R84ClkGenState st = ctrl.readState();
    lastError_ = st.error;
    clearResults();
    if (st.error == 0) {
        const QString summary = QStringLiteral("Mode=%1 N=%2 Div=%3 BCLK=%4 MHz")
                                    .arg(isAdl ? QStringLiteral("ADL") : QStringLiteral("EC-Bank2"))
                                    .arg(st.nValue, 0, 'f', 2)
                                    .arg(st.divValue, 0, 'f', 6)
                                    .arg(st.bclkMhz, 0, 'f', 3);
        clkGenReadoutLabel_->setText(summary);
        appendResultRow(QStringLiteral("clkgen"), QStringLiteral("n_value"), QString::number(st.nValue));
        appendResultRow(QStringLiteral("clkgen"), QStringLiteral("div_value"), QString::number(st.divValue, 'f', 6));
        appendResultRow(QStringLiteral("clkgen"), QStringLiteral("bclk_mhz"), QString::number(st.bclkMhz, 'f', 4));
        setStatus(summary, false);
    } else {
        setStatus(QStringLiteral("ClockGen read failed (%1): %2").arg(st.error).arg(QString::fromStdString(st.detail)), true);
    }
    return st.error;
}

int R9D05BoardEngPanel::onClkGenApplyN() {
    if (!ctx_.transports.ec) { lastError_ = -ENODEV; return lastError_; }
    const bool isAdl = (clkGenModeCombo_->currentData().toInt() == 1);
    const std::uint16_t nVal = static_cast<std::uint16_t>(clkGenNSpin_->value());
    if (!confirmWrite(QStringLiteral("Confirm ClockGen N Write"),
                      QStringLiteral("Apply ClockGen N=%1 (mode=%2, immediate=%3)?")
                          .arg(nVal)
                          .arg(isAdl ? QStringLiteral("ADL") : QStringLiteral("Bank2"))
                          .arg(clkGenImmediateCheck_->isChecked() ? QStringLiteral("yes") : QStringLiteral("no")))) {
        return -ECANCELED;
    }
    core::R84ClkGenController ctrl(*ctx_.transports.ec, isAdl);
    bool wasNoOp = false;
    const int rc = ctrl.applyN(nVal, clkGenImmediateCheck_->isChecked(), &wasNoOp);
    lastError_ = rc;
    setStatus(rc == 0 ? (wasNoOp ? QStringLiteral("ClockGen ADL mode: Write N is a no-op.")
                                 : QStringLiteral("ClockGen N=%1 applied.").arg(nVal))
                      : QStringLiteral("ClockGen applyN failed (%1).").arg(rc), rc != 0);
    return rc;
}

int R9D05BoardEngPanel::onClkGenApplyDiv() {
    if (!ctx_.transports.ec) { lastError_ = -ENODEV; return lastError_; }
    const bool isAdl = (clkGenModeCombo_->currentData().toInt() == 1);
    const double divVal = clkGenDivSpin_->value();
    if (!confirmWrite(QStringLiteral("Confirm ClockGen Divider Write"),
                      QStringLiteral("Apply ClockGen divider=%1 (mode=%2)?")
                          .arg(divVal, 0, 'f', 6)
                          .arg(isAdl ? QStringLiteral("ADL") : QStringLiteral("Bank2")))) {
        return -ECANCELED;
    }
    core::R84ClkGenController ctrl(*ctx_.transports.ec, isAdl);
    const int rc = ctrl.applyDiv(divVal, clkGenImmediateCheck_->isChecked());
    lastError_ = rc;
    setStatus(rc == 0 ? QStringLiteral("ClockGen divider=%1 applied.").arg(divVal, 0, 'f', 6)
                      : QStringLiteral("ClockGen applyDiv failed (%1).").arg(rc), rc != 0);
    return rc;
}

// ---------------------------------------------------------------------------
// Tab 7: FIVR Targets (fivr)
// ---------------------------------------------------------------------------

QWidget *R9D05BoardEngPanel::buildFivrTab() {
    auto *w = new QWidget(this);
    w->setObjectName(QStringLiteral("r9D05TabFivr"));
    auto *lay = new QVBoxLayout(w);

    auto *form = new QFormLayout();
    fivrDomainCombo_ = new QComboBox(w);
    fivrDomainCombo_->setObjectName(QStringLiteral("r9D05FivrDomainCombo"));
    const auto &names = core::R84FivrVTargetsController::domainNames();
    for (std::size_t i = 0; i < names.size(); ++i) {
        fivrDomainCombo_->addItem(QString::fromLatin1(names[i]), static_cast<int>(i));
    }

    fivrTargetMvSpin_ = new QDoubleSpinBox(w);
    fivrTargetMvSpin_->setObjectName(QStringLiteral("r9D05FivrTargetMvSpin"));
    fivrTargetMvSpin_->setDecimals(3);
    fivrTargetMvSpin_->setSingleStep(3.125);
    fivrTargetMvSpin_->setRange(0.0, 3196.875);
    fivrTargetMvSpin_->setValue(1000.0);

    fivrResetRegCheck_ = new QCheckBox(QStringLiteral("Target Reset Register (0x2C/2D instead of Normal 0x28/29)"), w);
    form->addRow(QStringLiteral("FIVR Domain:"), fivrDomainCombo_);
    form->addRow(QStringLiteral("Target Voltage (mV):"), fivrTargetMvSpin_);
    form->addRow(QString(), fivrResetRegCheck_);
    lay->addLayout(form);

    auto *btnRow = new QHBoxLayout();
    auto *refBtn = new QPushButton(QStringLiteral("Refresh 5 Domains + 13 ADCs"), w);
    refBtn->setObjectName(QStringLiteral("r9D05FivrRefreshBtn"));
    connect(refBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onFivrRefresh);
    auto *appBtn = new QPushButton(QStringLiteral("Apply Domain Target (Confirm)"), w);
    appBtn->setObjectName(QStringLiteral("r9D05FivrApplyBtn"));
    connect(appBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onFivrApplyTarget);
    btnRow->addWidget(refBtn);
    btnRow->addWidget(appBtn);
    btnRow->addStretch(1);
    lay->addLayout(btnRow);

    fivrSummaryLabel_ = new QLabel(QStringLiteral("FIVR: idle (3.125 mV/LSB, 10-bit << 6)"), w);
    lay->addWidget(fivrSummaryLabel_);
    lay->addStretch(1);
    return wrapInScrollArea(w, this);
}

int R9D05BoardEngPanel::onFivrRefresh() {
    if (!ctx_.transports.ec) { lastError_ = -ENODEV; setStatus(QStringLiteral("EC transport unavailable for FIVR."), true); return lastError_; }
    std::string cpuVendor;
    const int intelRc = core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor);
    if (intelRc != 0) {
        stopTelemetryPoll();
        lastError_ = intelRc;
        const QString msg = QStringLiteral("FIVR is Intel-only; refused on non-Intel host (%1).")
                                .arg(QString::fromStdString(cpuVendor.empty() ? std::string("unknown") : cpuVendor));
        if (fivrSummaryLabel_) fivrSummaryLabel_->setText(msg);
        setStatus(msg, true);
        return intelRc;
    }
    core::R84FivrVTargetsController ctrl(*ctx_.transports.ec);
    const core::R84FivrSnapshot snap = ctrl.refresh();
    lastError_ = snap.error;
    clearResults();
    if (snap.error == 0) {
        const auto &names = core::R84FivrVTargetsController::domainNames();
        for (std::size_t d = 0; d < 5u; ++d) {
            appendResultRow(QStringLiteral("fivr"), QString::fromLatin1(names[d]),
                            QStringLiteral("%1 mV").arg(snap.domainNormalMv[d], 0, 'f', 3),
                            QStringLiteral("reset=%1 mV").arg(snap.domainResetMv[d], 0, 'f', 3));
        }
        const auto &adcs = core::R84FivrVTargetsController::adcChannelSpecs();
        for (std::size_t i = 0; i < adcs.size(); ++i) {
            appendResultRow(QStringLiteral("fivr"), QStringLiteral("ADC_%1").arg(QString::fromLatin1(adcs[i].rail)),
                            QStringLiteral("%1 mV").arg(snap.adcMv[i], 0, 'f', 3),
                            QStringLiteral("EC[3,%1/%2]").arg(hexByteQ(adcs[i].hiReg), hexByteQ(adcs[i].loReg)));
        }
        fivrSummaryLabel_->setText(QStringLiteral("FIVR refreshed: 5 domains + 13 ADC channels."));
        setStatus(QStringLiteral("FIVR targets & ADCs refreshed."), false);
    } else {
        if (snap.error == -ENODEV) {
            stopTelemetryPoll();
        }
        const QString errMsg =
            (snap.error == -ENODEV)
                ? QStringLiteral("FIVR VTargets EC hardware not populated (all 13 Bank-3 ADC channels read 0xFFFF) (-ENODEV).")
                : QStringLiteral("FIVR refresh failed (%1).").arg(snap.error);
        if (fivrSummaryLabel_) fivrSummaryLabel_->setText(errMsg);
        setStatus(errMsg, true);
    }
    return snap.error;
}

int R9D05BoardEngPanel::onFivrApplyTarget() {
    if (!ctx_.transports.ec) { lastError_ = -ENODEV; return lastError_; }
    const auto dom = static_cast<core::R84FivrDomain>(fivrDomainCombo_->currentData().toInt());
    const double mv = fivrTargetMvSpin_->value();
    const bool isReset = fivrResetRegCheck_->isChecked();
    const std::uint16_t word = core::R84FivrVTargetsController::encodeVoltageWord(mv);
    if (!confirmWrite(QStringLiteral("Confirm FIVR Target Write"),
                      QStringLiteral("Write FIVR domain %1 (%2) = %3 mV (word %4)?")
                          .arg(fivrDomainCombo_->currentText(),
                               isReset ? QStringLiteral("Reset") : QStringLiteral("Normal"))
                          .arg(mv, 0, 'f', 3)
                          .arg(hexWordQ(word)))) {
        return -ECANCELED;
    }
    std::string cpuVendor;
    const int intelRc = core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor);
    if (intelRc != 0) {
        lastError_ = intelRc;
        const QString msg = QStringLiteral("FIVR is Intel-only; refused on non-Intel host (%1).")
                                .arg(QString::fromStdString(cpuVendor.empty() ? std::string("unknown") : cpuVendor));
        if (fivrSummaryLabel_) fivrSummaryLabel_->setText(msg);
        setStatus(msg, true);
        return intelRc;
    }
    core::R84FivrVTargetsController ctrl(*ctx_.transports.ec);
    const int rc = ctrl.applyDomainTarget(dom, mv, isReset);
    lastError_ = rc;
    if (rc == 0) {
        const QString msg = QStringLiteral("FIVR %1 target applied (%2 mV).").arg(fivrDomainCombo_->currentText()).arg(mv, 0, 'f', 3);
        if (fivrSummaryLabel_) fivrSummaryLabel_->setText(msg);
        setStatus(msg, false);
    } else {
        const QString errMsg =
            (rc == -ENODEV)
                ? QStringLiteral("FIVR VTargets EC hardware not populated (all 13 Bank-3 ADC channels read 0xFFFF) (-ENODEV).")
                : QStringLiteral("FIVR target write failed (%1).").arg(rc);
        if (fivrSummaryLabel_) fivrSummaryLabel_->setText(errMsg);
        setStatus(errMsg, true);
    }
    return rc;
}

// ---------------------------------------------------------------------------
// Tab 8: EZ Values (ezvalues -- pure bitfield tool, H11 UB-free)
// ---------------------------------------------------------------------------

QWidget *R9D05BoardEngPanel::buildEzValuesTab() {
    auto *w = new QWidget(this);
    w->setObjectName(QStringLiteral("r9D05TabEzValues"));
    auto *lay = new QVBoxLayout(w);

    auto *form = new QFormLayout();
    ezDwordEdit_ = new QLineEdit(QStringLiteral("0xA5A55A5A"), w);
    ezDwordEdit_->setObjectName(QStringLiteral("r9D05EzDwordEdit"));
    ezStartBitSpin_ = new QSpinBox(w);
    ezStartBitSpin_->setObjectName(QStringLiteral("r9D05EzStartBitSpin"));
    ezStartBitSpin_->setRange(0, 31);
    ezStartBitSpin_->setValue(8);
    ezEndOrWidthSpin_ = new QSpinBox(w);
    ezEndOrWidthSpin_->setObjectName(QStringLiteral("r9D05EzEndOrWidthSpin"));
    ezEndOrWidthSpin_->setRange(0, 32);
    ezEndOrWidthSpin_->setValue(15);
    ezUseWidthCheck_ = new QCheckBox(QStringLiteral("Interpret Second Field as Width (1..32) Instead of End Bit"), w);
    ezUseWidthCheck_->setObjectName(QStringLiteral("r9D05EzUseWidthCheck"));
    ezInsertValEdit_ = new QLineEdit(QStringLiteral("0xFF"), w);
    ezInsertValEdit_->setObjectName(QStringLiteral("r9D05EzInsertValEdit"));

    form->addRow(QStringLiteral("DWORD (hex):"), ezDwordEdit_);
    form->addRow(QStringLiteral("Start Bit (0..31):"), ezStartBitSpin_);
    form->addRow(QStringLiteral("End Bit / Width:"), ezEndOrWidthSpin_);
    form->addRow(QString(), ezUseWidthCheck_);
    form->addRow(QStringLiteral("Insert Value (hex):"), ezInsertValEdit_);
    lay->addLayout(form);

    auto *btnRow = new QHBoxLayout();
    auto *extBtn = new QPushButton(QStringLiteral("Extract Bitfield"), w);
    extBtn->setObjectName(QStringLiteral("r9D05EzExtractBtn"));
    connect(extBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onEzValuesExtract);
    auto *insBtn = new QPushButton(QStringLiteral("Insert Bitfield"), w);
    insBtn->setObjectName(QStringLiteral("r9D05EzInsertBtn"));
    connect(insBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onEzValuesInsert);
    btnRow->addWidget(extBtn);
    btnRow->addWidget(insBtn);
    btnRow->addStretch(1);
    lay->addLayout(btnRow);

    ezOutputLabel_ = new QLabel(QStringLiteral("EZ Values: ready"), w);
    ezOutputLabel_->setObjectName(QStringLiteral("r9D05EzOutputLabel"));
    lay->addWidget(ezOutputLabel_);
    lay->addStretch(1);
    return wrapInScrollArea(w, this);
}

int R9D05BoardEngPanel::onEzValuesExtract() {
    std::uint64_t dword = 0;
    if (!parseUIntToken(ezDwordEdit_->text(), 0xFFFFFFFFu, dword, true)) {
        lastError_ = -EINVAL;
        setStatus(QStringLiteral("Invalid 32-bit DWORD."), true);
        return lastError_;
    }
    std::uint32_t out = 0u;
    const int rc = core::R84EzValues::extractBitfield(
        static_cast<std::uint32_t>(dword),
        static_cast<unsigned>(ezStartBitSpin_->value()),
        static_cast<unsigned>(ezEndOrWidthSpin_->value()),
        ezUseWidthCheck_->isChecked(), out);
    lastError_ = rc;
    clearResults();
    if (rc == 0) {
        const QString msg = QStringLiteral("Extracted: %1 (dec %2)").arg(hexDwordQ(out)).arg(out);
        ezOutputLabel_->setText(msg);
        appendResultRow(QStringLiteral("ezvalues"), QStringLiteral("extract_hex"), hexDwordQ(out), QString::number(out));
        setStatus(msg, false);
    } else {
        ezOutputLabel_->setText(QStringLiteral("Invalid bit range (%1)").arg(rc));
        setStatus(QStringLiteral("EZ Values extract error (%1).").arg(rc), true);
    }
    return rc;
}

int R9D05BoardEngPanel::onEzValuesInsert() {
    std::uint64_t dword = 0, ins = 0;
    if (!parseUIntToken(ezDwordEdit_->text(), 0xFFFFFFFFu, dword, true) ||
        !parseUIntToken(ezInsertValEdit_->text(), 0xFFFFFFFFu, ins, true)) {
        lastError_ = -EINVAL;
        setStatus(QStringLiteral("Invalid DWORD or insert value."), true);
        return lastError_;
    }
    std::uint32_t out = 0u;
    const int rc = core::R84EzValues::insertBitfield(
        static_cast<std::uint32_t>(dword),
        static_cast<std::uint32_t>(ins),
        static_cast<unsigned>(ezStartBitSpin_->value()),
        static_cast<unsigned>(ezEndOrWidthSpin_->value()),
        ezUseWidthCheck_->isChecked(), out);
    lastError_ = rc;
    clearResults();
    if (rc == 0) {
        const QString msg = QStringLiteral("Inserted DWORD: %1 (dec %2)").arg(hexDwordQ(out)).arg(out);
        ezOutputLabel_->setText(msg);
        appendResultRow(QStringLiteral("ezvalues"), QStringLiteral("insert_hex"), hexDwordQ(out), QString::number(out));
        setStatus(msg, false);
    } else {
        setStatus(QStringLiteral("EZ Values insert error (%1).").arg(rc), true);
    }
    return rc;
}

// ---------------------------------------------------------------------------
// Tab 9: BIOS CAP (bios-cap -- H04 UAF-free offline file builder)
// ---------------------------------------------------------------------------

QWidget *R9D05BoardEngPanel::buildBiosCapTab() {
    auto *w = new QWidget(this);
    w->setObjectName(QStringLiteral("r9D05TabBiosCap"));
    auto *lay = new QVBoxLayout(w);

    auto *grid = new QGridLayout();
    biosHeaderPathEdit_ = new QLineEdit(w);
    biosHeaderPathEdit_->setObjectName(QStringLiteral("r9D05BiosHeaderPathEdit"));
    biosBinPathEdit_ = new QLineEdit(w);
    biosBinPathEdit_->setObjectName(QStringLiteral("r9D05BiosBinPathEdit"));
    biosOutPathEdit_ = new QLineEdit(w);
    biosOutPathEdit_->setObjectName(QStringLiteral("r9D05BiosOutPathEdit"));

    auto *bHdr = new QPushButton(QStringLiteral("Browse..."), w);
    connect(bHdr, &QPushButton::clicked, this, &R9D05BoardEngPanel::onBiosCapBrowseHeader);
    auto *bBin = new QPushButton(QStringLiteral("Browse..."), w);
    connect(bBin, &QPushButton::clicked, this, &R9D05BoardEngPanel::onBiosCapBrowseBios);
    auto *bOut = new QPushButton(QStringLiteral("Browse..."), w);
    connect(bOut, &QPushButton::clicked, this, &R9D05BoardEngPanel::onBiosCapBrowseOut);

    grid->addWidget(new QLabel(QStringLiteral("CAP Header File:"), w), 0, 0);
    grid->addWidget(biosHeaderPathEdit_, 0, 1);
    grid->addWidget(bHdr, 0, 2);
    grid->addWidget(new QLabel(QStringLiteral("BIOS Binary File:"), w), 1, 0);
    grid->addWidget(biosBinPathEdit_, 1, 1);
    grid->addWidget(bBin, 1, 2);
    grid->addWidget(new QLabel(QStringLiteral("Output BIOS.CAP:"), w), 2, 0);
    grid->addWidget(biosOutPathEdit_, 2, 1);
    grid->addWidget(bOut, 2, 2);
    lay->addLayout(grid);

    auto *buildBtn = new QPushButton(QStringLiteral("Build BIOS.CAP (Offline Copy)"), w);
    buildBtn->setObjectName(QStringLiteral("r9D05BiosCapBuildBtn"));
    connect(buildBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onBiosCapBuild);
    lay->addWidget(buildBtn);

    biosCapStatusLabel_ = new QLabel(QStringLiteral("BIOS CAP builder: ready (offline only, H04 UAF-free)."), w);
    lay->addWidget(biosCapStatusLabel_);
    lay->addStretch(1);
    return wrapInScrollArea(w, this);
}

void R9D05BoardEngPanel::onBiosCapBrowseHeader() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) return;
    const QString p = QFileDialog::getOpenFileName(this, QStringLiteral("Select CAP Header"));
    if (!p.isEmpty()) biosHeaderPathEdit_->setText(p);
}

void R9D05BoardEngPanel::onBiosCapBrowseBios() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) return;
    const QString p = QFileDialog::getOpenFileName(this, QStringLiteral("Select BIOS Binary"));
    if (!p.isEmpty()) biosBinPathEdit_->setText(p);
}

void R9D05BoardEngPanel::onBiosCapBrowseOut() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) return;
    const QString p = QFileDialog::getSaveFileName(this, QStringLiteral("Save BIOS.CAP"), QString(), QStringLiteral("CAP (*.CAP *.cap);;All (*)"));
    if (!p.isEmpty()) biosOutPathEdit_->setText(p);
}

int R9D05BoardEngPanel::runBiosCapBuild(const QString &headerPath,
                                        const QString &biosPath,
                                        const QString &outPath,
                                        std::size_t *writtenBytesOut) {
    if (writtenBytesOut) *writtenBytesOut = 0u;
    if (headerPath.isEmpty() || biosPath.isEmpty() || outPath.isEmpty() ||
        outPath == headerPath || outPath == biosPath) {
        lastError_ = -EINVAL;
        const QString msg = QStringLiteral("BIOS.CAP build requires distinct header, BIOS, and output paths (in-place overwrite forbidden).");
        if (biosCapStatusLabel_) biosCapStatusLabel_->setText(msg);
        setStatus(msg, true);
        return lastError_;
    }
    core::R84BiosCapBuilder builder;
    builder.selectFilePath(biosPath.toUtf8().toStdString());
    std::size_t written = 0u;
    const int rc = builder.convertFilesToCap(headerPath.toUtf8().toStdString(),
                                             outPath.toUtf8().toStdString(),
                                             &written);
    lastError_ = rc;
    clearResults();
    if (rc == 0) {
        if (writtenBytesOut) *writtenBytesOut = written;
        std::vector<std::uint8_t> outBytes;
        QString sha = QStringLiteral("(unavailable)");
        if (readBoundedBinaryFile(outPath, outBytes, kMaxRomFileBytes, nullptr)) {
            sha = QString::fromStdString(core::R84SlipstreamEcEngine::computeSha256Hex(outBytes.data(), outBytes.size()));
        }
        const QString msg = QStringLiteral("Built BIOS.CAP (%1 bytes) SHA256=%2")
                                .arg(static_cast<qulonglong>(written)).arg(sha);
        biosCapStatusLabel_->setText(msg);
        appendResultRow(QStringLiteral("bios-cap"), QStringLiteral("bytes_written"),
                        QString::number(static_cast<qulonglong>(written)), outPath);
        appendResultRow(QStringLiteral("bios-cap"), QStringLiteral("sha256"), sha);
        setStatus(msg, false);
    } else {
        biosCapStatusLabel_->setText(QStringLiteral("BIOS.CAP build failed (%1).").arg(rc));
        setStatus(QStringLiteral("BIOS.CAP build failed (%1).").arg(rc), true);
    }
    return rc;
}

int R9D05BoardEngPanel::onBiosCapBuild() {
    return runBiosCapBuild(biosHeaderPathEdit_->text(), biosBinPathEdit_->text(), biosOutPathEdit_->text());
}

// ---------------------------------------------------------------------------
// Tab 10: Legacy VRM (legacy-vrm: Raw SA, vrmread_sa, IR3520 RO, Zenith SOC)
// ---------------------------------------------------------------------------

QWidget *R9D05BoardEngPanel::buildLegacyVrmTab() {
    auto *w = new QWidget(this);
    w->setObjectName(QStringLiteral("r9D05TabLegacyVrm"));
    auto *lay = new QVBoxLayout(w);

    auto *form = new QFormLayout();
    legacyVrmModeCombo_ = new QComboBox(w);
    legacyVrmModeCombo_->setObjectName(QStringLiteral("r9D05LegacyVrmModeCombo"));
    legacyVrmModeCombo_->addItem(QStringLiteral("Raw SA VRM (rawvrm_window3, MAXIMUS XII)"), 0);
    legacyVrmModeCombo_->addItem(QStringLiteral("SA VRM Telemetry (vrmread_sa, Read-Only)"), 1);
    legacyVrmModeCombo_->addItem(QStringLiteral("IR3520 PCH 0x76 (rawvrm_window4, Read-Only)"), 2);
    legacyVrmModeCombo_->addItem(QStringLiteral("Zenith SOC VRM (zenithsoc @ 0x44)"), 3);
    connect(legacyVrmModeCombo_, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D05BoardEngPanel::onLegacyVrmModeChanged);

    legacyVrmBoardEdit_ = new QLineEdit(QStringLiteral("ROG MAXIMUS XII APEX"), w);
    legacyVrmBoardEdit_->setObjectName(QStringLiteral("r9D05LegacyVrmBoardEdit"));
    legacyVrmPageSpin_ = new QSpinBox(w);
    legacyVrmPageSpin_->setRange(0, 15);
    legacyVrmCodeSpin_ = new QSpinBox(w);
    legacyVrmCodeSpin_->setObjectName(QStringLiteral("r9D05LegacyVrmCodeSpin"));
    legacyVrmCodeSpin_->setRange(0, 16);
    legacyVrmCodeSpin_->setValue(1);
    legacyVrmEntryIdxSpin_ = new QSpinBox(w);
    legacyVrmEntryIdxSpin_->setObjectName(QStringLiteral("r9D05LegacyVrmEntryIdxSpin"));
    legacyVrmEntryIdxSpin_->setRange(0, 83);
    legacyVrmEntryValEdit_ = new QLineEdit(QStringLiteral("0x00"), w);
    legacyVrmEntryValEdit_->setObjectName(QStringLiteral("r9D05LegacyVrmEntryValEdit"));

    form->addRow(QStringLiteral("VRM Controller:"), legacyVrmModeCombo_);
    form->addRow(QStringLiteral("Motherboard Product:"), legacyVrmBoardEdit_);
    form->addRow(QStringLiteral("Page (0..15):"), legacyVrmPageSpin_);
    form->addRow(QStringLiteral("checkvrm Code:"), legacyVrmCodeSpin_);
    form->addRow(QStringLiteral("Write Entry Index (0..83):"), legacyVrmEntryIdxSpin_);
    form->addRow(QStringLiteral("Write Value (hex):"), legacyVrmEntryValEdit_);
    lay->addLayout(form);

    auto *btnRow = new QHBoxLayout();
    auto *refBtn = new QPushButton(QStringLiteral("Refresh / Poll Telemetry"), w);
    refBtn->setObjectName(QStringLiteral("r9D05LegacyVrmRefreshBtn"));
    connect(refBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onLegacyVrmRefresh);
    legacyVrmWriteBtn_ = new QPushButton(QStringLiteral("Write Entry (Confirm)"), w);
    legacyVrmWriteBtn_->setObjectName(QStringLiteral("r9D05LegacyVrmWriteBtn"));
    connect(legacyVrmWriteBtn_, &QPushButton::clicked, this, &R9D05BoardEngPanel::onLegacyVrmWriteEntry);
    btnRow->addWidget(refBtn);
    btnRow->addWidget(legacyVrmWriteBtn_);
    btnRow->addStretch(1);
    lay->addLayout(btnRow);

    legacyVrmReadoutLabel_ = new QLabel(QStringLiteral("Legacy VRM: ready"), w);
    lay->addWidget(legacyVrmReadoutLabel_);
    lay->addStretch(1);
    return wrapInScrollArea(w, this);
}

void R9D05BoardEngPanel::onLegacyVrmModeChanged() {
    const int mode = legacyVrmModeCombo_->currentData().toInt();
    const bool readOnly = (mode == 1 || mode == 2);
    legacyVrmWriteBtn_->setEnabled(!readOnly);
    if (mode == 2) {
        legacyVrmWriteBtn_->setText(QStringLiteral("Write Blocked (IR3520 Read-Only -EPERM)"));
    } else if (mode == 1) {
        legacyVrmWriteBtn_->setText(QStringLiteral("Telemetry Read-Only"));
    } else {
        legacyVrmWriteBtn_->setText(QStringLiteral("Write Entry (Confirm)"));
    }
}

int R9D05BoardEngPanel::onLegacyVrmRefresh() {
    const int mode = legacyVrmModeCombo_->currentData().toInt();
    clearResults();

    if (mode == 2) {
        core::IR84PchSmbusTransport *pch = activePchSmbus();
        if (!pch) { lastError_ = -ENODEV; setStatus(QStringLiteral("PCH SMBus unavailable for IR3520."), true); return lastError_; }
        core::R84Ir3520PchController ctrl(*pch, activeClock(), legacyVrmOverride_);
        const core::R84LegacyVrmStatusSnapshot snap = ctrl.refresh();
        lastError_ = snap.error;
        for (std::size_t i = 0; i < snap.entries.size(); ++i) {
            appendResultRow(QStringLiteral("legacy-vrm"),
                            QString::fromStdString(snap.entries[i].first),
                            hexDwordQ(snap.entries[i].second),
                            QStringLiteral("IR3520 PCH 0x76 (RO)"));
        }
        legacyVrmReadoutLabel_->setText(QString::fromStdString(snap.detail));
        setStatus(snap.error == 0 ? QStringLiteral("IR3520 PCH 0x76 refreshed (%1 entries, RO).").arg(static_cast<int>(snap.entries.size()))
                                  : QStringLiteral("IR3520 PCH error (%1): %2").arg(snap.error).arg(QString::fromStdString(snap.detail)),
                  snap.error != 0);
        return snap.error;
    }

    core::IR84LegacyVrmBackend *vrm = activeLegacyVrm();
    if (!vrm) { lastError_ = -ENODEV; setStatus(QStringLiteral("Legacy VRM backend unavailable."), true); return lastError_; }

    if (mode == 1) {
        core::R84VrmReadSaController ctrl(*vrm);
        core::R84VrmTelemetry t;
        const int rc = ctrl.pollTelemetry(t);
        lastError_ = rc;
        if (rc == 0) {
            appendResultRow(QStringLiteral("legacy-vrm"), QStringLiteral("vout_mv"), QString::number(t.voutMv, 'f', 2));
            appendResultRow(QStringLiteral("legacy-vrm"), QStringLiteral("iout_a"), QString::number(t.ioutA, 'f', 2));
            appendResultRow(QStringLiteral("legacy-vrm"), QStringLiteral("pout_w"), QString::number(t.poutW, 'f', 2));
            appendResultRow(QStringLiteral("legacy-vrm"), QStringLiteral("temp_c"), QString::number(t.tempC, 'f', 1));
            appendResultRow(QStringLiteral("legacy-vrm"), QStringLiteral("vin_mv"), QString::number(t.vinMv, 'f', 2));
            appendResultRow(QStringLiteral("legacy-vrm"), QStringLiteral("iin_a"), QString::number(t.iinA, 'f', 3));
            appendResultRow(QStringLiteral("legacy-vrm"), QStringLiteral("pin_w"), QString::number(t.pinW, 'f', 2));
            const QString msg = QStringLiteral("Vout=%1 mV, Iout=%2 A, Pout=%3 W, Temp=%4 C")
                                    .arg(t.voutMv, 0, 'f', 2).arg(t.ioutA, 0, 'f', 2)
                                    .arg(t.poutW, 0, 'f', 2).arg(t.tempC, 0, 'f', 1);
            legacyVrmReadoutLabel_->setText(msg);
            setStatus(msg, false);
        } else {
            setStatus(QStringLiteral("SA VRM telemetry poll failed (%1).").arg(rc), true);
        }
        return rc;
    }

    if (mode == 3) {
        core::R84ZenithSocVrmController ctrl(*vrm);
        const core::R84LegacyVrmStatusSnapshot snap = ctrl.refresh();
        lastError_ = snap.error;
        for (std::size_t i = 0; i < snap.entries.size(); ++i) {
            appendResultRow(QStringLiteral("legacy-vrm"),
                            QString::fromStdString(snap.entries[i].first),
                            hexDwordQ(snap.entries[i].second),
                            QStringLiteral("Zenith SOC 0x44"));
        }
        legacyVrmReadoutLabel_->setText(QString::fromStdString(snap.detail));
        setStatus(snap.error == 0 ? QStringLiteral("Zenith SOC VRM refreshed (%1 entries).").arg(static_cast<int>(snap.entries.size()))
                                  : QStringLiteral("Zenith SOC VRM failed (%1).").arg(snap.error),
                  snap.error != 0);
        return snap.error;
    }

    core::R84RawVrmSaController ctrl(*vrm);
    const core::R84LegacyVrmStatusSnapshot snap = ctrl.refresh(
        legacyVrmBoardEdit_->text().toUtf8().toStdString(),
        static_cast<std::uint8_t>(legacyVrmPageSpin_->value()));
    lastError_ = snap.error;
    for (std::size_t i = 0; i < snap.entries.size(); ++i) {
        appendResultRow(QStringLiteral("legacy-vrm"),
                        QString::fromStdString(snap.entries[i].first),
                        hexDwordQ(snap.entries[i].second),
                        QStringLiteral("Raw SA VRM"));
    }
    legacyVrmReadoutLabel_->setText(QString::fromStdString(snap.detail));
    setStatus(snap.error == 0 ? QStringLiteral("Raw SA VRM refreshed (%1 entries).").arg(static_cast<int>(snap.entries.size()))
                              : QStringLiteral("Raw SA VRM failed (%1): %2").arg(snap.error).arg(QString::fromStdString(snap.detail)),
              snap.error != 0);
    return snap.error;
}

int R9D05BoardEngPanel::onLegacyVrmWriteEntry() {
    const int mode = legacyVrmModeCombo_->currentData().toInt();
    if (mode == 2) {
        core::IR84PchSmbusTransport *pch = activePchSmbus();
        if (pch) {
            core::R84Ir3520PchController ctrl(*pch, activeClock(), legacyVrmOverride_);
            lastError_ = ctrl.attemptWrite(static_cast<std::size_t>(legacyVrmEntryIdxSpin_->value()), 0u);
        } else {
            lastError_ = -EPERM;
        }
        setStatus(QStringLiteral("IR3520 PCH 0x76 is strictly read-only (-EPERM)."), true);
        return lastError_;
    }
    if (mode == 1) {
        lastError_ = -EPERM;
        setStatus(QStringLiteral("SA VRM telemetry monitor is read-only (-EPERM)."), true);
        return lastError_;
    }

    core::IR84LegacyVrmBackend *vrm = activeLegacyVrm();
    if (!vrm) { lastError_ = -ENODEV; return lastError_; }
    std::uint64_t val = 0;
    if (!parseUIntToken(legacyVrmEntryValEdit_->text(), 0xFFFFFFFFu, val, true)) {
        lastError_ = -EINVAL;
        return lastError_;
    }
    const std::size_t idx = static_cast<std::size_t>(legacyVrmEntryIdxSpin_->value());
    if (!confirmWrite(QStringLiteral("Confirm Legacy VRM Write"),
                      QStringLiteral("Write %1 entry[%2] = %3?")
                          .arg(legacyVrmModeCombo_->currentText())
                          .arg(static_cast<unsigned>(idx))
                          .arg(hexDwordQ(static_cast<std::uint32_t>(val))))) {
        return -ECANCELED;
    }

    int rc = 0;
    if (mode == 3) {
        core::R84ZenithSocVrmController ctrl(*vrm);
        rc = ctrl.writeEntry(idx, static_cast<std::uint32_t>(val));
    } else {
        core::R84RawVrmSaController ctrl(*vrm);
        rc = ctrl.writeEntry(legacyVrmBoardEdit_->text().toUtf8().toStdString(),
                             idx, static_cast<std::uint32_t>(val));
    }
    lastError_ = rc;
    setStatus(rc == 0 ? QStringLiteral("Legacy VRM entry written.")
                      : QStringLiteral("Legacy VRM write failed (%1).").arg(rc), rc != 0);
    return rc;
}

// ---------------------------------------------------------------------------
// Tab 11: MPS2971 (mps2971 @ EC-SMBus 0x40, checkvrm == 4)
// ---------------------------------------------------------------------------

QWidget *R9D05BoardEngPanel::buildMps2971Tab() {
    auto *w = new QWidget(this);
    w->setObjectName(QStringLiteral("r9D05TabMps2971"));
    auto *lay = new QVBoxLayout(w);

    auto *form = new QFormLayout();
    mpsCheckVrmSpin_ = new QSpinBox(w);
    mpsCheckVrmSpin_->setObjectName(QStringLiteral("r9D05MpsCheckVrmSpin"));
    mpsCheckVrmSpin_->setRange(0, 16);
    mpsCheckVrmSpin_->setValue(4);

    mpsAddrEdit_ = new QLineEdit(QStringLiteral("0x40"), w);
    mpsLoadlineSpin_ = new QSpinBox(w);
    mpsLoadlineSpin_->setObjectName(QStringLiteral("r9D05MpsLoadlineSpin"));
    mpsLoadlineSpin_->setRange(1, 8);
    mpsLoadlineSpin_->setValue(4);
    mpsLutLabel_ = new QLabel(w);
    connect(mpsLoadlineSpin_, static_cast<void (QSpinBox::*)(int)>(&QSpinBox::valueChanged),
            this, &R9D05BoardEngPanel::onMps2971LoadlineSpinChanged);
    onMps2971LoadlineSpinChanged(4);

    mpsVcoreMvSpin_ = new QSpinBox(w);
    mpsVcoreMvSpin_->setObjectName(QStringLiteral("r9D05MpsVcoreMvSpin"));
    mpsVcoreMvSpin_->setRange(1, 2000);
    mpsVcoreMvSpin_->setValue(1250);

    form->addRow(QStringLiteral("checkvrm() Code (req=4):"), mpsCheckVrmSpin_);
    form->addRow(QStringLiteral("EC-SMBus Address:"), mpsAddrEdit_);
    form->addRow(QStringLiteral("Loadline Level (1..8):"), mpsLoadlineSpin_);
    form->addRow(QStringLiteral("Verified Page2 Reg 0x06 LUT:"), mpsLutLabel_);
    form->addRow(QStringLiteral("VCore Target (1..2000 mV):"), mpsVcoreMvSpin_);
    lay->addLayout(form);

    auto *btnRow = new QHBoxLayout();
    auto *gateBtn = new QPushButton(QStringLiteral("Check Gate"), w);
    connect(gateBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onMps2971CheckGate);
    auto *llBtn = new QPushButton(QStringLiteral("Set Loadline (Confirm)"), w);
    llBtn->setObjectName(QStringLiteral("r9D05MpsSetLlBtn"));
    connect(llBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onMps2971SetLoadline);
    auto *vcBtn = new QPushButton(QStringLiteral("Set VCore (Confirm)"), w);
    vcBtn->setObjectName(QStringLiteral("r9D05MpsSetVcoreBtn"));
    connect(vcBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onMps2971SetVcore);
    auto *ocpBtn = new QPushButton(QStringLiteral("Disable OCP (Confirm)"), w);
    ocpBtn->setObjectName(QStringLiteral("r9D05MpsDisableOcpBtn"));
    connect(ocpBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onMps2971DisableOcp);
    auto *otpBtn = new QPushButton(QStringLiteral("Disable OTP (Confirm)"), w);
    otpBtn->setObjectName(QStringLiteral("r9D05MpsDisableOtpBtn"));
    connect(otpBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onMps2971DisableOtp);
    btnRow->addWidget(gateBtn);
    btnRow->addWidget(llBtn);
    btnRow->addWidget(vcBtn);
    btnRow->addWidget(ocpBtn);
    btnRow->addWidget(otpBtn);
    lay->addLayout(btnRow);
    lay->addStretch(1);
    return wrapInScrollArea(w, this);
}

void R9D05BoardEngPanel::onMps2971LoadlineSpinChanged(int level) {
    const int clamped = std::max(1, std::min(8, level));
    const std::uint8_t lutVal = core::R84Mps2971Controller::loadlineLut()[static_cast<std::size_t>(clamped - 1)];
    if (mpsLutLabel_) {
        mpsLutLabel_->setText(QStringLiteral("Level %1 -> %2").arg(clamped).arg(hexByteQ(lutVal)));
    }
}

int R9D05BoardEngPanel::onMps2971CheckGate() {
    core::IR84EcSmbusTransport *smb = activeEcSmbus();
    if (!ctx_.transports.ec || !smb) { lastError_ = -ENODEV; return lastError_; }
    std::uint64_t addr = 0;
    if (!parseUIntToken(mpsAddrEdit_->text(), 0xFFu, addr, true)) { lastError_ = -EINVAL; return lastError_; }
    core::R84Mps2971Controller ctrl(*ctx_.transports.ec, *smb, mpsCheckVrmSpin_->value(), static_cast<std::uint8_t>(addr));
    std::string msg;
    const int rc = ctrl.checkEntryGate(&msg);
    lastError_ = rc;
    setStatus(rc == 0 ? QStringLiteral("MPS2971 gate passed (checkvrm==4).")
                      : QStringLiteral("MPS2971 gate failed (%1): %2").arg(rc).arg(QString::fromStdString(msg)), rc != 0);
    return rc;
}

int R9D05BoardEngPanel::onMps2971SetLoadline() {
    core::IR84EcSmbusTransport *smb = activeEcSmbus();
    if (!ctx_.transports.ec || !smb) { lastError_ = -ENODEV; return lastError_; }
    std::uint64_t addr = 0;
    if (!parseUIntToken(mpsAddrEdit_->text(), 0xFFu, addr, true)) { lastError_ = -EINVAL; return lastError_; }
    const int lvl = mpsLoadlineSpin_->value();
    if (!confirmWrite(QStringLiteral("Confirm MPS2971 Loadline"),
                      QStringLiteral("Set MPS2971 loadline level %1 on addr %2?")
                          .arg(lvl).arg(hexByteQ(static_cast<std::uint8_t>(addr))))) {
        return -ECANCELED;
    }
    core::R84Mps2971Controller ctrl(*ctx_.transports.ec, *smb, mpsCheckVrmSpin_->value(), static_cast<std::uint8_t>(addr));
    const int rc = ctrl.setLoadline(lvl, true);
    lastError_ = rc;
    setStatus(rc == 0 ? QStringLiteral("MPS2971 loadline level %1 applied.").arg(lvl)
                      : QStringLiteral("MPS2971 setLoadline failed (%1).").arg(rc), rc != 0);
    return rc;
}

int R9D05BoardEngPanel::onMps2971SetVcore() {
    core::IR84EcSmbusTransport *smb = activeEcSmbus();
    if (!ctx_.transports.ec || !smb) { lastError_ = -ENODEV; return lastError_; }
    std::uint64_t addr = 0;
    if (!parseUIntToken(mpsAddrEdit_->text(), 0xFFu, addr, true)) { lastError_ = -EINVAL; return lastError_; }
    const int mv = mpsVcoreMvSpin_->value();
    if (!confirmWrite(QStringLiteral("Confirm MPS2971 VCore"),
                      QStringLiteral("Set MPS2971 VCore = %1 mV on addr %2?")
                          .arg(mv).arg(hexByteQ(static_cast<std::uint8_t>(addr))))) {
        return -ECANCELED;
    }
    core::R84Mps2971Controller ctrl(*ctx_.transports.ec, *smb, mpsCheckVrmSpin_->value(), static_cast<std::uint8_t>(addr));
    const int rc = ctrl.setVcoreMv(mv, true);
    lastError_ = rc;
    setStatus(rc == 0 ? QStringLiteral("MPS2971 VCore=%1 mV applied.").arg(mv)
                      : QStringLiteral("MPS2971 setVcoreMv failed (%1).").arg(rc), rc != 0);
    return rc;
}

int R9D05BoardEngPanel::onMps2971DisableOcp() {
    core::IR84EcSmbusTransport *smb = activeEcSmbus();
    if (!ctx_.transports.ec || !smb) { lastError_ = -ENODEV; return lastError_; }
    std::uint64_t addr = 0;
    if (!parseUIntToken(mpsAddrEdit_->text(), 0xFFu, addr, true)) { lastError_ = -EINVAL; return lastError_; }
    if (!confirmWrite(QStringLiteral("Confirm MPS2971 Disable OCP"),
                      QStringLiteral("Disable Over-Current Protection (OCP) on MPS2971 addr %1?")
                          .arg(hexByteQ(static_cast<std::uint8_t>(addr))))) {
        return -ECANCELED;
    }
    core::R84Mps2971Controller ctrl(*ctx_.transports.ec, *smb, mpsCheckVrmSpin_->value(), static_cast<std::uint8_t>(addr));
    const int rc = ctrl.disableOcp();
    lastError_ = rc;
    setStatus(rc == 0 ? QStringLiteral("MPS2971 OCP disabled.")
                      : QStringLiteral("MPS2971 disableOcp failed (%1).").arg(rc), rc != 0);
    return rc;
}

int R9D05BoardEngPanel::onMps2971DisableOtp() {
    core::IR84EcSmbusTransport *smb = activeEcSmbus();
    if (!ctx_.transports.ec || !smb) { lastError_ = -ENODEV; return lastError_; }
    std::uint64_t addr = 0;
    if (!parseUIntToken(mpsAddrEdit_->text(), 0xFFu, addr, true)) { lastError_ = -EINVAL; return lastError_; }
    if (!confirmWrite(QStringLiteral("Confirm MPS2971 Disable OTP"),
                      QStringLiteral("Disable Over-Temperature Protection (OTP) on MPS2971 addr %1?")
                          .arg(hexByteQ(static_cast<std::uint8_t>(addr))))) {
        return -ECANCELED;
    }
    core::R84Mps2971Controller ctrl(*ctx_.transports.ec, *smb, mpsCheckVrmSpin_->value(), static_cast<std::uint8_t>(addr));
    const int rc = ctrl.disableOtp();
    lastError_ = rc;
    setStatus(rc == 0 ? QStringLiteral("MPS2971 OTP disabled.")
                      : QStringLiteral("MPS2971 disableOtp failed (%1).").arg(rc), rc != 0);
    return rc;
}

// ---------------------------------------------------------------------------
// Tab 12: USB OSC (usb-osc -- H03 exit(0) fixed, pure QPainter curve)
// ---------------------------------------------------------------------------

QWidget *R9D05BoardEngPanel::buildUsbOscTab() {
    auto *w = new QWidget(this);
    w->setObjectName(QStringLiteral("r9D05TabUsbOsc"));
    auto *lay = new QVBoxLayout(w);

    auto *grid = new QGridLayout();
    usbOscRateSpin_ = new QDoubleSpinBox(w);
    usbOscRateSpin_->setObjectName(QStringLiteral("r9D05UsbOscRateSpin"));
    usbOscRateSpin_->setDecimals(3);
    usbOscRateSpin_->setRange(0.1, 5000.0);
    usbOscRateSpin_->setValue(1000.0);
    usbOscPrescalerLabel_ = new QLabel(w);
    connect(usbOscRateSpin_, static_cast<void (QDoubleSpinBox::*)(double)>(&QDoubleSpinBox::valueChanged),
            this, &R9D05BoardEngPanel::onUsbOscSampleRateChanged);
    onUsbOscSampleRateChanged(1000.0);

    usbOscSamplesSpin_ = new QSpinBox(w);
    usbOscSamplesSpin_->setRange(1, 4096);
    usbOscSamplesSpin_->setValue(64);
    usbOscMinThreshSpin_ = new QDoubleSpinBox(w);
    usbOscMinThreshSpin_->setRange(0.0, 5000.0);
    usbOscMinThreshSpin_->setValue(900.0);
    usbOscMaxThreshSpin_ = new QDoubleSpinBox(w);
    usbOscMaxThreshSpin_->setRange(0.0, 5000.0);
    usbOscMaxThreshSpin_->setValue(1500.0);

    grid->addWidget(new QLabel(QStringLiteral("Sample Rate (kS/s):"), w), 0, 0);
    grid->addWidget(usbOscRateSpin_, 0, 1);
    grid->addWidget(usbOscPrescalerLabel_, 0, 2, 1, 2);
    grid->addWidget(new QLabel(QStringLiteral("Sample Count:"), w), 1, 0);
    grid->addWidget(usbOscSamplesSpin_, 1, 1);
    grid->addWidget(new QLabel(QStringLiteral("Min/Max Thresh (mV):"), w), 1, 2);
    auto *thRow = new QHBoxLayout();
    thRow->addWidget(usbOscMinThreshSpin_);
    thRow->addWidget(usbOscMaxThreshSpin_);
    grid->addLayout(thRow, 1, 3);
    lay->addLayout(grid);

    auto *btnRow = new QHBoxLayout();
    auto *probeBtn = new QPushButton(QStringLiteral("Probe & Open (2E3C:5740)"), w);
    probeBtn->setObjectName(QStringLiteral("r9D05UsbOscProbeBtn"));
    connect(probeBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onUsbOscProbeOpen);
    auto *rateBtn = new QPushButton(QStringLiteral("Set Sample Rate (Confirm)"), w);
    connect(rateBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onUsbOscSetSampleRate);
    auto *acqBtn = new QPushButton(QStringLiteral("Acquire CH1"), w);
    acqBtn->setObjectName(QStringLiteral("r9D05UsbOscAcquireBtn"));
    connect(acqBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onUsbOscAcquire);
    auto *closeBtn = new QPushButton(QStringLiteral("Close"), w);
    connect(closeBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onUsbOscClose);
    auto *clrBtn = new QPushButton(QStringLiteral("Clear Stats"), w);
    connect(clrBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onUsbOscClearStats);
    auto *csvBtn = new QPushButton(QStringLiteral("Load Playback CSV..."), w);
    connect(csvBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onUsbOscLoadPlaybackCsv);
    auto *fltBtn = new QPushButton(QStringLiteral("Filter Stub"), w);
    connect(fltBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onUsbOscFilterNotice);
    btnRow->addWidget(probeBtn);
    btnRow->addWidget(rateBtn);
    btnRow->addWidget(acqBtn);
    btnRow->addWidget(closeBtn);
    btnRow->addWidget(clrBtn);
    btnRow->addWidget(csvBtn);
    btnRow->addWidget(fltBtn);
    lay->addLayout(btnRow);

    usbOscStatsLabel_ = new QLabel(QStringLiteral("USB OSC stats: idle"), w);
    lay->addWidget(usbOscStatsLabel_);

    usbOscCurve_ = new R9SimpleCurveWidget(w);
    usbOscCurve_->setObjectName(QStringLiteral("r9D05UsbOscCurve"));
    usbOscCurve_->setTitle(QStringLiteral("USB Oscilloscope CH1 (mV)"));
    usbOscCurve_->setAxisLabels(QStringLiteral("Sample"), QStringLiteral("mV"));
    lay->addWidget(usbOscCurve_);
    return wrapInScrollArea(w, this);
}

void R9D05BoardEngPanel::onUsbOscSampleRateChanged(double rate) {
    const std::uint32_t presc = core::R84UsbOscController::prescalerForSampleRate(rate);
    const std::array<std::uint8_t, 7> pkt = core::R84UsbOscController::buildPrescalerPacket(rate);
    if (usbOscPrescalerLabel_) {
        std::vector<std::uint8_t> v(pkt.begin(), pkt.end());
        usbOscPrescalerLabel_->setText(
            QStringLiteral("Prescaler=%1 pkt=[%2]").arg(presc).arg(formatByteVectorHex(v)));
    }
}

void R9D05BoardEngPanel::updateUsbOscStatsUi() {
    if (!usbOscController_ || !usbOscStatsLabel_) return;
    const core::R84UsbOscStats &s = usbOscController_->stats();
    usbOscStatsLabel_->setText(
        QStringLiteral("Min=%1 mV Max=%2 mV BelowHits=%3 AboveHits=%4 Rate=%5")
            .arg(s.absLowestMv, 0, 'f', 1)
            .arg(s.absHighestMv, 0, 'f', 1)
            .arg(static_cast<qulonglong>(s.belowHitCount))
            .arg(static_cast<qulonglong>(s.aboveHitCount))
            .arg(s.mcuSampleRate, 0, 'f', 1));
}

int R9D05BoardEngPanel::onUsbOscProbeOpen() {
    usbOscController_.reset(new core::R84UsbOscController(*activeUsbOsc()));
    int port = 0xFF;
    std::string err;
    const int rc = usbOscController_->probeAndOpen(&port, &err);
    lastError_ = rc;
    clearResults();
    appendResultRow(QStringLiteral("usb-osc"), QStringLiteral("probe_open"),
                    rc == 0 ? QStringLiteral("COM%1").arg(port) : QString::fromStdString(err),
                    QStringLiteral("rc=%1").arg(rc));
    setStatus(rc == 0 ? QStringLiteral("USB OSC opened on port %1.").arg(port)
                      : QStringLiteral("USB OSC probe failed (%1): %2").arg(rc).arg(QString::fromStdString(err)),
              rc != 0);
    return rc;
}

int R9D05BoardEngPanel::onUsbOscSetSampleRate() {
    if (!usbOscController_) {
        usbOscController_.reset(new core::R84UsbOscController(*activeUsbOsc()));
    }
    const double rate = usbOscRateSpin_->value();
    if (!confirmWrite(QStringLiteral("Confirm USB OSC Sample Rate"),
                      QStringLiteral("Send prescaler packet for sample rate %1 to USB OSC MCU?").arg(rate))) {
        return -ECANCELED;
    }
    std::uint32_t presc = 0u;
    const int rc = usbOscController_->setSampleRate(rate, &presc);
    lastError_ = rc;
    updateUsbOscStatsUi();
    setStatus(rc == 0 ? QStringLiteral("USB OSC sample rate set (prescaler=%1).").arg(presc)
                      : QStringLiteral("USB OSC setSampleRate failed (%1).").arg(rc), rc != 0);
    return rc;
}

int R9D05BoardEngPanel::onUsbOscAcquire() {
    if (!usbOscController_) {
        lastError_ = -ENODEV;
        setStatus(QStringLiteral("USB OSC not opened. Click Probe & Open first."), true);
        return lastError_;
    }
    usbOscController_->setThresholds(usbOscMinThreshSpin_->value(), usbOscMaxThreshSpin_->value());
    std::vector<int> samples;
    const int rc = usbOscController_->acquireChannel1(
        static_cast<std::size_t>(usbOscSamplesSpin_->value()), samples);
    lastError_ = rc;
    updateUsbOscStatsUi();
    if (rc == 0) {
        QVector<QPointF> pts;
        pts.reserve(static_cast<int>(samples.size()));
        for (std::size_t i = 0; i < samples.size(); ++i) {
            pts.push_back(QPointF(static_cast<double>(i), static_cast<double>(samples[i])));
        }
        usbOscCurve_->clearSeries();
        usbOscCurve_->addSeries(R9SimpleCurveWidget::Series(QStringLiteral("CH1 mV"), QColor(0x4f, 0xc3, 0xf7), pts));
        clearResults();
        appendResultRow(QStringLiteral("usb-osc"), QStringLiteral("samples_acquired"),
                        QString::number(static_cast<int>(samples.size())), usbOscStatsLabel_->text());
        setStatus(QStringLiteral("Acquired %1 CH1 samples.").arg(static_cast<int>(samples.size())), false);
    } else {
        setStatus(QStringLiteral("USB OSC acquire failed (%1).").arg(rc), true);
    }
    return rc;
}

int R9D05BoardEngPanel::onUsbOscClose() {
    if (!usbOscController_) return 0;
    const int rc = usbOscController_->close();
    lastError_ = rc;
    setStatus(QStringLiteral("USB OSC closed (rc=%1).").arg(rc), rc != 0);
    return rc;
}

void R9D05BoardEngPanel::onUsbOscClearStats() {
    if (usbOscController_) {
        usbOscController_->clearStats();
        updateUsbOscStatsUi();
    }
}

int R9D05BoardEngPanel::loadUsbOscPlaybackCsvText(const QString &csvText, QString *detailOut) {
    const core::R84OscCsvTable table = core::R84UsbOscController::parseCsvDoubles(csvText.toUtf8().toStdString());
    std::string detail;
    const int rc = core::R84UsbOscController::validatePlaybackCsv(table, &detail);
    lastError_ = rc;
    if (detailOut) *detailOut = QString::fromStdString(detail);
    if (rc == 0) {
        QVector<QPointF> pts;
        pts.reserve(static_cast<int>(table.rows.size()));
        for (std::size_t i = 0; i < table.rows.size(); ++i) {
            pts.push_back(QPointF(table.rows[i][0], table.rows[i][1]));
        }
        usbOscCurve_->clearSeries();
        usbOscCurve_->addSeries(R9SimpleCurveWidget::Series(QStringLiteral("Playback CH1"), QColor(0x81, 0xc7, 0x84), pts));
        clearResults();
        appendResultRow(QStringLiteral("usb-osc"), QStringLiteral("playback_csv"),
                        QStringLiteral("%1 rows x %2 cols").arg(static_cast<int>(table.rows.size()))
                            .arg(static_cast<int>(table.columnCount)),
                        QString::fromStdString(detail));
        setStatus(QStringLiteral("Loaded 6-column USB OSC playback CSV (%1 rows).").arg(static_cast<int>(table.rows.size())), false);
    } else {
        setStatus(QStringLiteral("Invalid playback CSV: %1").arg(QString::fromStdString(detail)), true);
    }
    return rc;
}

int R9D05BoardEngPanel::compareUsbOscCsvTexts(const QString &csvA,
                                              const QString &csvB,
                                              QString *detailOut) {
    const core::R84OscCsvTable a = core::R84UsbOscController::parseCsvDoubles(csvA.toUtf8().toStdString());
    const core::R84OscCsvTable b = core::R84UsbOscController::parseCsvDoubles(csvB.toUtf8().toStdString());
    std::string detail;
    const int rc = core::R84UsbOscController::validateCompareCsv(a, b, &detail);
    lastError_ = rc;
    if (detailOut) *detailOut = QString::fromStdString(detail);
    setStatus(rc == 0 ? QStringLiteral("Compare CSV validation OK.")
                      : QStringLiteral("Compare CSV rejected: %1").arg(QString::fromStdString(detail)), rc != 0);
    return rc;
}

void R9D05BoardEngPanel::onUsbOscLoadPlaybackCsv() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) return;
    const QString path = QFileDialog::getOpenFileName(this, QStringLiteral("Load USB OSC Playback CSV"), QString(), QStringLiteral("CSV (*.csv);;All (*)"));
    if (path.isEmpty()) return;
    QString text;
    QString err;
    if (!r9ReadBoundedUtf8File(path, text, 4u * 1024u * 1024u, &err)) {
        lastError_ = -EIO;
        setStatus(QStringLiteral("CSV read failed: %1").arg(err), true);
        return;
    }
    (void)loadUsbOscPlaybackCsvText(text);
}

void R9D05BoardEngPanel::onUsbOscFilterNotice() {
    core::R84OscFilterStub stub;
    const core::R84OscFilterStub::ApplyNotice n = stub.onApplyClicked();
    clearResults();
    appendResultRow(QStringLiteral("usb-osc"), QStringLiteral("filter_stub"),
                    QString::fromStdString(n.title),
                    QStringLiteral("setupUiCalled=%1 msg=%2")
                        .arg(stub.setupUiCalled() ? QStringLiteral("true") : QStringLiteral("false"),
                             QString::fromStdString(n.message)));
    setStatus(QStringLiteral("Filter stub: %1").arg(QString::fromStdString(n.title)), false);
}

// ---------------------------------------------------------------------------
// Tab 13: OSC-Clamp (osc-clamp -- V(T) curve + 14 EC Bank-1 writes)
// ---------------------------------------------------------------------------

QWidget *R9D05BoardEngPanel::buildOscClampTab() {
    auto *w = new QWidget(this);
    w->setObjectName(QStringLiteral("r9D05TabOscClamp"));
    auto *lay = new QVBoxLayout(w);

    auto *grid = new QGridLayout();
    oscClampBoardEdit_ = new QLineEdit(QStringLiteral("ROG MAXIMUS Z690 APEX"), w);
    oscClampBoardEdit_->setObjectName(QStringLiteral("r9D05OscClampBoardEdit"));
    oscClampAmdCheck_ = new QCheckBox(QStringLiteral("AMD EC Base (0x92 vs Intel 0x80)"), w);
    oscClampAdcFallbackCheck_ = new QCheckBox(QStringLiteral("ADC Fallback (1.11x Intel)"), w);

    oscClampColdMarginSpin_ = new QDoubleSpinBox(w);
    oscClampColdMarginSpin_->setRange(0.0, 50.0);
    oscClampColdMarginSpin_->setValue(3.0);
    oscClampHotMarginSpin_ = new QDoubleSpinBox(w);
    oscClampHotMarginSpin_->setRange(0.0, 50.0);
    oscClampHotMarginSpin_->setValue(3.0);
    oscClampHighVMarginSpin_ = new QDoubleSpinBox(w);
    oscClampHighVMarginSpin_->setRange(0.0, 500.0);
    oscClampHighVMarginSpin_->setValue(20.0);
    oscClampLowVMarginSpin_ = new QDoubleSpinBox(w);
    oscClampLowVMarginSpin_->setRange(0.0, 500.0);
    oscClampLowVMarginSpin_->setValue(20.0);

    oscClampLightVEdit_ = new QLineEdit(QStringLiteral("1380, 1390, 1400"), w);
    oscClampLightTEdit_ = new QLineEdit(QStringLiteral("32, 34, 35"), w);
    oscClampHeavyVEdit_ = new QLineEdit(QStringLiteral("1220, 1230, 1240"), w);
    oscClampHeavyTEdit_ = new QLineEdit(QStringLiteral("78, 82, 85"), w);

    grid->addWidget(new QLabel(QStringLiteral("Motherboard:"), w), 0, 0);
    grid->addWidget(oscClampBoardEdit_, 0, 1);
    grid->addWidget(oscClampAmdCheck_, 0, 2);
    grid->addWidget(oscClampAdcFallbackCheck_, 0, 3);
    grid->addWidget(new QLabel(QStringLiteral("Cold/Hot T Margin (C):"), w), 1, 0);
    grid->addWidget(oscClampColdMarginSpin_, 1, 1);
    grid->addWidget(oscClampHotMarginSpin_, 1, 2);
    grid->addWidget(new QLabel(QStringLiteral("High/Low V Margin (mV):"), w), 2, 0);
    grid->addWidget(oscClampHighVMarginSpin_, 2, 1);
    grid->addWidget(oscClampLowVMarginSpin_, 2, 2);
    grid->addWidget(new QLabel(QStringLiteral("Light V (mV) / Light T (C):"), w), 3, 0);
    grid->addWidget(oscClampLightVEdit_, 3, 1);
    grid->addWidget(oscClampLightTEdit_, 3, 2, 1, 2);
    grid->addWidget(new QLabel(QStringLiteral("Heavy V (mV) / Heavy T (C):"), w), 4, 0);
    grid->addWidget(oscClampHeavyVEdit_, 4, 1);
    grid->addWidget(oscClampHeavyTEdit_, 4, 2, 1, 2);
    lay->addLayout(grid);

    auto *btnRow = new QHBoxLayout();
    auto *gateBtn = new QPushButton(QStringLiteral("Check Board Gate"), w);
    connect(gateBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onOscClampCheckBoardGate);
    auto *compBtn = new QPushButton(QStringLiteral("Compute V(T) Clamp Curve"), w);
    compBtn->setObjectName(QStringLiteral("r9D05OscClampComputeBtn"));
    connect(compBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onOscClampComputeCurve);
    auto *applyBtn = new QPushButton(QStringLiteral("Apply 14 EC Bank-1 Writes (Confirm)"), w);
    applyBtn->setObjectName(QStringLiteral("r9D05OscClampApplyBtn"));
    connect(applyBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onOscClampApplyDynamic);
    btnRow->addWidget(gateBtn);
    btnRow->addWidget(compBtn);
    btnRow->addWidget(applyBtn);
    btnRow->addStretch(1);
    lay->addLayout(btnRow);

    oscClampCurve_ = new R9SimpleCurveWidget(w);
    oscClampCurve_->setObjectName(QStringLiteral("r9D05OscClampCurve"));
    oscClampCurve_->setTitle(QStringLiteral("OSC-Clamp Ceiling / Floor V(T) Curve (0..115 C)"));
    oscClampCurve_->setAxisLabels(QStringLiteral("Temp (C)"), QStringLiteral("mV"));
    lay->addWidget(oscClampCurve_);
    return wrapInScrollArea(w, this);
}

void R9D05BoardEngPanel::onOscClampCheckBoardGate() {
    const bool ok = core::R84OscClampController::checkBoardGate(oscClampBoardEdit_->text().toUtf8().toStdString());
    lastError_ = ok ? 0 : -ENOTSUP;
    setStatus(ok ? QStringLiteral("OSC-Clamp board gate PASSED.")
                 : QStringLiteral("OSC-Clamp board gate rejected ('Not Supported!')."), !ok);
}

int R9D05BoardEngPanel::onOscClampComputeCurve() {
    std::vector<double> lv, lt, hv, ht;
    if (!parseDoubleList(oscClampLightVEdit_->text(), lv) ||
        !parseDoubleList(oscClampLightTEdit_->text(), lt) ||
        !parseDoubleList(oscClampHeavyVEdit_->text(), hv) ||
        !parseDoubleList(oscClampHeavyTEdit_->text(), ht)) {
        lastError_ = -EINVAL;
        setStatus(QStringLiteral("Invalid OSC-Clamp sample lists."), true);
        return lastError_;
    }
    core::R84OscClampParams p;
    p.coldTempMarginC = oscClampColdMarginSpin_->value();
    p.hotTempMarginC = oscClampHotMarginSpin_->value();
    p.highVoltMarginMv = oscClampHighVMarginSpin_->value();
    p.lowVoltMarginMv = oscClampLowVMarginSpin_->value();
    lastOscClampCurve_ = core::R84OscClampController::computeVtClampCurve(
        lv, lt, hv, ht, p, oscClampAdcFallbackCheck_->isChecked(), oscClampAmdCheck_->isChecked());
    lastError_ = lastOscClampCurve_.error;
    clearResults();
    if (lastOscClampCurve_.error == 0) {
        QVector<QPointF> ceilPts, floorPts;
        ceilPts.reserve(116);
        floorPts.reserve(116);
        for (int t = 0; t <= 115; ++t) {
            ceilPts.push_back(QPointF(static_cast<double>(t), lastOscClampCurve_.ceilingCurveMv[static_cast<std::size_t>(t)]));
            floorPts.push_back(QPointF(static_cast<double>(t), lastOscClampCurve_.floorCurveMv[static_cast<std::size_t>(t)]));
        }
        oscClampCurve_->clearSeries();
        oscClampCurve_->addSeries(R9SimpleCurveWidget::Series(QStringLiteral("Ceiling mV"), QColor(0xef, 0x53, 0x50), ceilPts));
        oscClampCurve_->addSeries(R9SimpleCurveWidget::Series(QStringLiteral("Floor mV"), QColor(0x42, 0xa5, 0xf5), floorPts));
        appendResultRow(QStringLiteral("osc-clamp"), QStringLiteral("ceil_high_vmax_mv"),
                        QString::number(lastOscClampCurve_.ceilHighVmaxMv, 'f', 2),
                        QStringLiteral("coldT=%1 C").arg(lastOscClampCurve_.ceilColdTC, 0, 'f', 1));
        appendResultRow(QStringLiteral("osc-clamp"), QStringLiteral("ceil_low_vmax_mv"),
                        QString::number(lastOscClampCurve_.ceilLowVmaxMv, 'f', 2),
                        QStringLiteral("hotT=%1 C").arg(lastOscClampCurve_.ceilHotTC, 0, 'f', 1));
        appendResultRow(QStringLiteral("osc-clamp"), QStringLiteral("floor_high_vmin_mv"),
                        QString::number(lastOscClampCurve_.floorHighVminMv, 'f', 2),
                        QStringLiteral("coldT=%1 C").arg(lastOscClampCurve_.floorColdTC, 0, 'f', 1));
        appendResultRow(QStringLiteral("osc-clamp"), QStringLiteral("floor_low_vmin_mv"),
                        QString::number(lastOscClampCurve_.floorLowVminMv, 'f', 2),
                        QStringLiteral("hotT=%1 C").arg(lastOscClampCurve_.floorHotTC, 0, 'f', 1));
        setStatus(QStringLiteral("Computed OSC-Clamp V(T) curve (0..115 C)."), false);
    } else {
        setStatus(QStringLiteral("OSC-Clamp curve error (%1): %2")
                      .arg(lastOscClampCurve_.error)
                      .arg(QString::fromStdString(lastOscClampCurve_.detail)), true);
    }
    return lastOscClampCurve_.error;
}

int R9D05BoardEngPanel::onOscClampApplyDynamic() {
    if (!ctx_.transports.ec) { lastError_ = -ENODEV; setStatus(QStringLiteral("EC transport unavailable for OSC-Clamp."), true); return lastError_; }
    if (lastOscClampCurve_.ceilHighVmaxMv <= 0.0 || lastOscClampCurve_.error != 0) {
        const int crc = onOscClampComputeCurve();
        if (crc != 0) return crc;
    }
    const bool isAmd = oscClampAmdCheck_->isChecked();
    const std::uint8_t base = isAmd ? core::R84OscClampController::kAmdBaseOffset
                                    : core::R84OscClampController::kIntelBaseOffset;
    if (!confirmWrite(QStringLiteral("Confirm Dynamic VClamp EC Write"),
                      QStringLiteral("Program 14 EC Bank-1 registers starting at %1 (%2)?")
                          .arg(hexByteQ(base), isAmd ? QStringLiteral("AMD") : QStringLiteral("Intel")))) {
        return -ECANCELED;
    }
    std::vector<core::R84OscClampEcWrite> trace;
    const int rc = core::R84OscClampController::applyDynamicVClamp(
        *ctx_.transports.ec, lastOscClampCurve_, isAmd, &trace);
    lastError_ = rc;
    appendResultRow(QStringLiteral("osc-clamp"), QStringLiteral("ec_writes"),
                    QString::number(static_cast<int>(trace.size())),
                    QStringLiteral("base=%1 rc=%2").arg(hexByteQ(base)).arg(rc));
    setStatus(rc == 0 ? QStringLiteral("Applied %1 EC Bank-1 dynamic VClamp writes.").arg(static_cast<int>(trace.size()))
                      : QStringLiteral("Dynamic VClamp apply failed (%1).").arg(rc), rc != 0);
    return rc;
}

// ---------------------------------------------------------------------------
// Tab 14: Get AC-LL (get-ac-ll -- rd_ec_ll_cometi + live R84GetAcLlEngine)
// ---------------------------------------------------------------------------

QWidget *R9D05BoardEngPanel::buildGetAcLlTab() {
    auto *w = new QWidget(this);
    w->setObjectName(QStringLiteral("r9D05TabGetAcLl"));
    auto *lay = new QVBoxLayout(w);

    auto *form = new QFormLayout();
    acLlCheckVrmSpin_ = new QSpinBox(w);
    acLlCheckVrmSpin_->setObjectName(QStringLiteral("r9D05AcLlCheckVrmSpin"));
    acLlCheckVrmSpin_->setRange(0, 12);
    acLlCheckVrmSpin_->setValue(4);
    acLlEcF1Edit_ = new QLineEdit(QStringLiteral("0x2C"), w);
    acLlVrmRdLlSpin_ = new QSpinBox(w);
    acLlVrmRdLlSpin_->setRange(0, 10);
    acLlVrmRdLlSpin_->setValue(4);

    acLlTargetVMvSpin_ = new QSpinBox(w);
    acLlTargetVMvSpin_->setObjectName(QStringLiteral("r9D05AcLlTargetVSpin"));
    acLlTargetVMvSpin_->setRange(0, 5000);
    acLlTargetVMvSpin_->setValue(1350);

    acLlMinOscMvSpin_ = new QSpinBox(w);
    acLlMinOscMvSpin_->setObjectName(QStringLiteral("r9D05AcLlMinOscSpin"));
    acLlMinOscMvSpin_->setRange(0, 5000);
    acLlMinOscMvSpin_->setValue(1150);

    acLlMinSioMvSpin_ = new QSpinBox(w);
    acLlMinSioMvSpin_->setObjectName(QStringLiteral("r9D05AcLlMinSioSpin"));
    acLlMinSioMvSpin_->setRange(0, 5000);
    acLlMinSioMvSpin_->setValue(1080);

    acLlMaxCurrentSpin_ = new QDoubleSpinBox(w);
    acLlMaxCurrentSpin_->setObjectName(QStringLiteral("r9D05AcLlMaxISpin"));
    acLlMaxCurrentSpin_->setDecimals(2);
    acLlMaxCurrentSpin_->setRange(0.0, 10000.0);
    acLlMaxCurrentSpin_->setValue(100.0);

    acLlPulseCountSpin_ = new QSpinBox(w);
    acLlPulseCountSpin_->setRange(1, 2000);
    acLlPulseCountSpin_->setValue(static_cast<int>(core::R84GetAcLlEngine::kDefaultPulseCount));

    form->addRow(QStringLiteral("checkvrm() Code (0..8):"), acLlCheckVrmSpin_);
    form->addRow(QStringLiteral("EC[0, 0xF1] Byte (hex):"), acLlEcF1Edit_);
    form->addRow(QStringLiteral("vrm_rd_ll Code (5..8):"), acLlVrmRdLlSpin_);
    form->addRow(QStringLiteral("Compute Target V (mV):"), acLlTargetVMvSpin_);
    form->addRow(QStringLiteral("Compute Min OSC V (mV):"), acLlMinOscMvSpin_);
    form->addRow(QStringLiteral("Compute Min SIO Raw V (mV):"), acLlMinSioMvSpin_);
    form->addRow(QStringLiteral("Compute Max Current (A):"), acLlMaxCurrentSpin_);
    form->addRow(QStringLiteral("Live Pulse Count:"), acLlPulseCountSpin_);
    lay->addLayout(form);

    auto *btnRow = new QHBoxLayout();
    auto *lkpBtn = new QPushButton(QStringLiteral("Lookup EC Loadline (Cometi)"), w);
    lkpBtn->setObjectName(QStringLiteral("r9D05AcLlLookupBtn"));
    connect(lkpBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onGetAcLlLookupCometi);
    auto *compBtn = new QPushButton(QStringLiteral("Compute DC/AC LL (Offline)"), w);
    compBtn->setObjectName(QStringLiteral("r9D05AcLlComputeBtn"));
    connect(compBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onGetAcLlCompute);
    auto *runBtn = new QPushButton(QStringLiteral("Run Live Get AC-LL (Confirm)"), w);
    runBtn->setObjectName(QStringLiteral("r9D05AcLlRunBtn"));
    connect(runBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onGetAcLlRunLive);
    btnRow->addWidget(lkpBtn);
    btnRow->addWidget(compBtn);
    btnRow->addWidget(runBtn);
    btnRow->addStretch(1);
    lay->addLayout(btnRow);

    acLlResultLabel_ = new QLabel(QStringLiteral("Get AC-LL: ready (Intel-only, H03/H09 safe)."), w);
    acLlResultLabel_->setWordWrap(true);
    lay->addWidget(acLlResultLabel_);
    lay->addStretch(1);
    return wrapInScrollArea(w, this);
}

int R9D05BoardEngPanel::onGetAcLlLookupCometi() {
    std::uint64_t f1 = 0;
    if (!parseUIntToken(acLlEcF1Edit_->text(), 0xFFu, f1, true)) {
        lastError_ = -EINVAL;
        setStatus(QStringLiteral("Invalid EC[0,0xF1] hex byte."), true);
        return lastError_;
    }
    const double mohm = core::r84ReadEcLlCometi(
        acLlCheckVrmSpin_->value(), static_cast<std::uint8_t>(f1), acLlVrmRdLlSpin_->value());
    lastError_ = 0;
    clearResults();
    const QString msg = QStringLiteral("EC Loadline = %1 mOhm (checkvrm=%2, F1=%3, rdLl=%4)")
                            .arg(mohm, 0, 'f', 4)
                            .arg(acLlCheckVrmSpin_->value())
                            .arg(hexByteQ(static_cast<std::uint8_t>(f1)))
                            .arg(acLlVrmRdLlSpin_->value());
    acLlResultLabel_->setText(msg);
    appendResultRow(QStringLiteral("get-ac-ll"), QStringLiteral("ec_loadline_mohm"),
                    QString::number(mohm, 'f', 4), msg);
    setStatus(msg, false);
    return 0;
}

int R9D05BoardEngPanel::computeGetAcLlOffline(int targetVMv,
                                              int minOscMv,
                                              int minSioRawMv,
                                              double maxCurrentA,
                                              double *dcLlOut,
                                              double *acLlOut) {
    if (dcLlOut) *dcLlOut = 0.0;
    if (acLlOut) *acLlOut = 0.0;
    if (targetVMv < 0 || targetVMv > 5000 ||
        minOscMv < 0 || minOscMv > 5000 ||
        minSioRawMv < 0 || minSioRawMv > 5000) {
        lastError_ = -EINVAL;
        setStatus(QStringLiteral("Get AC-LL compute: voltage inputs must be within 0..5000 mV."), true);
        return lastError_;
    }
    // H09 FIX: validate finite & [1.0, INT_MAX] BEFORE static_cast<int> / division!
    if (!std::isfinite(maxCurrentA) ||
        maxCurrentA < 1.0 ||
        maxCurrentA > static_cast<double>(std::numeric_limits<int>::max())) {
        lastError_ = -EDOM;
        const QString errMsg = QStringLiteral("Invalid current measurement (max_i == 0)");
        if (acLlResultLabel_) acLlResultLabel_->setText(errMsg);
        setStatus(QStringLiteral("Get AC-LL compute failed (-EDOM): %1").arg(errMsg), true);
        return lastError_;
    }

    std::uint64_t f1 = 0u;
    if (!parseUIntToken(acLlEcF1Edit_->text(), 0xFFu, f1, true)) {
        f1 = 0u;
    }
    const double mohm = core::r84ReadEcLlCometi(
        acLlCheckVrmSpin_->value(), static_cast<std::uint8_t>(f1), acLlVrmRdLlSpin_->value());

    const int maxIInt = static_cast<int>(maxCurrentA);
    const double maxIDbl = static_cast<double>(maxIInt);
    const double dcLl = static_cast<double>(targetVMv - static_cast<int>(static_cast<double>(minSioRawMv) * 1.11)) / maxIDbl;
    const double acLl = static_cast<double>(targetVMv - minOscMv) / maxIDbl;

    lastGetAcLlResult_ = core::R84GetAcLlResult();
    lastGetAcLlResult_.error = 0;
    lastGetAcLlResult_.ecLoadlineMohm = mohm;
    lastGetAcLlResult_.targetVMv = targetVMv;
    lastGetAcLlResult_.minOscMv = minOscMv;
    lastGetAcLlResult_.minSioRawMv = minSioRawMv;
    lastGetAcLlResult_.maxCurrentA = maxCurrentA;
    lastGetAcLlResult_.dcLl = dcLl;
    lastGetAcLlResult_.acLl = acLl;
    const QString dcStr = QString::number(dcLl, 'G', 6);
    const QString acStr = QString::number(acLl, 'G', 6);
    const QString msg = QStringLiteral("DC LL:%1, AC LL:%2").arg(dcStr, acStr);
    lastGetAcLlResult_.message = msg.toUtf8().toStdString();

    if (dcLlOut) *dcLlOut = dcLl;
    if (acLlOut) *acLlOut = acLl;
    lastError_ = 0;
    clearResults();
    appendResultRow(QStringLiteral("get-ac-ll"), QStringLiteral("dc_ll"), dcStr, msg);
    appendResultRow(QStringLiteral("get-ac-ll"), QStringLiteral("ac_ll"), acStr, msg);
    appendResultRow(QStringLiteral("get-ac-ll"), QStringLiteral("ec_loadline_mohm"),
                    QString::number(mohm, 'f', 4));
    if (acLlResultLabel_) acLlResultLabel_->setText(msg);
    setStatus(QStringLiteral("Computed offline Get AC-LL: %1").arg(msg), false);
    return 0;
}

int R9D05BoardEngPanel::onGetAcLlCompute() {
    return computeGetAcLlOffline(acLlTargetVMvSpin_->value(),
                                 acLlMinOscMvSpin_->value(),
                                 acLlMinSioMvSpin_->value(),
                                 acLlMaxCurrentSpin_->value());
}

int R9D05BoardEngPanel::onGetAcLlRunLive() {
    if (!ctx_.transports.ec || !getAcLlPlatformOverride_) {
        // Still allow absent USB OSC probe check if ec is missing? No: report -ENODEV cleanly.
        if (!ctx_.transports.ec) {
            lastError_ = -ENODEV;
            setStatus(QStringLiteral("EC transport unavailable for live Get AC-LL."), true);
            return lastError_;
        }
        if (!getAcLlPlatformOverride_) {
            // Probe USB OSC first so absent hardware reports exact H03 -ENODEV ("Device not found!").
            int port = 0xFF;
            const int probeRc = activeUsbOsc()->probeComPort(port);
            lastError_ = (probeRc != 0 || port == 0xFF) ? -ENODEV : -ENOTSUP;
            setStatus(lastError_ == -ENODEV
                          ? QStringLiteral("Get AC-LL: USB OSC Device not found! (-ENODEV)")
                          : QStringLiteral("Get AC-LL live platform hooks not bound (-ENOTSUP)."),
                      true);
            return lastError_;
        }
    }
    const unsigned pulses = static_cast<unsigned>(acLlPulseCountSpin_->value());
    if (!confirmWrite(QStringLiteral("Confirm Live Get AC-LL Calibration"),
                      QStringLiteral("Temporarily lock MSR 0x1AD & manual VCore for %1 transient pulses (restored on exit)?")
                          .arg(pulses))) {
        return -ECANCELED;
    }
    lastGetAcLlResult_ = core::R84GetAcLlEngine::run(
        *activeUsbOsc(), *ctx_.transports.ec, *getAcLlPlatformOverride_, activeClock(), nullptr, pulses);
    lastError_ = lastGetAcLlResult_.error;
    clearResults();
    const QString msg = QString::fromStdString(lastGetAcLlResult_.message);
    acLlResultLabel_->setText(msg);
    appendResultRow(QStringLiteral("get-ac-ll"), QStringLiteral("result"), msg,
                    QStringLiteral("rc=%1 msrRestored=%2 vrmRestored=%3")
                        .arg(lastGetAcLlResult_.error)
                        .arg(lastGetAcLlResult_.msrRestored ? QStringLiteral("true") : QStringLiteral("false"))
                        .arg(lastGetAcLlResult_.vrmOffsetRestored ? QStringLiteral("true") : QStringLiteral("false")));
    if (lastGetAcLlResult_.error == 0) {
        appendResultRow(QStringLiteral("get-ac-ll"), QStringLiteral("dc_ll"), QString::number(lastGetAcLlResult_.dcLl, 'G', 6));
        appendResultRow(QStringLiteral("get-ac-ll"), QStringLiteral("ac_ll"), QString::number(lastGetAcLlResult_.acLl, 'G', 6));
        appendResultRow(QStringLiteral("get-ac-ll"), QStringLiteral("ec_ll_mohm"),
                        QString::number(lastGetAcLlResult_.ecLoadlineMohm, 'f', 4));
    }
    setStatus(lastGetAcLlResult_.error == 0 ? msg : QStringLiteral("Get AC-LL failed (%1): %2").arg(lastGetAcLlResult_.error).arg(msg),
              lastGetAcLlResult_.error != 0);
    return lastGetAcLlResult_.error;
}

// ---------------------------------------------------------------------------
// Tab 15: Slipstream EC (slipstream-ec -- H02 offline-only ROM patcher)
// ---------------------------------------------------------------------------

QWidget *R9D05BoardEngPanel::buildSlipstreamTab() {
    auto *w = new QWidget(this);
    w->setObjectName(QStringLiteral("r9D05TabSlipstreamEc"));
    auto *lay = new QVBoxLayout(w);

    auto *grid = new QGridLayout();
    slipBiosPathEdit_ = new QLineEdit(w);
    slipBiosPathEdit_->setObjectName(QStringLiteral("r9D05SlipBiosPathEdit"));
    slipEcPathEdit_ = new QLineEdit(w);
    slipEcPathEdit_->setObjectName(QStringLiteral("r9D05SlipEcPathEdit"));
    slipOutPathEdit_ = new QLineEdit(w);
    slipOutPathEdit_->setObjectName(QStringLiteral("r9D05SlipOutPathEdit"));
    slipVerEdit_ = new QLineEdit(w);
    slipVerEdit_->setMaxLength(16);
    slipBrdSpin_ = new QSpinBox(w);
    slipBrdSpin_->setRange(-1, 255);
    slipBrdSpin_->setValue(-1);
    slipBrdSpin_->setSpecialValueText(QStringLiteral("Keep (-1)"));

    auto *bBios = new QPushButton(QStringLiteral("Browse..."), w);
    connect(bBios, &QPushButton::clicked, this, &R9D05BoardEngPanel::onSlipstreamBrowseBios);
    auto *bEc = new QPushButton(QStringLiteral("Browse..."), w);
    connect(bEc, &QPushButton::clicked, this, &R9D05BoardEngPanel::onSlipstreamBrowseEc);
    auto *bOut = new QPushButton(QStringLiteral("Browse..."), w);
    connect(bOut, &QPushButton::clicked, this, &R9D05BoardEngPanel::onSlipstreamBrowseOut);

    grid->addWidget(new QLabel(QStringLiteral("Input BIOS ROM:"), w), 0, 0);
    grid->addWidget(slipBiosPathEdit_, 0, 1);
    grid->addWidget(bBios, 0, 2);
    grid->addWidget(new QLabel(QStringLiteral("Input 128 KB EC ROM:"), w), 1, 0);
    grid->addWidget(slipEcPathEdit_, 1, 1);
    grid->addWidget(bEc, 1, 2);
    grid->addWidget(new QLabel(QStringLiteral("Output Copy Path:"), w), 2, 0);
    grid->addWidget(slipOutPathEdit_, 2, 1);
    grid->addWidget(bOut, 2, 2);
    grid->addWidget(new QLabel(QStringLiteral("Override Version (opt):"), w), 3, 0);
    grid->addWidget(slipVerEdit_, 3, 1);
    grid->addWidget(new QLabel(QStringLiteral("Override Brd (-1=keep):"), w), 4, 0);
    grid->addWidget(slipBrdSpin_, 4, 1);
    lay->addLayout(grid);

    auto *btnRow = new QHBoxLayout();
    auto *inspBtn = new QPushButton(QStringLiteral("Locate & Inspect BIOS EC"), w);
    inspBtn->setObjectName(QStringLiteral("r9D05SlipInspectBtn"));
    connect(inspBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onSlipstreamInspect);
    auto *extBtn = new QPushButton(QStringLiteral("Extract 128 KB EC Copy"), w);
    extBtn->setObjectName(QStringLiteral("r9D05SlipExtractBtn"));
    connect(extBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onSlipstreamExtract);
    auto *patBtn = new QPushButton(QStringLiteral("Slipstream EC Offline Copy"), w);
    patBtn->setObjectName(QStringLiteral("r9D05SlipPatchBtn"));
    connect(patBtn, &QPushButton::clicked, this, &R9D05BoardEngPanel::onSlipstreamPatch);
    btnRow->addWidget(inspBtn);
    btnRow->addWidget(extBtn);
    btnRow->addWidget(patBtn);
    btnRow->addStretch(1);
    lay->addLayout(btnRow);

    slipStatusLabel_ = new QLabel(QStringLiteral("Slipstream EC: offline copy only (H02 bounds-checked)."), w);
    slipStatusLabel_->setWordWrap(true);
    lay->addWidget(slipStatusLabel_);
    lay->addStretch(1);
    return wrapInScrollArea(w, this);
}

void R9D05BoardEngPanel::onSlipstreamBrowseBios() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) return;
    const QString p = QFileDialog::getOpenFileName(this, QStringLiteral("Select Input BIOS ROM"));
    if (!p.isEmpty()) slipBiosPathEdit_->setText(p);
}

void R9D05BoardEngPanel::onSlipstreamBrowseEc() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) return;
    const QString p = QFileDialog::getOpenFileName(this, QStringLiteral("Select Input 128 KB EC ROM"));
    if (!p.isEmpty()) slipEcPathEdit_->setText(p);
}

void R9D05BoardEngPanel::onSlipstreamBrowseOut() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) return;
    const QString p = QFileDialog::getSaveFileName(this, QStringLiteral("Select Output ROM Path"));
    if (!p.isEmpty()) slipOutPathEdit_->setText(p);
}

int R9D05BoardEngPanel::runSlipstreamInspect(const QString &biosPath, core::R84SlipstreamResult *out) {
    std::vector<std::uint8_t> bios;
    QString ioErr;
    if (!readBoundedBinaryFile(biosPath, bios, kMaxRomFileBytes, &ioErr)) {
        lastError_ = -EIO;
        setStatus(QStringLiteral("Failed to read BIOS ROM: %1").arg(ioErr), true);
        return lastError_;
    }
    core::R84SlipstreamResult res;
    res.error = core::R84SlipstreamEcEngine::locateEcRegion(bios, res.ecOffset, res.signature);
    if (res.error == 0) {
        res.error = core::R84SlipstreamEcEngine::readBiosEcMetadata(bios, res.ecOffset, res.ecVersion, res.brdType);
    }
    if (res.error == 0) {
        res.sha256Hex = core::R84SlipstreamEcEngine::computeSha256Hex(bios.data(), bios.size());
    }
    if (out) *out = res;
    lastError_ = res.error;
    clearResults();
    if (res.error == 0) {
        const QString msg = QStringLiteral("EC offset=0x%1 ver='%2' brd=%3")
                                .arg(static_cast<qulonglong>(res.ecOffset), 0, 16)
                                .arg(QString::fromStdString(res.ecVersion))
                                .arg(hexByteQ(res.brdType));
        slipStatusLabel_->setText(msg);
        appendResultRow(QStringLiteral("slipstream-ec"), QStringLiteral("ec_offset"),
                        QStringLiteral("0x%1").arg(static_cast<qulonglong>(res.ecOffset), 0, 16));
        appendResultRow(QStringLiteral("slipstream-ec"), QStringLiteral("ec_version"),
                        QString::fromStdString(res.ecVersion));
        appendResultRow(QStringLiteral("slipstream-ec"), QStringLiteral("brd_type"), hexByteQ(res.brdType));
        appendResultRow(QStringLiteral("slipstream-ec"), QStringLiteral("sha256"),
                        QString::fromStdString(res.sha256Hex));
        setStatus(msg, false);
    } else {
        setStatus(QStringLiteral("Slipstream EC locate/inspect failed (%1).").arg(res.error), true);
    }
    return res.error;
}

int R9D05BoardEngPanel::runSlipstreamExtract(const QString &biosPath, const QString &ecOutPath) {
    if (biosPath.isEmpty() || ecOutPath.isEmpty() || biosPath == ecOutPath) {
        lastError_ = -EINVAL;
        setStatus(QStringLiteral("Slipstream extract requires distinct BIOS input and EC output paths."), true);
        return lastError_;
    }
    std::vector<std::uint8_t> bios;
    QString ioErr;
    if (!readBoundedBinaryFile(biosPath, bios, kMaxRomFileBytes, &ioErr)) {
        lastError_ = -EIO;
        setStatus(QStringLiteral("Failed to read BIOS ROM: %1").arg(ioErr), true);
        return lastError_;
    }
    std::size_t off = 0u;
    core::R84SlipstreamSignature sig = core::R84SlipstreamSignature::None;
    int rc = core::R84SlipstreamEcEngine::locateEcRegion(bios, off, sig);
    std::vector<std::uint8_t> ecBytes;
    if (rc == 0) rc = core::R84SlipstreamEcEngine::extractEc128k(bios, off, ecBytes);
    if (rc != 0) {
        lastError_ = rc;
        setStatus(QStringLiteral("EC 128 KB extraction failed (%1).").arg(rc), true);
        return rc;
    }
    if (!writeBinaryFile(ecOutPath, ecBytes, &ioErr)) {
        lastError_ = -EIO;
        setStatus(QStringLiteral("Failed to write extracted EC: %1").arg(ioErr), true);
        return lastError_;
    }
    lastError_ = 0;
    const QString sha = QString::fromStdString(
        core::R84SlipstreamEcEngine::computeSha256Hex(ecBytes.data(), ecBytes.size()));
    clearResults();
    appendResultRow(QStringLiteral("slipstream-ec"), QStringLiteral("extracted_ec_bytes"),
                    QString::number(static_cast<qulonglong>(ecBytes.size())), ecOutPath);
    appendResultRow(QStringLiteral("slipstream-ec"), QStringLiteral("extracted_sha256"), sha);
    slipStatusLabel_->setText(QStringLiteral("Extracted 128 KB EC -> %1").arg(ecOutPath));
    setStatus(QStringLiteral("Extracted 128 KB EC region (SHA256=%1).").arg(sha), false);
    return 0;
}

int R9D05BoardEngPanel::runSlipstreamPatch(const QString &biosPath,
                                           const QString &ecPath,
                                           const QString &outPath,
                                           const QString &overrideVer,
                                           int overrideBrd,
                                           core::R84SlipstreamResult *out) {
    if (biosPath.isEmpty() || ecPath.isEmpty() || outPath.isEmpty() ||
        outPath == biosPath || outPath == ecPath) {
        lastError_ = -EINVAL;
        setStatus(QStringLiteral("Slipstream patch requires distinct output path (immutable input policy)."), true);
        return lastError_;
    }
    std::vector<std::uint8_t> bios, ecImg;
    QString ioErr;
    if (!readBoundedBinaryFile(biosPath, bios, kMaxRomFileBytes, &ioErr)) {
        lastError_ = -EIO;
        setStatus(QStringLiteral("Failed to read BIOS ROM: %1").arg(ioErr), true);
        return lastError_;
    }
    if (!readBoundedBinaryFile(ecPath, ecImg, kMaxRomFileBytes, &ioErr)) {
        lastError_ = -EIO;
        setStatus(QStringLiteral("Failed to read EC ROM: %1").arg(ioErr), true);
        return lastError_;
    }
    std::vector<std::uint8_t> biosOut;
    const core::R84SlipstreamResult res = core::R84SlipstreamEcEngine::slipstreamEc(
        bios, ecImg, overrideVer.toUtf8().toStdString(), overrideBrd, biosOut);
    if (out) *out = res;
    if (res.error != 0) {
        lastError_ = res.error;
        setStatus(QStringLiteral("Slipstream EC failed (%1): %2")
                      .arg(res.error).arg(QString::fromStdString(res.detail)), true);
        return res.error;
    }
    if (!writeBinaryFile(outPath, biosOut, &ioErr)) {
        lastError_ = -EIO;
        setStatus(QStringLiteral("Failed to write patched BIOS copy: %1").arg(ioErr), true);
        return lastError_;
    }
    lastError_ = 0;
    clearResults();
    appendResultRow(QStringLiteral("slipstream-ec"), QStringLiteral("ec_offset"),
                    QStringLiteral("0x%1").arg(static_cast<qulonglong>(res.ecOffset), 0, 16));
    appendResultRow(QStringLiteral("slipstream-ec"), QStringLiteral("ec_version"),
                    QString::fromStdString(res.ecVersion));
    appendResultRow(QStringLiteral("slipstream-ec"), QStringLiteral("brd_type"), hexByteQ(res.brdType));
    appendResultRow(QStringLiteral("slipstream-ec"), QStringLiteral("sha256"),
                    QString::fromStdString(res.sha256Hex), outPath);
    const QString msg = QStringLiteral("Slipstreamed EC into offline BIOS copy (%1 bytes). SHA256=%2")
                            .arg(static_cast<qulonglong>(biosOut.size()))
                            .arg(QString::fromStdString(res.sha256Hex));
    slipStatusLabel_->setText(msg);
    setStatus(msg, false);
    return 0;
}

int R9D05BoardEngPanel::onSlipstreamInspect() {
    return runSlipstreamInspect(slipBiosPathEdit_->text());
}

int R9D05BoardEngPanel::onSlipstreamExtract() {
    return runSlipstreamExtract(slipBiosPathEdit_->text(), slipOutPathEdit_->text());
}

int R9D05BoardEngPanel::onSlipstreamPatch() {
    return runSlipstreamPatch(slipBiosPathEdit_->text(),
                              slipEcPathEdit_->text(),
                              slipOutPathEdit_->text(),
                              slipVerEdit_->text(),
                              slipBrdSpin_->value());
}

// ============================================================================
// 2. R9D05FlashEcPanel Implementation (H01 Permanent Hard-Block on Live Flash)
// ============================================================================

R9D05FlashEcPanel::R9D05FlashEcPanel(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      suppressDialogs_(ctx.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")),
      lastError_(0),
      liveBlockAttempts_(0u),
      safetyBanner_(nullptr),
      statusBanner_(nullptr),
      inputRomPathEdit_(nullptr),
      outputRomPathEdit_(nullptr),
      overrideVerEdit_(nullptr),
      overrideBrdSpin_(nullptr),
      dontUpdateCheck_(nullptr),
      liveFlashBtn_(nullptr),
      resultsTable_(nullptr) {
    setObjectName(QStringLiteral("r9D05FlashEcPanel"));
    setWindowTitle(QStringLiteral("Flash EC (H01 Hard-Blocked Live; Offline Inspection Only)"));

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(8, 8, 8, 8);
    root->setSpacing(6);

    // Permanent non-dismissible H01 safety warning banner.
    safetyBanner_ = new QLabel(
        QStringLiteral("PERMANENT SAFETY BLOCK (H01): Live motherboard EC SPI chip-erase/program is "
                       "HARD-BLOCKED (-EPERM) in OCTool to prevent irreversible board bricking. "
                       "This panel performs OFFLINE 128 KB EC ROM inspection and offline copy patching ONLY."),
        this);
    safetyBanner_->setObjectName(QStringLiteral("r9D05FlashEcSafetyBanner"));
    safetyBanner_->setWordWrap(true);
    safetyBanner_->setFrameShape(QFrame::StyledPanel);
    safetyBanner_->setMargin(8);
    safetyBanner_->setStyleSheet(
        QStringLiteral("QLabel { background: #4a1212; color: #ffe2e2; border: 2px solid #d03030; font-weight: bold; }"));
    root->addWidget(safetyBanner_);

    statusBanner_ = r9MakeStatusBanner(
        this, QStringLiteral("r9D05FlashEcStatusBanner"),
        QStringLiteral("Offline FlashEC inspection & copy patcher ready (live_hardware_flash_allowed=false)."));
    r9SetStatusBanner(statusBanner_, statusBanner_->text(), false);
    root->addWidget(statusBanner_);

    auto *grid = new QGridLayout();
    inputRomPathEdit_ = new QLineEdit(this);
    inputRomPathEdit_->setObjectName(QStringLiteral("r9D05FlashEcInputPath"));
    outputRomPathEdit_ = new QLineEdit(this);
    outputRomPathEdit_->setObjectName(QStringLiteral("r9D05FlashEcOutputPath"));
    overrideVerEdit_ = new QLineEdit(this);
    overrideVerEdit_->setObjectName(QStringLiteral("r9D05FlashEcOverrideVer"));
    overrideVerEdit_->setMaxLength(4);
    overrideVerEdit_->setPlaceholderText(QStringLiteral("Optional 1..4 ASCII chars (left-padded with '0', e.g. 0901)"));
    overrideBrdSpin_ = new QSpinBox(this);
    overrideBrdSpin_->setObjectName(QStringLiteral("r9D05FlashEcOverrideBrd"));
    overrideBrdSpin_->setRange(-1, 255);
    overrideBrdSpin_->setValue(-1);
    overrideBrdSpin_->setSpecialValueText(QStringLiteral("Keep (-1)"));
    dontUpdateCheck_ = new QCheckBox(QStringLiteral("Set Don't-Update Flag (0xEC1F = 0x4D)"), this);
    dontUpdateCheck_->setObjectName(QStringLiteral("r9D05FlashEcDontUpdateCheck"));

    auto *browseInBtn = new QPushButton(QStringLiteral("Browse..."), this);
    connect(browseInBtn, &QPushButton::clicked, this, &R9D05FlashEcPanel::onBrowseInputClicked);
    auto *browseOutBtn = new QPushButton(QStringLiteral("Browse..."), this);
    connect(browseOutBtn, &QPushButton::clicked, this, &R9D05FlashEcPanel::onBrowseOutputClicked);

    grid->addWidget(new QLabel(QStringLiteral("Input 128 KB EC ROM:"), this), 0, 0);
    grid->addWidget(inputRomPathEdit_, 0, 1);
    grid->addWidget(browseInBtn, 0, 2);
    grid->addWidget(new QLabel(QStringLiteral("Output Patched Copy:"), this), 1, 0);
    grid->addWidget(outputRomPathEdit_, 1, 1);
    grid->addWidget(browseOutBtn, 1, 2);
    grid->addWidget(new QLabel(QStringLiteral("Override Version (4 chars):"), this), 2, 0);
    grid->addWidget(overrideVerEdit_, 2, 1);
    grid->addWidget(new QLabel(QStringLiteral("Override Brd Type (0x200F/0xEC02):"), this), 3, 0);
    grid->addWidget(overrideBrdSpin_, 3, 1);
    grid->addWidget(dontUpdateCheck_, 4, 0, 1, 2);
    root->addLayout(grid);

    auto *btnRow = new QHBoxLayout();
    auto *statusBtn = new QPushButton(QStringLiteral("Policy Status"), this);
    statusBtn->setObjectName(QStringLiteral("r9D05FlashEcStatusBtn"));
    connect(statusBtn, &QPushButton::clicked, this, &R9D05FlashEcPanel::onStatusClicked);

    auto *inspectBtn = new QPushButton(QStringLiteral("Inspect Offline ROM"), this);
    inspectBtn->setObjectName(QStringLiteral("r9D05FlashEcInspectBtn"));
    connect(inspectBtn, &QPushButton::clicked, this, &R9D05FlashEcPanel::onInspectClicked);

    auto *patchBtn = new QPushButton(QStringLiteral("Patch Offline Copy"), this);
    patchBtn->setObjectName(QStringLiteral("r9D05FlashEcPatchBtn"));
    connect(patchBtn, &QPushButton::clicked, this, &R9D05FlashEcPanel::onPatchOfflineClicked);

    auto *capBtn = new QPushButton(QStringLiteral("Load Capture JSON..."), this);
    connect(capBtn, &QPushButton::clicked, this, &R9D05FlashEcPanel::onLoadCaptureClicked);

    auto *expJsonBtn = new QPushButton(QStringLiteral("Export JSON"), this);
    connect(expJsonBtn, &QPushButton::clicked, this, &R9D05FlashEcPanel::onExportJsonClicked);

    auto *expCsvBtn = new QPushButton(QStringLiteral("Export CSV"), this);
    connect(expCsvBtn, &QPushButton::clicked, this, &R9D05FlashEcPanel::onExportCsvClicked);

    btnRow->addWidget(statusBtn);
    btnRow->addWidget(inspectBtn);
    btnRow->addWidget(patchBtn);
    btnRow->addWidget(capBtn);
    btnRow->addWidget(expJsonBtn);
    btnRow->addWidget(expCsvBtn);
    root->addLayout(btnRow);

    // Permanently disabled & hard-blocked live flash button whose handler ALWAYS returns -EPERM.
    liveFlashBtn_ = new QPushButton(
        QStringLiteral("Live Hardware EC Flash (HARD-BLOCKED: -EPERM)"), this);
    liveFlashBtn_->setObjectName(QStringLiteral("r9D05FlashEcLiveFlashBtn"));
    liveFlashBtn_->setEnabled(false);
    liveFlashBtn_->setToolTip(
        QStringLiteral("Permanently disabled (H01). Even programmatic invocation returns -EPERM with ZERO bus calls."));
    connect(liveFlashBtn_, &QPushButton::clicked, this, &R9D05FlashEcPanel::attemptLiveHardwareFlash);
    root->addWidget(liveFlashBtn_);

    resultsTable_ = new QTableWidget(0, 4, this);
    resultsTable_->setObjectName(QStringLiteral("r9D05FlashEcTable"));
    resultsTable_->setHorizontalHeaderLabels(
        QStringList() << QStringLiteral("Section")
                      << QStringLiteral("Field")
                      << QStringLiteral("Value")
                      << QStringLiteral("Detail"));
    resultsTable_->horizontalHeader()->setStretchLastSection(true);
    resultsTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    resultsTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    root->addWidget(resultsTable_, 1);

    // Populate pure-metadata policy status table (ZERO hardware/file/timer I/O!).
    (void)refreshPolicyStatus();
}

R9D05FlashEcPanel::~R9D05FlashEcPanel() = default;

void R9D05FlashEcPanel::setStatus(const QString &text, bool isError) {
    r9SetStatusBanner(statusBanner_, text, isError);
}

QString R9D05FlashEcPanel::statusText() const {
    return statusBanner_ ? statusBanner_->text() : QString();
}

void R9D05FlashEcPanel::clearResults() {
    if (resultsTable_) resultsTable_->setRowCount(0);
}

void R9D05FlashEcPanel::appendResultRow(const QString &section,
                                        const QString &field,
                                        const QString &value,
                                        const QString &detail) {
    if (!resultsTable_) return;
    const int row = resultsTable_->rowCount();
    resultsTable_->insertRow(row);
    resultsTable_->setItem(row, 0, new QTableWidgetItem(section));
    resultsTable_->setItem(row, 1, new QTableWidgetItem(field));
    resultsTable_->setItem(row, 2, new QTableWidgetItem(value));
    resultsTable_->setItem(row, 3, new QTableWidgetItem(detail));
}

int R9D05FlashEcPanel::refreshPolicyStatus() {
    lastError_ = 0;
    clearResults();
    appendResultRow(QStringLiteral("status"), QStringLiteral("live_hardware_flash_allowed"),
                    core::R84FlashEcEngine::isLiveHardwareFlashAllowed()
                        ? QStringLiteral("true") : QStringLiteral("false"),
                    QStringLiteral("compile-time H01 invariant"));
    appendResultRow(QStringLiteral("status"), QStringLiteral("write_safety"),
                    QString::fromLatin1(core::r9WriteSafetyName(core::R9WriteSafety::HardBlocked)),
                    QStringLiteral("r9-flashec catalog policy"));
    appendResultRow(QStringLiteral("status"), QStringLiteral("policy"),
                    QStringLiteral("HARD-BLOCKED (-EPERM)"),
                    QStringLiteral("live SPI erase/program forbidden"));
    appendResultRow(QStringLiteral("status"), QStringLiteral("live_context_attached"),
                    ctx_.hasLiveHardware() ? QStringLiteral("yes (live flash blocked)")
                                           : QStringLiteral("no (offline)"),
                    QStringLiteral("zero bus calls performed"));
    appendResultRow(QStringLiteral("status"), QStringLiteral("image_size_bytes"),
                    QString::number(static_cast<qulonglong>(core::R84FlashEcEngine::kImageSizeBytes)),
                    QStringLiteral("512 pages x 256 bytes"));
    appendResultRow(QStringLiteral("status"), QStringLiteral("fast_marker_offsets"),
                    QStringLiteral("0x%1, 0x%2")
                        .arg(static_cast<qulonglong>(core::R84FlashEcEngine::kFastMarkerOffsetA), 0, 16)
                        .arg(static_cast<qulonglong>(core::R84FlashEcEngine::kFastMarkerOffsetB), 0, 16),
                    QStringLiteral("MBEC- version tag fast paths"));
    appendResultRow(QStringLiteral("status"), QStringLiteral("brd_type_offsets"),
                    QStringLiteral("0x%1, 0x%2")
                        .arg(static_cast<qulonglong>(core::R84FlashEcEngine::kBrdTypeOffsetA), 0, 16)
                        .arg(static_cast<qulonglong>(core::R84FlashEcEngine::kBrdTypeOffsetB), 0, 16));
    appendResultRow(QStringLiteral("status"), QStringLiteral("dont_update_offset"),
                    QStringLiteral("0x%1 (marker=%2)")
                        .arg(static_cast<qulonglong>(core::R84FlashEcEngine::kDontUpdateOffset), 0, 16)
                        .arg(hexByteQ(core::R84FlashEcEngine::kDontUpdateMarker)));
    return 0;
}

int R9D05FlashEcPanel::attemptLiveHardwareFlash() {
    ++liveBlockAttempts_;
    if (liveFlashBtn_) liveFlashBtn_->setEnabled(false);

    // Defense-in-depth: also route through R84FlashEcEngine::flashToDevice against a
    // non-mock refusal sentinel (ZERO bus calls, guaranteed -EPERM!).
    LiveHardwareFlashRefusalDevice refusalDevice;
    std::vector<std::uint8_t> emptyImg;
    const core::R84FlashEcPatchResult res = core::R84FlashEcEngine::flashToDevice(
        refusalDevice, emptyImg, std::string(), -1, false);
    const int rc = (res.error != 0) ? res.error : -EPERM;
    lastError_ = rc;
    setStatus(QString::fromStdString(res.detail), true);
    appendResultRow(QStringLiteral("hard-block"), QStringLiteral("live_flash_attempt"),
                    QStringLiteral("-EPERM (%1)").arg(rc),
                    QStringLiteral("ZERO bus calls executed (attempt #%1)").arg(liveBlockAttempts_));
    return -EPERM;
}

int R9D05FlashEcPanel::attemptFlashOnDevice(core::IR84VirtualFlashDevice &device,
                                            const std::vector<std::uint8_t> &imageIn) {
    if (!device.isOfflineMockDevice()) {
        ++liveBlockAttempts_;
    }
    const core::R84FlashEcPatchResult res = core::R84FlashEcEngine::flashToDevice(
        device, imageIn,
        overrideVerEdit_->text().toUtf8().toStdString(),
        overrideBrdSpin_->value(),
        dontUpdateCheck_->isChecked());
    lastError_ = res.error;
    setStatus(QString::fromStdString(res.detail), res.error != 0);
    return res.error;
}

int R9D05FlashEcPanel::inspectRomBytes(const std::vector<std::uint8_t> &image, QString *errorOut) {
    if (errorOut) errorOut->clear();
    std::string ver;
    std::size_t markerOff = 0u;
    bool fastHit = false;
    const int rc = core::R84FlashEcEngine::findTargetVersion(image, ver, &markerOff, &fastHit);
    lastError_ = rc;
    clearResults();
    if (rc != 0) {
        const QString msg = QStringLiteral("EC ROM inspect failed (%1): image must be >= 128 KB and contain 'MBEC-' tag.").arg(rc);
        if (errorOut) *errorOut = msg;
        setStatus(msg, true);
        return rc;
    }

    const std::uint8_t brdA = image[core::R84FlashEcEngine::kBrdTypeOffsetA];
    const std::uint8_t brdB = image[core::R84FlashEcEngine::kBrdTypeOffsetB];
    const std::uint8_t dontUpd = image[core::R84FlashEcEngine::kDontUpdateOffset];
    const std::string sha = core::R84SlipstreamEcEngine::computeSha256Hex(image.data(), image.size());

    appendResultRow(QStringLiteral("inspect"), QStringLiteral("size_bytes"),
                    QString::number(static_cast<qulonglong>(image.size())));
    appendResultRow(QStringLiteral("inspect"), QStringLiteral("detected_version"),
                    QString::fromStdString(ver),
                    QStringLiteral("marker=0x%1 fast_path=%2")
                        .arg(static_cast<qulonglong>(markerOff), 0, 16)
                        .arg(fastHit ? QStringLiteral("true") : QStringLiteral("false")));
    appendResultRow(QStringLiteral("inspect"), QStringLiteral("brd_type_0x200F"), hexByteQ(brdA));
    appendResultRow(QStringLiteral("inspect"), QStringLiteral("brd_type_0xEC02"), hexByteQ(brdB));
    appendResultRow(QStringLiteral("inspect"), QStringLiteral("dont_update_0xEC1F"),
                    hexByteQ(dontUpd),
                    dontUpd == core::R84FlashEcEngine::kDontUpdateMarker
                        ? QStringLiteral("flag SET (0x4D)") : QStringLiteral("flag clear"));
    appendResultRow(QStringLiteral("inspect"), QStringLiteral("sha256"), QString::fromStdString(sha));
    setStatus(QStringLiteral("Inspected offline EC ROM: version='%1' brd=%2/%3.")
                  .arg(QString::fromStdString(ver), hexByteQ(brdA), hexByteQ(brdB)), false);
    return 0;
}

int R9D05FlashEcPanel::inspectRomFile(const QString &path, QString *errorOut) {
    std::vector<std::uint8_t> bytes;
    QString ioErr;
    if (!readBoundedBinaryFile(path, bytes, kMaxRomFileBytes, &ioErr)) {
        lastError_ = -EIO;
        if (errorOut) *errorOut = ioErr;
        setStatus(QStringLiteral("Failed to read EC ROM file: %1").arg(ioErr), true);
        return lastError_;
    }
    return inspectRomBytes(bytes, errorOut);
}

int R9D05FlashEcPanel::patchRomBytesOffline(const std::vector<std::uint8_t> &imageIn,
                                            const std::string &overrideVer,
                                            int overrideBrd,
                                            bool setDontUpdateFlag,
                                            std::vector<std::uint8_t> &imageOut,
                                            core::R84FlashEcPatchResult *diagOut) {
    core::R84FlashEcPatchResult diag;
    const int rc = core::R84FlashEcEngine::patchImageCopy(
        imageIn, overrideVer, overrideBrd, setDontUpdateFlag, imageOut, &diag);
    if (diagOut) *diagOut = diag;
    lastError_ = rc;
    clearResults();
    if (rc != 0) {
        setStatus(QStringLiteral("Offline EC ROM patch failed (%1): %2")
                      .arg(rc).arg(QString::fromStdString(diag.detail)), true);
        return rc;
    }
    const std::string sha = core::R84SlipstreamEcEngine::computeSha256Hex(imageOut.data(), imageOut.size());
    appendResultRow(QStringLiteral("patch-offline"), QStringLiteral("output_size_bytes"),
                    QString::number(static_cast<qulonglong>(imageOut.size())));
    appendResultRow(QStringLiteral("patch-offline"), QStringLiteral("version"),
                    QString::fromStdString(diag.detectedVersion),
                    QStringLiteral("marker=0x%1").arg(static_cast<qulonglong>(diag.markerOffset), 0, 16));
    appendResultRow(QStringLiteral("patch-offline"), QStringLiteral("brd_type_0x200F"),
                    hexByteQ(imageOut[core::R84FlashEcEngine::kBrdTypeOffsetA]));
    appendResultRow(QStringLiteral("patch-offline"), QStringLiteral("brd_type_0xEC02"),
                    hexByteQ(imageOut[core::R84FlashEcEngine::kBrdTypeOffsetB]));
    appendResultRow(QStringLiteral("patch-offline"), QStringLiteral("dont_update_0xEC1F"),
                    hexByteQ(imageOut[core::R84FlashEcEngine::kDontUpdateOffset]));
    appendResultRow(QStringLiteral("patch-offline"), QStringLiteral("sha256"), QString::fromStdString(sha));
    setStatus(QStringLiteral("Patched offline 128 KB EC ROM copy (ver='%1').").arg(QString::fromStdString(diag.detectedVersion)), false);
    return 0;
}

int R9D05FlashEcPanel::patchRomFileOffline(const QString &inPath,
                                           const QString &outPath,
                                           QString *errorOut) {
    if (errorOut) errorOut->clear();
    if (inPath.isEmpty() || outPath.isEmpty() || inPath == outPath) {
        lastError_ = -EINVAL;
        const QString msg = QStringLiteral("Offline patch requires distinct input and output file paths.");
        if (errorOut) *errorOut = msg;
        setStatus(msg, true);
        return lastError_;
    }
    std::vector<std::uint8_t> inBytes;
    QString ioErr;
    if (!readBoundedBinaryFile(inPath, inBytes, kMaxRomFileBytes, &ioErr)) {
        lastError_ = -EIO;
        if (errorOut) *errorOut = ioErr;
        setStatus(QStringLiteral("Failed to read input EC ROM: %1").arg(ioErr), true);
        return lastError_;
    }
    std::vector<std::uint8_t> outBytes;
    core::R84FlashEcPatchResult diag;
    const int rc = patchRomBytesOffline(inBytes,
                                        overrideVerEdit_->text().toUtf8().toStdString(),
                                        overrideBrdSpin_->value(),
                                        dontUpdateCheck_->isChecked(),
                                        outBytes, &diag);
    if (rc != 0) {
        if (errorOut) *errorOut = QString::fromStdString(diag.detail);
        return rc;
    }
    if (!writeBinaryFile(outPath, outBytes, &ioErr)) {
        lastError_ = -EIO;
        if (errorOut) *errorOut = ioErr;
        setStatus(QStringLiteral("Failed to write patched EC copy: %1").arg(ioErr), true);
        return lastError_;
    }
    appendResultRow(QStringLiteral("patch-offline"), QStringLiteral("output_path"), outPath);
    return 0;
}

bool R9D05FlashEcPanel::loadOfflineCaptureJson(const QString &jsonText, QString *errorOut) {
    core::BoardPanelResult decoded;
    QString err;
    const bool ok = decodeS02bOfflineCapture(jsonText, decoded, &err);
    if (!ok) {
        lastError_ = (decoded.error != 0) ? decoded.error : -EINVAL;
        if (errorOut) *errorOut = err;
        setStatus(QStringLiteral("FlashEC capture rejected (%1): %2").arg(lastError_).arg(err), true);
        return false;
    }
    lastError_ = 0;
    clearResults();
    for (std::size_t i = 0; i < decoded.fields.size(); ++i) {
        appendResultRow(QString::fromStdString(decoded.action),
                        QString::fromStdString(decoded.fields[i].label),
                        QString::fromStdString(decoded.fields[i].display),
                        QString::fromStdString(decoded.fields[i].control));
    }
    setStatus(QStringLiteral("Loaded offline FlashEC capture (%1 fields).").arg(static_cast<int>(decoded.fields.size())), false);
    return true;
}

QString R9D05FlashEcPanel::exportResultsCsv() const {
    return r9ExportTableToCsv(resultsTable_);
}

QString R9D05FlashEcPanel::exportResultsJson() const {
    return r9ExportTableToJson(resultsTable_);
}

void R9D05FlashEcPanel::onStatusClicked() {
    (void)refreshPolicyStatus();
    setStatus(QStringLiteral("H01 policy status refreshed (live_hardware_flash_allowed=false)."), false);
}

void R9D05FlashEcPanel::onBrowseInputClicked() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) return;
    const QString p = QFileDialog::getOpenFileName(this, QStringLiteral("Select Input 128 KB EC ROM"));
    if (!p.isEmpty()) inputRomPathEdit_->setText(p);
}

void R9D05FlashEcPanel::onBrowseOutputClicked() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) return;
    const QString p = QFileDialog::getSaveFileName(this, QStringLiteral("Save Patched Offline EC Copy"));
    if (!p.isEmpty()) outputRomPathEdit_->setText(p);
}

void R9D05FlashEcPanel::onInspectClicked() {
    (void)inspectRomFile(inputRomPathEdit_->text());
}

void R9D05FlashEcPanel::onPatchOfflineClicked() {
    (void)patchRomFileOffline(inputRomPathEdit_->text(), outputRomPathEdit_->text());
}

void R9D05FlashEcPanel::onLoadCaptureClicked() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) return;
    const QString p = QFileDialog::getOpenFileName(this, QStringLiteral("Load FlashEC Capture JSON"),
                                                   QString(), QStringLiteral("JSON (*.json);;All (*)"));
    if (p.isEmpty()) return;
    QString text, err;
    if (!r9ReadBoundedUtf8File(p, text, core::BoardPanelCaptureMaxBytes, &err)) {
        lastError_ = -EIO;
        setStatus(QStringLiteral("Capture read failed: %1").arg(err), true);
        return;
    }
    (void)loadOfflineCaptureJson(text);
}

void R9D05FlashEcPanel::onExportJsonClicked() {
    QString err;
    if (r9SaveTextFileOrPrompt(this, QStringLiteral("Export FlashEC Results JSON"),
                               QStringLiteral("JSON (*.json)"), exportResultsJson(),
                               QString(), suppressDialogs_, &err)) {
        setStatus(QStringLiteral("Exported FlashEC table as JSON."), false);
    }
}

void R9D05FlashEcPanel::onExportCsvClicked() {
    QString err;
    if (r9SaveTextFileOrPrompt(this, QStringLiteral("Export FlashEC Results CSV"),
                               QStringLiteral("CSV (*.csv)"), exportResultsCsv(),
                               QString(), suppressDialogs_, &err)) {
        setStatus(QStringLiteral("Exported FlashEC table as CSV."), false);
    }
}

// ============================================================================
// Convenience Tab Mount Helper
// ============================================================================

void addR9D05Tabs(QTabWidget *tabs, const R9PanelLiveContext &ctx) {
    if (!tabs) return;
    tabs->addTab(new R9D05BoardEngPanel(ctx, tabs),
                 QStringLiteral("Engineering & Bus (D05)"));
    tabs->addTab(new R9D05FlashEcPanel(ctx, tabs),
                 QStringLiteral("Flash EC (Offline Only)"));
}

} } // namespace octool::gui
