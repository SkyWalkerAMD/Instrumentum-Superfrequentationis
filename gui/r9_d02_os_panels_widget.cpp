// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d02_os_panels_widget.h"

#include <QCheckBox>
#include <QCloseEvent>
#include <QColor>
#include <QComboBox>
#ifdef __linux__
#include <QDir>
#endif
#include <QFileDialog>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QLabel>
#include <QLineEdit>
#include <QMetaObject>
#include <QPlainTextEdit>
#include <QPointF>
#include <QPushButton>
#include <QSplitter>
#include <QTabWidget>
#include <QTextBrowser>
#include <QTimer>
#include <QVBoxLayout>
#include <QVector>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <string>
#include <vector>

namespace octool { namespace gui {

namespace {

bool readJsonObjectRoot(const QString &jsonText, QJsonObject &rootOut, QString *errorOut) {
    rootOut = QJsonObject();
    QJsonParseError parseErr;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonText.toUtf8(), &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        if (errorOut) {
            *errorOut = (parseErr.error != QJsonParseError::NoError)
                            ? parseErr.errorString()
                            : QStringLiteral("Expected top-level JSON object");
        }
        return false;
    }
    const QJsonObject top = doc.object();
    if (top.contains(QStringLiteral("inputs")) && top.value(QStringLiteral("inputs")).isObject()) {
        rootOut = top.value(QStringLiteral("inputs")).toObject();
    } else {
        rootOut = top;
    }
    return true;
}

bool jsonReadDouble(const QJsonObject &obj, const QString &key, double &out) {
    if (!obj.contains(key)) return false;
    const QJsonValue v = obj.value(key);
    if (!v.isDouble()) return false;
    const double d = v.toDouble();
    if (!std::isfinite(d)) return false;
    out = d;
    return true;
}

bool jsonReadUInt64(const QJsonObject &obj, const QString &key, std::uint64_t &out) {
    if (!obj.contains(key)) return false;
    const QJsonValue v = obj.value(key);
    if (v.isDouble()) {
        const double d = v.toDouble();
        if (!std::isfinite(d) || d < 0.0 || d >= std::ldexp(1.0, 64)) {
            return false;
        }
        out = static_cast<std::uint64_t>(d);
        return true;
    }
    if (v.isString()) {
        const QString s = v.toString().trimmed();
        if (s.isEmpty()) return false;
        bool ok = false;
        const int base = (s.startsWith(QStringLiteral("0x")) || s.startsWith(QStringLiteral("0X"))) ? 16 : 10;
        const qulonglong val = s.toULongLong(&ok, base);
        if (!ok) return false;
        out = static_cast<std::uint64_t>(val);
        return true;
    }
    return false;
}

bool jsonReadUInt32(const QJsonObject &obj, const QString &key, std::uint32_t &out) {
    std::uint64_t tmp = 0;
    if (!jsonReadUInt64(obj, key, tmp) || tmp > 0xFFFFFFFFULL) return false;
    out = static_cast<std::uint32_t>(tmp);
    return true;
}

QString promptOpenFileIfEmpty(QWidget *parent,
                              const QString &title,
                              const QString &filter,
                              const QString &directPath,
                              bool suppressDialogs,
                              QString *errorOut) {
    if (!directPath.isEmpty()) return directPath;
    if (r9DialogsSuppressed(suppressDialogs)) {
        if (errorOut) *errorOut = QStringLiteral("No input path provided while dialogs are suppressed");
        return QString();
    }
    const QString picked = QFileDialog::getOpenFileName(parent, title, QString(), filter);
    if (picked.isEmpty() && errorOut) {
        *errorOut = QStringLiteral("File selection cancelled");
    }
    return picked;
}

std::vector<std::string> splitUtf8Lines(const QString &text) {
    std::vector<std::string> lines;
    const std::string utf8 = text.toStdString();
    std::size_t start = 0;
    while (start <= utf8.size()) {
        std::size_t nl = utf8.find('\n', start);
        if (nl == std::string::npos) nl = utf8.size();
        std::size_t end = nl;
        if (end > start && utf8[end - 1u] == '\r') --end;
        if (end > start) {
            lines.push_back(utf8.substr(start, end - start));
        }
        if (nl >= utf8.size()) break;
        start = nl + 1u;
    }
    return lines;
}

bool parseSlewBytesText(const QString &rawText, std::vector<std::uint8_t> &bytesOut, QString *errorOut) {
    bytesOut.clear();
    const QString trimmed = rawText.trimmed();
    if (trimmed.isEmpty()) {
        if (errorOut) *errorOut = QStringLiteral("Empty slew-rate capture input");
        return false;
    }

    if (trimmed.startsWith(QLatin1Char('{'))) {
        QJsonObject obj;
        if (!readJsonObjectRoot(trimmed, obj, errorOut)) return false;
        if (!obj.contains(QStringLiteral("bytes")) || !obj.value(QStringLiteral("bytes")).isArray()) {
            if (errorOut) *errorOut = QStringLiteral("JSON capture missing 'bytes' array");
            return false;
        }
        const QJsonArray arr = obj.value(QStringLiteral("bytes")).toArray();
        bytesOut.reserve(static_cast<std::size_t>(arr.size()));
        for (int i = 0; i < arr.size(); ++i) {
            const QJsonValue item = arr.at(i);
            if (!item.isDouble()) {
                if (errorOut) *errorOut = QStringLiteral("Non-numeric element in 'bytes' array");
                return false;
            }
            const double d = item.toDouble();
            if (!std::isfinite(d) || d < 0.0 || d > 255.0) {
                if (errorOut) *errorOut = QStringLiteral("Byte value out of range [0..255]");
                return false;
            }
            bytesOut.push_back(static_cast<std::uint8_t>(d));
        }
        return !bytesOut.empty();
    }

    // Comma/whitespace/newline separated integer bytes (compatible with record.csv!)
    const std::string ascii = trimmed.toStdString();
    std::size_t i = 0;
    while (i < ascii.size()) {
        while (i < ascii.size() &&
               (ascii[i] == ',' || ascii[i] == ' ' || ascii[i] == '\t' ||
                ascii[i] == '\r' || ascii[i] == '\n' || ascii[i] == ';')) {
            ++i;
        }
        if (i >= ascii.size()) break;
        std::size_t j = i;
        while (j < ascii.size() &&
               ascii[j] != ',' && ascii[j] != ' ' && ascii[j] != '\t' &&
               ascii[j] != '\r' && ascii[j] != '\n' && ascii[j] != ';') {
            ++j;
        }
        const std::string tok = ascii.substr(i, j - i);
        char *ep = nullptr;
        errno = 0;
        const int base = (tok.size() > 2u && tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X')) ? 16 : 10;
        const unsigned long val = std::strtoul(tok.c_str(), &ep, base);
        if (errno != 0 || ep != tok.c_str() + tok.size() || val > 255ul) {
            if (errorOut) {
                *errorOut = QStringLiteral("Invalid byte token: %1").arg(QString::fromStdString(tok));
            }
            bytesOut.clear();
            return false;
        }
        bytesOut.push_back(static_cast<std::uint8_t>(val));
        i = j;
    }

    if (bytesOut.size() < 2u) {
        if (errorOut) *errorOut = QStringLiteral("Insufficient slew-rate bytes (< 2)");
        return false;
    }
    return true;
}

QString formatSlewCsv(const core::R8SerialSlewResult &res) {
    QString out = QStringLiteral("time_ns,raw_code\n");
    for (std::size_t i = 0; i < res.samples.size(); ++i) {
        out += QString::number(res.samples[i].timeNs, 'f', 1);
        out += QLatin1Char(',');
        out += QString::number(res.samples[i].rawCode, 'f', 0);
        out += QLatin1Char('\n');
    }
    return out;
}

#ifdef __linux__
QStringList scanLinuxSysfsTtyPorts() {
    QStringList out;
    QDir ttyDir(QStringLiteral("/sys/class/tty"));
    if (!ttyDir.exists()) return out;
    const QStringList entries = ttyDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (int i = 0; i < entries.size(); ++i) {
        const QString &name = entries.at(i);
        if (name.startsWith(QStringLiteral("ttyUSB")) ||
            name.startsWith(QStringLiteral("ttyACM")) ||
            name.startsWith(QStringLiteral("ttyS"))) {
            out.push_back(QStringLiteral("/dev/") + name);
        }
    }
    return out;
}
#endif

} // namespace

// ===========================================================================
// D02 Panel 1: R9D02ArcMonitorHost
// ===========================================================================
R9D02ArcMonitorHost::R9D02ArcMonitorHost(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      suppressDialogs_(r9DialogsSuppressed(ctx.suppressDialogs)),
      offlineLoaded_(false),
      openButton_(new QPushButton(QStringLiteral("Open"), this)),
      refreshButton_(new QPushButton(QStringLiteral("Refresh"), this)),
      closeButton_(new QPushButton(QStringLiteral("Close"), this)),
      autoPollCheck_(new QCheckBox(QStringLiteral("Auto-Poll (500ms)"), this)),
      loadOfflineButton_(new QPushButton(QStringLiteral("Load Offline Capture"), this)),
      exportButton_(new QPushButton(QStringLiteral("Export"), this)),
      statusBanner_(r9MakeStatusBanner(
          this,
          QStringLiteral("r9D02ArcStatusBanner"),
          QStringLiteral("ARC Monitor ready (Read-Only; lazy IGCL/DRM — click Open or Load Offline Capture)"))),
      inner_(new R8ArcMonitorWidget(ctx_.transports.igcl.get(), this)) {
    setObjectName(QStringLiteral("r9D02ArcMonitorPanel"));
    setWindowTitle(QStringLiteral("Intel ARC GPU Monitor"));

    openButton_->setObjectName(QStringLiteral("r9D02ArcOpenButton"));
    refreshButton_->setObjectName(QStringLiteral("r9D02ArcRefreshButton"));
    closeButton_->setObjectName(QStringLiteral("r9D02ArcCloseButton"));
    autoPollCheck_->setObjectName(QStringLiteral("r9D02ArcAutoPollCheck"));
    loadOfflineButton_->setObjectName(QStringLiteral("r9D02ArcLoadOfflineButton"));
    exportButton_->setObjectName(QStringLiteral("r9D02ArcExportButton"));

    autoPollCheck_->setChecked(false);
    inner_->setSuppressDialogs(suppressDialogs_);

    auto *root = new QVBoxLayout(this);
    auto *toolbar = new QHBoxLayout();
    toolbar->addWidget(openButton_);
    toolbar->addWidget(refreshButton_);
    toolbar->addWidget(closeButton_);
    toolbar->addWidget(autoPollCheck_);
    toolbar->addStretch(1);
    toolbar->addWidget(loadOfflineButton_);
    toolbar->addWidget(exportButton_);
    root->addLayout(toolbar);
    root->addWidget(statusBanner_);
    root->addWidget(inner_, 1);

    connect(openButton_, &QPushButton::clicked, this, &R9D02ArcMonitorHost::onOpenClicked);
    connect(refreshButton_, &QPushButton::clicked, this, &R9D02ArcMonitorHost::onRefreshClicked);
    connect(closeButton_, &QPushButton::clicked, this, &R9D02ArcMonitorHost::onCloseClicked);
    connect(autoPollCheck_, &QCheckBox::toggled, this, &R9D02ArcMonitorHost::onAutoPollToggled);
    connect(loadOfflineButton_, &QPushButton::clicked, this, &R9D02ArcMonitorHost::onLoadOfflineClicked);
    connect(exportButton_, &QPushButton::clicked, this, &R9D02ArcMonitorHost::onExportClicked);
}

R9D02ArcMonitorHost::~R9D02ArcMonitorHost() {
    // Destroy inner widget BEFORE ctx_.transports.igcl is released.
    if (inner_) {
        inner_->stopMonitor();
        delete inner_;
        inner_ = nullptr;
    }
}

void R9D02ArcMonitorHost::setSuppressDialogs(bool suppress) {
    suppressDialogs_ = suppress;
    if (inner_) inner_->setSuppressDialogs(r9DialogsSuppressed(suppress));
}

core::R8ArcOpenResult R9D02ArcMonitorHost::openLive() {
    offlineLoaded_ = false;
    lastOpen_ = inner_->openMonitor();
    if (lastOpen_.error != 0) {
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("ARC Monitor open failed (%1, ctl=0x%2): %3 [process exit avoided]")
                .arg(QString::fromStdString(lastOpen_.status))
                .arg(QString::number(lastOpen_.ctlResult, 16))
                .arg(QString::fromStdString(lastOpen_.dialogMessage)),
            true);
        return lastOpen_;
    }

    if (!autoPollCheck_->isChecked() && inner_->refreshTimer()->isActive()) {
        inner_->refreshTimer()->stop();
    }

    QStringList names;
    for (std::size_t i = 0; i < lastOpen_.graphicsAdapters.size(); ++i) {
        names.push_back(QString::fromStdString(lastOpen_.graphicsAdapters[i].name));
    }
    r9SetStatusBanner(
        statusBanner_,
        QStringLiteral("ARC Monitor open (%1 adapter(s): %2) [Read-Only]")
            .arg(static_cast<qulonglong>(lastOpen_.graphicsAdapters.size()))
            .arg(names.join(QStringLiteral(", "))),
        false);
    return lastOpen_;
}

core::R8ArcRefreshResult R9D02ArcMonitorHost::refreshOnce(std::int64_t nowNs) {
    if (nowNs < 0) {
        if (!wallClock_.isValid()) wallClock_.start();
        nowNs = static_cast<std::int64_t>(wallClock_.nsecsElapsed());
    }
    lastRefresh_ = inner_->pollOnce(nowNs);
    if (lastRefresh_.error != 0) {
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("ARC Monitor refresh failed (rc=%1) — click Open first or Load Offline Capture")
                .arg(lastRefresh_.error),
            true);
        return lastRefresh_;
    }
    offlineLoaded_ = false;
    r9SetStatusBanner(
        statusBanner_,
        QStringLiteral("ARC Monitor refreshed | GPU: %1 W | VRAM: %2 W | Temp: %3 C")
            .arg(QString::number(lastRefresh_.gpuPowerW, 'f', 2))
            .arg(QString::number(lastRefresh_.vramPowerW, 'f', 2))
            .arg(QString::number(lastRefresh_.snapshot.power.gpuTempC, 'f', 1)),
        false);
    return lastRefresh_;
}

void R9D02ArcMonitorHost::closeLive() {
    autoPollCheck_->blockSignals(true);
    autoPollCheck_->setChecked(false);
    autoPollCheck_->blockSignals(false);
    if (inner_) inner_->stopMonitor();
    r9SetStatusBanner(statusBanner_, QStringLiteral("ARC Monitor closed"), false);
}

bool R9D02ArcMonitorHost::loadOfflineCaptureJson(const QString &jsonText, QString *errorOut) {
    if (errorOut) errorOut->clear();
    QJsonObject obj;
    if (!readJsonObjectRoot(jsonText, obj, errorOut)) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Offline ARC capture parse error: %1")
                              .arg(errorOut ? *errorOut : QStringLiteral("invalid JSON")),
                          true);
        return false;
    }

    std::uint32_t ctlInitRc = 0;
    if (jsonReadUInt32(obj, QStringLiteral("ctl_init_result"), ctlInitRc) && ctlInitRc != 0u) {
        const QString st = (ctlInitRc == 0x40000026u)
                               ? QStringLiteral("igcl_load_error")
                               : QStringLiteral("no_device");
        const QString report =
            QStringLiteral("Offline ARC Capture: unavailable (%1, ctl=0x%2): No Device! (process_exit_avoided=true)")
                .arg(st)
                .arg(QString::number(ctlInitRc, 16));
        inner_->textBrowser()->setPlainText(report);
        offlineLoaded_ = true;
        r9SetStatusBanner(statusBanner_, report, true);
        return true;
    }

    double eGpu0 = 0.0;
    double eGpu1 = 0.0;
    double eVram0 = 0.0;
    double eVram1 = 0.0;
    std::uint64_t dtNsU = 0;
    const bool hasEnergy =
        jsonReadDouble(obj, QStringLiteral("gpu_energy_0_j"), eGpu0) &&
        jsonReadDouble(obj, QStringLiteral("gpu_energy_1_j"), eGpu1) &&
        jsonReadDouble(obj, QStringLiteral("vram_energy_0_j"), eVram0) &&
        jsonReadDouble(obj, QStringLiteral("vram_energy_1_j"), eVram1) &&
        jsonReadUInt64(obj, QStringLiteral("dt_ns"), dtNsU);

    if (!hasEnergy) {
        const QString msg = QStringLiteral(
            "Offline ARC capture missing energy delta keys (gpu_energy_0_j, gpu_energy_1_j, "
            "vram_energy_0_j, vram_energy_1_j, dt_ns)");
        if (errorOut) *errorOut = msg;
        r9SetStatusBanner(statusBanner_, msg, true);
        return false;
    }

    // Pure offline power calculation (ZERO live IGCL calls).
    core::R8ArcMonitorController offlineCalc(nullptr);
    (void)offlineCalc.computeGpuPowerW(eGpu0, 0);
    const double gpuW = offlineCalc.computeGpuPowerW(eGpu1, static_cast<std::int64_t>(dtNsU));
    (void)offlineCalc.computeVramPowerW(eVram0, 0);
    const double vramW = offlineCalc.computeVramPowerW(eVram1, static_cast<std::int64_t>(dtNsU));

    core::R8ArcTelemetrySnapshot snap;
    snap.power.valid = true;
    snap.power.gpuEnergyJ = eGpu1;
    snap.power.vramEnergyJ = eVram1;
    const bool hasGpuTemp = jsonReadDouble(obj, QStringLiteral("gpu_temp_c"), snap.power.gpuTempC);
    (void)jsonReadDouble(obj, QStringLiteral("vram_temp_c"), snap.power.vramTempC);
    (void)jsonReadDouble(obj, QStringLiteral("gpu_voltage_v"), snap.power.gpuVoltageV);
    (void)jsonReadDouble(obj, QStringLiteral("vram_voltage_v"), snap.power.vramVoltageV);
    const bool hasGpuFreq = jsonReadDouble(obj, QStringLiteral("gpu_freq_mhz"), snap.power.gpuFreqMhz);
    (void)jsonReadDouble(obj, QStringLiteral("vram_freq_mts"), snap.power.vramFreqMts);
    (void)jsonReadDouble(obj, QStringLiteral("vram_eff_freq_mts"), snap.power.vramEffFreqMts);
    (void)jsonReadDouble(obj, QStringLiteral("gpu_activity_pct"), snap.power.gpuActivityPct);
    (void)jsonReadDouble(obj, QStringLiteral("render_activity_pct"), snap.power.renderActivityPct);
    (void)jsonReadDouble(obj, QStringLiteral("media_activity_pct"), snap.power.mediaActivityPct);
    (void)jsonReadDouble(obj, QStringLiteral("fan_speed_rpm"), snap.power.fanSpeedRpm);

    if (hasGpuTemp) {
        snap.temperatures.push_back(core::R8ArcTempSensor("Gpu_TSTS", true, snap.power.gpuTempC));
    }
    if (hasGpuFreq && snap.power.gpuFreqMhz > 0.0) {
        snap.frequencies.push_back(core::R8ArcFrequencyDomain(
            "Gpu_Hand", true, snap.power.gpuFreqMhz, snap.power.gpuFreqMhz,
            0.0, 0.0, 0.0, 0.0, 0u));
    }

    lastRefresh_.error = 0;
    lastRefresh_.gpuPowerW = gpuW;
    lastRefresh_.vramPowerW = vramW;
    lastRefresh_.snapshot = snap;
    lastRefresh_.formattedText = core::R8ArcMonitorController::formatReport(snap, gpuW, vramW);

    inner_->textBrowser()->setPlainText(QString::fromStdString(lastRefresh_.formattedText));
    offlineLoaded_ = true;
    r9SetStatusBanner(
        statusBanner_,
        QStringLiteral("Offline ARC capture loaded | GPU: %1 W | VRAM: %2 W | Temp: %3 C")
            .arg(QString::number(gpuW, 'f', 2))
            .arg(QString::number(vramW, 'f', 2))
            .arg(QString::number(snap.power.gpuTempC, 'f', 1)),
        false);
    return true;
}

bool R9D02ArcMonitorHost::loadOfflineCaptureFile(const QString &directPath, QString *errorOut) {
    const QString path = promptOpenFileIfEmpty(
        this,
        QStringLiteral("Load Offline ARC Capture"),
        QStringLiteral("JSON Captures (*.json);;All Files (*)"),
        directPath,
        suppressDialogs_,
        errorOut);
    if (path.isEmpty()) return false;

    QString text;
    if (!r9ReadBoundedUtf8File(path, text, 4u * 1024u * 1024u, errorOut)) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Failed to read ARC capture: %1")
                              .arg(errorOut ? *errorOut : QStringLiteral("I/O error")),
                          true);
        return false;
    }
    return loadOfflineCaptureJson(text, errorOut);
}

bool R9D02ArcMonitorHost::exportReport(const QString &directPath, QString *errorOut) {
    const QString content = inner_->textBrowser()->toPlainText();
    if (content.isEmpty()) {
        if (errorOut) *errorOut = QStringLiteral("No ARC telemetry report available to export");
        r9SetStatusBanner(statusBanner_, QStringLiteral("Nothing to export — refresh or load capture first"), true);
        return false;
    }
    const bool ok = r9SaveTextFileOrPrompt(
        this,
        QStringLiteral("Export ARC Monitor Report"),
        QStringLiteral("Text Reports (*.txt);;All Files (*)"),
        content,
        directPath,
        suppressDialogs_,
        errorOut);
    if (ok) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("ARC Monitor report exported"), false);
    } else if (errorOut && !errorOut->isEmpty()) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("ARC export failed: %1").arg(*errorOut), true);
    }
    return ok;
}

void R9D02ArcMonitorHost::closeEvent(QCloseEvent *event) {
    closeLive();
    QWidget::closeEvent(event);
}

void R9D02ArcMonitorHost::onOpenClicked() { (void)openLive(); }
void R9D02ArcMonitorHost::onRefreshClicked() { (void)refreshOnce(-1); }
void R9D02ArcMonitorHost::onCloseClicked() { closeLive(); }

void R9D02ArcMonitorHost::onAutoPollToggled(bool checked) {
    if (!inner_) return;
    if (checked) {
        if (!inner_->controller().isOpen()) {
            autoPollCheck_->blockSignals(true);
            autoPollCheck_->setChecked(false);
            autoPollCheck_->blockSignals(false);
            r9SetStatusBanner(statusBanner_, QStringLiteral("Click Open before enabling Auto-Poll"), true);
            return;
        }
        inner_->refreshTimer()->start(500);
    } else {
        inner_->refreshTimer()->stop();
    }
}

void R9D02ArcMonitorHost::onLoadOfflineClicked() {
    QString err;
    (void)loadOfflineCaptureFile(QString(), &err);
}

void R9D02ArcMonitorHost::onExportClicked() {
    QString err;
    (void)exportReport(QString(), &err);
}

// ===========================================================================
// D02 Panel 2: R9D02CryoCoolerHost
// ===========================================================================
R9D02CryoCoolerHost::R9D02CryoCoolerHost(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      suppressDialogs_(r9DialogsSuppressed(ctx.suppressDialogs)),
      offlineLoaded_(false),
      portCombo_(new QComboBox(this)),
      scanPortsButton_(new QPushButton(QStringLiteral("Scan Ports"), this)),
      connectButton_(new QPushButton(QStringLiteral("Connect"), this)),
      disconnectButton_(new QPushButton(QStringLiteral("Disconnect"), this)),
      telemetryButton_(new QPushButton(QStringLiteral("Telemetry"), this)),
      heartbeatButton_(new QPushButton(QStringLiteral("Heartbeat"), this)),
      applyButton_(new QPushButton(QStringLiteral("Apply Settings..."), this)),
      resetButton_(new QPushButton(QStringLiteral("Reset Board..."), this)),
      loadOfflineButton_(new QPushButton(QStringLiteral("Load Offline Capture"), this)),
      exportButton_(new QPushButton(QStringLiteral("Export JSON"), this)),
      statusBanner_(r9MakeStatusBanner(
          this,
          QStringLiteral("r9D02CryoStatusBanner"),
          QStringLiteral("Cryo Cooler detached (lazy POSIX transport — scan ports, connect, or load offline capture)"))),
      inner_(new R8CryoCoolerWidget(ctx_.transports.cryo.get(),
                                    core::R8CryoCrcMode::SafeUnsigned,
                                    false,
                                    this)) {
    setObjectName(QStringLiteral("r9D02CryoCoolerPanel"));
    setWindowTitle(QStringLiteral("Intel Cryo Cooler Controller"));

    portCombo_->setObjectName(QStringLiteral("r9D02CryoPortCombo"));
    portCombo_->setEditable(true);
    portCombo_->setMinimumWidth(140);
    if (portCombo_->lineEdit()) {
        portCombo_->lineEdit()->setPlaceholderText(QStringLiteral("/dev/ttyACM0"));
    }

    scanPortsButton_->setObjectName(QStringLiteral("r9D02CryoScanPortsButton"));
    connectButton_->setObjectName(QStringLiteral("r9D02CryoConnectButton"));
    disconnectButton_->setObjectName(QStringLiteral("r9D02CryoDisconnectButton"));
    telemetryButton_->setObjectName(QStringLiteral("r9D02CryoTelemetryButton"));
    heartbeatButton_->setObjectName(QStringLiteral("r9D02CryoHeartbeatButton"));
    applyButton_->setObjectName(QStringLiteral("r9D02CryoApplyButton"));
    resetButton_->setObjectName(QStringLiteral("r9D02CryoResetButton"));
    loadOfflineButton_->setObjectName(QStringLiteral("r9D02CryoLoadOfflineButton"));
    exportButton_->setObjectName(QStringLiteral("r9D02CryoExportButton"));

    inner_->setSuppressDialogs(suppressDialogs_);

    // Intercept inner widget hardware write controls so ALL writes pass r9ConfirmHardwareWrite().
    QObject::disconnect(inner_->applyButton(), nullptr, inner_, nullptr);
    QObject::disconnect(inner_->enableCryoCheckBox(), nullptr, inner_, nullptr);
    connect(inner_->applyButton(), &QPushButton::clicked, this, &R9D02CryoCoolerHost::onApplyClicked);
    connect(inner_->enableCryoCheckBox(), &QCheckBox::toggled, this, &R9D02CryoCoolerHost::onEnableCryoToggled);

    auto *root = new QVBoxLayout(this);
    auto *row1 = new QHBoxLayout();
    row1->addWidget(new QLabel(QStringLiteral("Port:"), this));
    row1->addWidget(portCombo_);
    row1->addWidget(scanPortsButton_);
    row1->addWidget(connectButton_);
    row1->addWidget(disconnectButton_);
    row1->addWidget(telemetryButton_);
    row1->addWidget(heartbeatButton_);
    row1->addStretch(1);

    auto *row2 = new QHBoxLayout();
    row2->addWidget(applyButton_);
    row2->addWidget(resetButton_);
    row2->addStretch(1);
    row2->addWidget(loadOfflineButton_);
    row2->addWidget(exportButton_);

    root->addLayout(row1);
    root->addLayout(row2);
    root->addWidget(statusBanner_);
    root->addWidget(inner_, 1);

    connect(scanPortsButton_, &QPushButton::clicked, this, &R9D02CryoCoolerHost::onScanPortsClicked);
    connect(connectButton_, &QPushButton::clicked, this, &R9D02CryoCoolerHost::onConnectClicked);
    connect(disconnectButton_, &QPushButton::clicked, this, &R9D02CryoCoolerHost::onDisconnectClicked);
    connect(telemetryButton_, &QPushButton::clicked, this, &R9D02CryoCoolerHost::onTelemetryClicked);
    connect(heartbeatButton_, &QPushButton::clicked, this, &R9D02CryoCoolerHost::onHeartbeatClicked);
    connect(applyButton_, &QPushButton::clicked, this, &R9D02CryoCoolerHost::onApplyClicked);
    connect(resetButton_, &QPushButton::clicked, this, &R9D02CryoCoolerHost::onResetClicked);
    connect(loadOfflineButton_, &QPushButton::clicked, this, &R9D02CryoCoolerHost::onLoadOfflineClicked);
    connect(exportButton_, &QPushButton::clicked, this, &R9D02CryoCoolerHost::onExportClicked);

    updateToolbarState();
}

R9D02CryoCoolerHost::~R9D02CryoCoolerHost() {
    // Destroy inner widget BEFORE ctx_.transports.cryo is released.
    if (inner_) {
        inner_->disconnectPort();
        delete inner_;
        inner_ = nullptr;
    }
}

void R9D02CryoCoolerHost::setSuppressDialogs(bool suppress) {
    suppressDialogs_ = suppress;
    if (inner_) inner_->setSuppressDialogs(r9DialogsSuppressed(suppress));
}

QStringList R9D02CryoCoolerHost::scanPorts() {
    QStringList found;
    if (ctx_.transports.serial) {
        const std::vector<std::string> ports = ctx_.transports.serial->enumeratePorts();
        for (std::size_t i = 0; i < ports.size(); ++i) {
            found.push_back(QString::fromStdString(ports[i]));
        }
    }
#ifdef __linux__
    else {
        found = scanLinuxSysfsTtyPorts();
    }
#endif

    const QString prev = portCombo_->currentText();
    portCombo_->clear();
    for (int i = 0; i < found.size(); ++i) {
        portCombo_->addItem(found.at(i));
    }
    if (!found.isEmpty()) {
        if (!prev.isEmpty() && found.contains(prev)) {
            portCombo_->setCurrentText(prev);
        } else {
            portCombo_->setCurrentIndex(0);
        }
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Found %1 candidate serial port(s)").arg(found.size()),
                          false);
    } else {
        if (!prev.isEmpty()) portCombo_->setEditText(prev);
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("No serial ports found — enter a device path manually or load offline capture"),
                          false);
    }
    return found;
}

int R9D02CryoCoolerHost::connectPort(const QString &port) {
    const QString trimmed = port.trimmed();
    if (trimmed.isEmpty()) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Enter or scan a Cryo Cooler port before connecting"), true);
        return -EINVAL;
    }
    portCombo_->setEditText(trimmed);
    const int rc = inner_->connectPort(trimmed);
    offlineLoaded_ = false;
    if (rc == 0) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Connected to Cryo Cooler on %1").arg(trimmed), false);
    } else {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Cryo Cooler connect failed on %1 (rc=%2)").arg(trimmed).arg(rc),
                          true);
    }
    updateToolbarState();
    return rc;
}

void R9D02CryoCoolerHost::disconnectPort() {
    if (inner_) {
        inner_->disconnectPort();
    }
    r9SetStatusBanner(statusBanner_, QStringLiteral("Cryo Cooler disconnected"), false);
    updateToolbarState();
}

int R9D02CryoCoolerHost::pollTelemetry() {
    const int rc = inner_->pollTelemetryOnce();
    if (rc == 0) {
        offlineLoaded_ = false;
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("Cryo telemetry refreshed | FW %1 | TEC %2 C | %3 V / %4 A")
                .arg(inner_->telemetryValueLabel(1)->text())
                .arg(inner_->telemetryValueLabel(2)->text())
                .arg(inner_->telemetryValueLabel(6)->text())
                .arg(inner_->telemetryValueLabel(7)->text()),
            false);
    } else {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Cryo telemetry poll failed (rc=%1)").arg(rc), true);
    }
    return rc;
}

int R9D02CryoCoolerHost::pollHeartbeat() {
    const int rc = inner_->pollHeartbeatOnce();
    if (rc == 0) {
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("Cryo heartbeat refreshed | Init=%1 | PSU=%2 | PID=%3")
                .arg(inner_->heartbeatValueLabel(0)->text())
                .arg(inner_->heartbeatValueLabel(1)->text())
                .arg(inner_->heartbeatValueLabel(12)->text()),
            false);
    } else {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Cryo heartbeat poll failed (rc=%1)").arg(rc), true);
    }
    return rc;
}

int R9D02CryoCoolerHost::applySettingsWithConfirm() {
    if (!inner_->controller().isConnected()) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Cryo Cooler not connected — cannot apply"), true);
        return -ENODEV;
    }

    const bool unregulated = inner_->unregulatedCheckBox()->isChecked();
    QString confirmDetails;
    if (unregulated) {
        confirmDetails = QStringLiteral(
            "Write Cryo Cooler UNREGULATED preset (9 frames: PowerLevel=255, Setpoint=-30C, TargetCPU=-50C) "
            "to the connected hardware?");
    } else {
        bool ok0 = false, ok1 = false, ok2 = false, ok3 = false, ok4 = false, ok5 = false, ok6 = false;
        core::R8CryoSettings s;
        s.powerLevel = inner_->settingLineEdit(0)->text().toUInt(&ok0);
        s.setpointOffset = inner_->settingLineEdit(1)->text().toFloat(&ok1);
        s.pCoef = inner_->settingLineEdit(2)->text().toFloat(&ok2);
        s.iCoef = inner_->settingLineEdit(3)->text().toFloat(&ok3);
        s.dCoef = inner_->settingLineEdit(4)->text().toFloat(&ok4);
        s.targetCpuTemp = inner_->settingLineEdit(5)->text().toFloat(&ok5);
        s.thermistorCoef = inner_->settingLineEdit(6)->text().toFloat(&ok6);
        s.lowPowerMode = static_cast<std::uint32_t>(inner_->lowPowerCombo()->currentIndex() > 0 ? 1 : 0);
        s.tempSensorMode = static_cast<std::uint32_t>(inner_->tempSensorCombo()->currentIndex() > 0 ? 1 : 0);

        if (!ok0 || !ok1 || !ok2 || !ok3 || !ok4 || !ok5 || !ok6) {
            r9SetStatusBanner(statusBanner_, QStringLiteral("Invalid numeric Cryo Cooler setting"), true);
            return -EINVAL;
        }
        std::string why;
        const int vrc = core::R8CryoCoolerController::validateSettings(s, why);
        if (vrc != 0) {
            r9SetStatusBanner(statusBanner_,
                              QStringLiteral("Cryo setting rejected: %1").arg(QString::fromStdString(why)),
                              true);
            return vrc;
        }
        confirmDetails = QStringLiteral(
            "Write Cryo Cooler settings (Power=%1, Offset=%2, PID=%3/%4/%5, TargetCPU=%6 C, "
            "LowPower=%7, Sensor=%8) to hardware?")
                             .arg(s.powerLevel)
                             .arg(QString::number(s.setpointOffset, 'f', 3))
                             .arg(QString::number(s.pCoef, 'f', 3))
                             .arg(QString::number(s.iCoef, 'f', 3))
                             .arg(QString::number(s.dCoef, 'f', 3))
                             .arg(QString::number(s.targetCpuTemp, 'f', 3))
                             .arg(inner_->lowPowerCombo()->currentText())
                             .arg(inner_->tempSensorCombo()->currentText());
    }

    if (!r9ConfirmHardwareWrite(this,
                                QStringLiteral("Confirm Cryo Cooler Apply"),
                                confirmDetails,
                                suppressDialogs_,
                                true,
                                confirmHook_)) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Cryo Cooler apply cancelled — zero frames written"), false);
        return -ECANCELED;
    }

    const bool prevSuppress = suppressDialogs_;
    inner_->setSuppressDialogs(true);
    const bool invoked = QMetaObject::invokeMethod(inner_, "onApplyClicked", Qt::DirectConnection);
    inner_->setSuppressDialogs(r9DialogsSuppressed(prevSuppress));
    if (!invoked) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Internal error: failed to invoke Cryo apply slot"), true);
        return -EIO;
    }

    const QString innerStatus = inner_->statusLabel()->text();
    const bool failed = innerStatus.contains(QStringLiteral("failed"), Qt::CaseInsensitive) ||
                        innerStatus.contains(QStringLiteral("error"), Qt::CaseInsensitive) ||
                        innerStatus.contains(QStringLiteral("Invalid"), Qt::CaseInsensitive);
    r9SetStatusBanner(statusBanner_, innerStatus, failed);
    return failed ? -EIO : 0;
}

int R9D02CryoCoolerHost::resetBoardWithConfirm() {
    if (!inner_ || !inner_->controller().isConnected() || !ctx_.transports.cryo) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Cryo Cooler not connected — cannot reset board"), true);
        return -ENODEV;
    }

    if (!r9ConfirmHardwareWrite(
            this,
            QStringLiteral("Confirm Cryo Cooler Board Reset"),
            QStringLiteral("Send ResetBoard (opcode 0x1E, payload 1) to the connected Cryo Cooler controller?"),
            suppressDialogs_,
            true,
            confirmHook_)) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Cryo Cooler reset cancelled — zero frames written"), false);
        return -ECANCELED;
    }

    const core::R8CryoCrcMode crcMode = inner_->controller().crcMode();
    const bool verifyRxCrc = inner_->controller().verifyRxCrc();
    const std::uint8_t cmdByte = static_cast<std::uint8_t>(core::R8CryoCmd::ResetBoard);
    std::uint8_t tx[8] = {0};
    std::uint8_t rx[8] = {0};
    core::r8CryoEncodeFrame(cmdByte, 1u, tx, crcMode);
    int rc = ctx_.transports.cryo->exchangeFrame(tx, rx);
    if (rc == 0) {
        std::uint32_t rxPayload = 0;
        rc = core::r8CryoDecodeReply(cmdByte, rx, rxPayload, verifyRxCrc, crcMode);
    }

    if (rc == 0) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Cryo Cooler ResetBoard (0x1E) acknowledged"), false);
    } else {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Cryo Cooler ResetBoard failed (rc=%1)").arg(rc), true);
    }
    return rc;
}

void R9D02CryoCoolerHost::populateOfflineTelemetryUi(const core::R8CryoTelemetry &t) {
    inner_->telemetryValueLabel(0)->setText(QString::number(t.hwVersion));
    inner_->telemetryValueLabel(1)->setText(QString::fromStdString(t.fwVersion));
    inner_->telemetryValueLabel(2)->setText(QString::number(t.tecTempC, 'f', 2));
    inner_->telemetryValueLabel(3)->setText(QString::number(t.pcbTempC, 'f', 2));
    inner_->telemetryValueLabel(4)->setText(QString::number(t.humidityPct, 'f', 2));
    inner_->telemetryValueLabel(5)->setText(QString::number(t.dewPointTempC, 'f', 2));
    inner_->telemetryValueLabel(6)->setText(QString::number(t.tecVoltageV, 'f', 3));
    inner_->telemetryValueLabel(7)->setText(QString::number(t.tecCurrentA, 'f', 3));
    inner_->telemetryValueLabel(8)->setText(QString::number(t.thermistorCoef, 'f', 3));
    inner_->telemetryValueLabel(9)->setText(QString::number(t.powerLevel));
    inner_->telemetryValueLabel(10)->setText(t.lowPowerMode ? QStringLiteral("Enabled") : QStringLiteral("Disabled"));
    inner_->telemetryValueLabel(11)->setText(t.tempSensorMode ? QStringLiteral("Thermistor") : QStringLiteral("Digital"));
    inner_->telemetryValueLabel(12)->setText(QString::number(t.pidPointOffset, 'f', 3));
    inner_->telemetryValueLabel(13)->setText(QString::number(t.pCoef, 'f', 3));
    inner_->telemetryValueLabel(14)->setText(QString::number(t.iCoef, 'f', 3));
    inner_->telemetryValueLabel(15)->setText(QString::number(t.dCoef, 'f', 3));

    for (std::size_t i = 0; i < 18u; ++i) {
        inner_->heartbeatValueLabel(i)->setText(
            t.heartbeatFlags[i] ? QStringLiteral("true") : QStringLiteral("false"));
    }
}

bool R9D02CryoCoolerHost::loadOfflineCaptureJson(const QString &jsonText, QString *errorOut) {
    if (errorOut) errorOut->clear();
    QJsonObject obj;
    if (!readJsonObjectRoot(jsonText, obj, errorOut)) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Offline Cryo capture parse error: %1")
                              .arg(errorOut ? *errorOut : QStringLiteral("invalid JSON")),
                          true);
        return false;
    }

    if (obj.contains(QStringLiteral("connected")) &&
        obj.value(QStringLiteral("connected")).isBool() &&
        !obj.value(QStringLiteral("connected")).toBool()) {
        offlineLoaded_ = true;
        r9SetStatusBanner(statusBanner_, QStringLiteral("Offline Cryo capture: Device not connected"), false);
        return true;
    }

    std::uint32_t hbBits = 0;
    std::uint32_t vRaw = 0;
    std::uint32_t aRaw = 0;
    std::uint32_t fwRaw = 0;
    const bool hasCoreFields =
        jsonReadUInt32(obj, QStringLiteral("heartbeat_bits"), hbBits) &&
        jsonReadUInt32(obj, QStringLiteral("tec_voltage_raw"), vRaw) &&
        jsonReadUInt32(obj, QStringLiteral("tec_current_raw"), aRaw) &&
        jsonReadUInt32(obj, QStringLiteral("fw_version_raw"), fwRaw);

    if (!hasCoreFields) {
        const QString msg = QStringLiteral(
            "Offline Cryo capture missing required keys (heartbeat_bits, tec_voltage_raw, "
            "tec_current_raw, fw_version_raw)");
        if (errorOut) *errorOut = msg;
        r9SetStatusBanner(statusBanner_, msg, true);
        return false;
    }

    core::R8CryoTelemetry t;
    t.heartbeatBits = hbBits;
    t.heartbeatFlags = core::r8CryoDecodeHeartbeatFlags(hbBits);
    t.lowPowerMode = t.heartbeatFlags[16] ? 1u : 0u;
    t.tempSensorMode = t.heartbeatFlags[17] ? 1u : 0u;
    t.fwVersion = core::r8CryoFormatFwVersion(fwRaw);
    t.tecVoltageV = core::r8CryoDecodeTecVoltage(vRaw);
    t.tecCurrentA = core::r8CryoDecodeTecCurrent(aRaw);

    std::uint32_t u32 = 0;
    double dbl = 0.0;
    if (jsonReadUInt32(obj, QStringLiteral("hw_version"), u32)) t.hwVersion = u32;
    if (jsonReadUInt32(obj, QStringLiteral("power_level"), u32)) t.powerLevel = u32 & 0xFFu;
    if (jsonReadDouble(obj, QStringLiteral("tec_temp_c"), dbl)) t.tecTempC = static_cast<float>(dbl);
    if (jsonReadDouble(obj, QStringLiteral("pcb_temp_c"), dbl)) t.pcbTempC = static_cast<float>(dbl);
    if (jsonReadDouble(obj, QStringLiteral("humidity_pct"), dbl)) t.humidityPct = static_cast<float>(dbl);
    if (jsonReadDouble(obj, QStringLiteral("dew_point_temp_c"), dbl)) t.dewPointTempC = static_cast<float>(dbl);
    if (jsonReadDouble(obj, QStringLiteral("thermistor_coef"), dbl)) t.thermistorCoef = static_cast<float>(dbl);
    if (jsonReadDouble(obj, QStringLiteral("pid_point_offset"), dbl)) t.pidPointOffset = static_cast<float>(dbl);
    if (jsonReadDouble(obj, QStringLiteral("p_coef"), dbl)) t.pCoef = static_cast<float>(dbl);
    if (jsonReadDouble(obj, QStringLiteral("i_coef"), dbl)) t.iCoef = static_cast<float>(dbl);
    if (jsonReadDouble(obj, QStringLiteral("d_coef"), dbl)) t.dCoef = static_cast<float>(dbl);

    populateOfflineTelemetryUi(t);
    offlineLoaded_ = true;
    r9SetStatusBanner(
        statusBanner_,
        QStringLiteral("Offline Cryo capture loaded | FW %1 | %2 V / %3 A")
            .arg(QString::fromStdString(t.fwVersion))
            .arg(QString::number(t.tecVoltageV, 'f', 3))
            .arg(QString::number(t.tecCurrentA, 'f', 3)),
        false);
    return true;
}

bool R9D02CryoCoolerHost::loadOfflineCaptureFile(const QString &directPath, QString *errorOut) {
    const QString path = promptOpenFileIfEmpty(
        this,
        QStringLiteral("Load Offline Cryo Capture"),
        QStringLiteral("JSON Captures (*.json);;All Files (*)"),
        directPath,
        suppressDialogs_,
        errorOut);
    if (path.isEmpty()) return false;

    QString text;
    if (!r9ReadBoundedUtf8File(path, text, 4u * 1024u * 1024u, errorOut)) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Failed to read Cryo capture: %1")
                              .arg(errorOut ? *errorOut : QStringLiteral("I/O error")),
                          true);
        return false;
    }
    return loadOfflineCaptureJson(text, errorOut);
}

bool R9D02CryoCoolerHost::exportTelemetryJson(const QString &directPath, QString *errorOut) {
    QJsonObject root;
    root.insert(QStringLiteral("panel"), QStringLiteral("r9D02CryoCoolerPanel"));
    root.insert(QStringLiteral("connected"), inner_->controller().isConnected());
    root.insert(QStringLiteral("offline_loaded"), offlineLoaded_);

    QJsonObject telObj;
    const auto &telNames = core::r8CryoTelemetryFieldNames();
    for (std::size_t i = 0; i < 16u; ++i) {
        telObj.insert(QString::fromLatin1(telNames[i]), inner_->telemetryValueLabel(i)->text());
    }
    root.insert(QStringLiteral("telemetry"), telObj);

    QJsonObject hbObj;
    const auto &hbNames = core::r8CryoHeartbeatFlagNames();
    for (std::size_t i = 0; i < 18u; ++i) {
        hbObj.insert(QString::fromLatin1(hbNames[i]),
                     inner_->heartbeatValueLabel(i)->text() == QStringLiteral("true"));
    }
    root.insert(QStringLiteral("heartbeat"), hbObj);

    const QString json = QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented));
    const bool ok = r9SaveTextFileOrPrompt(
        this,
        QStringLiteral("Export Cryo Telemetry JSON"),
        QStringLiteral("JSON Files (*.json);;All Files (*)"),
        json,
        directPath,
        suppressDialogs_,
        errorOut);
    if (ok) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Cryo Cooler telemetry exported"), false);
    } else if (errorOut && !errorOut->isEmpty()) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Cryo export failed: %1").arg(*errorOut), true);
    }
    return ok;
}

void R9D02CryoCoolerHost::updateToolbarState() {
    const bool connected = inner_ && inner_->controller().isConnected();
    disconnectButton_->setEnabled(connected);
    telemetryButton_->setEnabled(connected);
    heartbeatButton_->setEnabled(connected);
    applyButton_->setEnabled(connected);
    resetButton_->setEnabled(connected);
}

void R9D02CryoCoolerHost::closeEvent(QCloseEvent *event) {
    disconnectPort();
    QWidget::closeEvent(event);
}

void R9D02CryoCoolerHost::onScanPortsClicked() { (void)scanPorts(); }
void R9D02CryoCoolerHost::onConnectClicked() { (void)connectPort(portCombo_->currentText()); }
void R9D02CryoCoolerHost::onDisconnectClicked() { disconnectPort(); }
void R9D02CryoCoolerHost::onTelemetryClicked() { (void)pollTelemetry(); }
void R9D02CryoCoolerHost::onHeartbeatClicked() { (void)pollHeartbeat(); }
void R9D02CryoCoolerHost::onApplyClicked() { (void)applySettingsWithConfirm(); }
void R9D02CryoCoolerHost::onResetClicked() { (void)resetBoardWithConfirm(); }

void R9D02CryoCoolerHost::onEnableCryoToggled(bool checked) {
    if (!inner_->controller().isConnected()) {
        inner_->enableCryoCheckBox()->blockSignals(true);
        inner_->enableCryoCheckBox()->setChecked(false);
        inner_->enableCryoCheckBox()->blockSignals(false);
        return;
    }
    const QString msg = checked
                            ? QStringLiteral("Enable Cryo Cooler PID (writes P=100, I=1, D=0 to controller)?")
                            : QStringLiteral("Disable Cryo Cooler PID (writes P=0, I=0, D=0 to controller)?");
    if (!r9ConfirmHardwareWrite(this,
                                QStringLiteral("Confirm Cryo PID State Write"),
                                msg,
                                suppressDialogs_,
                                true,
                                confirmHook_)) {
        inner_->enableCryoCheckBox()->blockSignals(true);
        inner_->enableCryoCheckBox()->setChecked(!checked);
        inner_->enableCryoCheckBox()->blockSignals(false);
        r9SetStatusBanner(statusBanner_, QStringLiteral("Cryo PID toggle cancelled — zero frames written"), false);
        return;
    }
    const bool invoked = QMetaObject::invokeMethod(inner_, "onEnableCryoToggled", Qt::DirectConnection, Q_ARG(bool, checked));
    if (!invoked || inner_->controller().cryoEnabled() != checked) {
        inner_->enableCryoCheckBox()->blockSignals(true);
        inner_->enableCryoCheckBox()->setChecked(inner_->controller().cryoEnabled());
        inner_->enableCryoCheckBox()->blockSignals(false);
        r9SetStatusBanner(statusBanner_,
                          invoked ? QStringLiteral("Cryo Cooler PID state write failed")
                                  : QStringLiteral("Internal error: failed to invoke Cryo PID toggle slot"),
                          true);
        return;
    }
    r9SetStatusBanner(statusBanner_,
                      checked ? QStringLiteral("Cryo Cooler PID enabled") : QStringLiteral("Cryo Cooler PID disabled"),
                      false);
}

void R9D02CryoCoolerHost::onLoadOfflineClicked() {
    QString err;
    (void)loadOfflineCaptureFile(QString(), &err);
}

void R9D02CryoCoolerHost::onExportClicked() {
    QString err;
    (void)exportTelemetryJson(QString(), &err);
}

// ===========================================================================
// D02 Panel 3: R9D02SerialMonitorHost
// ===========================================================================
R9D02SerialMonitorHost::R9D02SerialMonitorHost(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      suppressDialogs_(r9DialogsSuppressed(ctx.suppressDialogs)),
      scanPortsButton_(new QPushButton(QStringLiteral("Scan / Open Ports"), this)),
      pollRxButton_(new QPushButton(QStringLiteral("Poll RX"), this)),
      sendButton_(new QPushButton(QStringLiteral("Send..."), this)),
      recordButton_(new QPushButton(QStringLiteral("Record"), this)),
      loadSviButton_(new QPushButton(QStringLiteral("Load SVI CSV"), this)),
      slewRateButton_(new QPushButton(QStringLiteral("Slew Rate"), this)),
      loadSlewButton_(new QPushButton(QStringLiteral("Load Offline Slew"), this)),
      exportButton_(new QPushButton(QStringLiteral("Export"), this)),
      statusBanner_(r9MakeStatusBanner(
          this,
          QStringLiteral("r9D02SerialStatusBanner"),
          QStringLiteral("Serial Monitor ready (lazy POSIX transport — scan ports or load offline SVI/Slew capture)"))),
      inner_(new R8SerialMonWidget(ctx_.transports.serial.get(), this)),
      slewCurveWidget_(new R9SimpleCurveWidget(this)) {
    setObjectName(QStringLiteral("r9D02SerialMonitorPanel"));
    setWindowTitle(QStringLiteral("Serial Monitor, SVI Decoder & Slew Rate"));

    scanPortsButton_->setObjectName(QStringLiteral("r9D02SerialScanPortsButton"));
    pollRxButton_->setObjectName(QStringLiteral("r9D02SerialPollRxButton"));
    sendButton_->setObjectName(QStringLiteral("r9D02SerialSendButton"));
    recordButton_->setObjectName(QStringLiteral("r9D02SerialRecordButton"));
    loadSviButton_->setObjectName(QStringLiteral("r9D02SerialLoadSviButton"));
    slewRateButton_->setObjectName(QStringLiteral("r9D02SerialSlewRateButton"));
    loadSlewButton_->setObjectName(QStringLiteral("r9D02SerialLoadSlewButton"));
    exportButton_->setObjectName(QStringLiteral("r9D02SerialExportButton"));

    slewCurveWidget_->setObjectName(QStringLiteral("r9D02SerialSlewCurve"));
    slewCurveWidget_->setTitle(QStringLiteral("Slew Rate"));
    slewCurveWidget_->setAxisLabels(QStringLiteral("Time in ns"), QStringLiteral("Voltage (Raw LE16)"));
    slewCurveWidget_->setMinimumHeight(180);

    inner_->setSuppressDialogs(suppressDialogs_);

    // Intercept inner Send button (enforce r9ConfirmHardwareWrite) & Apply button (sync Slew plot).
    QObject::disconnect(inner_->sendButton(), nullptr, inner_, nullptr);
    QObject::disconnect(inner_->applyButton(), nullptr, inner_, nullptr);
    connect(inner_->sendButton(), &QPushButton::clicked, this, &R9D02SerialMonitorHost::onSendClicked);
    connect(inner_->applyButton(), &QPushButton::clicked, this, &R9D02SerialMonitorHost::onInnerApplyClicked);

    auto *root = new QVBoxLayout(this);
    auto *toolbar = new QHBoxLayout();
    toolbar->addWidget(scanPortsButton_);
    toolbar->addWidget(pollRxButton_);
    toolbar->addWidget(sendButton_);
    toolbar->addWidget(recordButton_);
    toolbar->addWidget(slewRateButton_);
    toolbar->addStretch(1);
    toolbar->addWidget(loadSviButton_);
    toolbar->addWidget(loadSlewButton_);
    toolbar->addWidget(exportButton_);

    auto *splitter = new QSplitter(Qt::Vertical, this);
    splitter->addWidget(inner_);
    splitter->addWidget(slewCurveWidget_);
    splitter->setStretchFactor(0, 3);
    splitter->setStretchFactor(1, 1);

    root->addLayout(toolbar);
    root->addWidget(statusBanner_);
    root->addWidget(splitter, 1);

    connect(scanPortsButton_, &QPushButton::clicked, this, &R9D02SerialMonitorHost::onScanPortsClicked);
    connect(pollRxButton_, &QPushButton::clicked, this, &R9D02SerialMonitorHost::onPollRxClicked);
    connect(sendButton_, &QPushButton::clicked, this, &R9D02SerialMonitorHost::onSendClicked);
    connect(recordButton_, &QPushButton::clicked, this, &R9D02SerialMonitorHost::onRecordClicked);
    connect(loadSviButton_, &QPushButton::clicked, this, &R9D02SerialMonitorHost::onLoadSviClicked);
    connect(slewRateButton_, &QPushButton::clicked, this, &R9D02SerialMonitorHost::onSlewRateClicked);
    connect(loadSlewButton_, &QPushButton::clicked, this, &R9D02SerialMonitorHost::onLoadSlewClicked);
    connect(exportButton_, &QPushButton::clicked, this, &R9D02SerialMonitorHost::onExportClicked);
}

R9D02SerialMonitorHost::~R9D02SerialMonitorHost() {
    // Destroy inner widget BEFORE ctx_.transports.serial is released.
    if (inner_) {
        if (inner_->rxTimer()) inner_->rxTimer()->stop();
        if (inner_->browseTimer()) inner_->browseTimer()->stop();
        delete inner_;
        inner_ = nullptr;
    }
}

void R9D02SerialMonitorHost::setSuppressDialogs(bool suppress) {
    suppressDialogs_ = suppress;
    if (inner_) inner_->setSuppressDialogs(r9DialogsSuppressed(suppress));
}

int R9D02SerialMonitorHost::scanAndOpenPorts() {
    const int rc = inner_->initializeMonitor();
    const std::size_t nPorts = inner_->controller().availablePorts().size();
    if (rc != 0) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Serial port open failed (rc=%1)").arg(rc), true);
        return rc;
    }
    if (nPorts == 0u) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("No serial ports found (active port = 0xFF)"), false);
    } else {
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("Found %1 serial port(s); opened %2")
                .arg(static_cast<qulonglong>(nPorts))
                .arg(QString::fromStdString(inner_->controller().availablePorts()[0])),
            false);
    }
    return rc;
}

void R9D02SerialMonitorHost::pollReceiveOnce() {
    inner_->pollReceiveOnce();
    lastExportContent_ = inner_->textBrowser()->toPlainText();
    r9SetStatusBanner(
        statusBanner_,
        QStringLiteral("Serial RX polled (%1 byte(s) in log)")
            .arg(static_cast<qulonglong>(inner_->controller().logText().size())),
        false);
}

int R9D02SerialMonitorHost::sendWithConfirm(const QString &overrideData) {
    if (!overrideData.isEmpty()) {
        inner_->dataEdit()->setText(overrideData);
    }
    const QString dataText = inner_->dataEdit()->text();
    if (!ctx_.transports.serial || inner_->controller().activePortIndex() == 0xFFu) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("No serial port open — scan/open ports before sending"), true);
        return -ENODEV;
    }
    if (inner_->controller().isPaused()) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Serial monitor is paused — uncheck Pause to send"), true);
        return -ENODEV;
    }
    if (dataText.isEmpty()) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("No transmit data entered"), false);
        return 0;
    }

    const QString portLabel = inner_->portCombo()->currentText();
    const QString details = QStringLiteral("Transmit %1 byte(s) over serial port %2?\nData: %3")
                                .arg(dataText.toUtf8().size())
                                .arg(portLabel.isEmpty() ? QStringLiteral("(active)") : portLabel)
                                .arg(dataText);
    if (!r9ConfirmHardwareWrite(this,
                                QStringLiteral("Confirm Serial Transmit"),
                                details,
                                suppressDialogs_,
                                true,
                                confirmHook_)) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Serial transmit cancelled — zero bytes sent"), false);
        return -ECANCELED;
    }

    const std::string payload = dataText.toStdString();
    const int rc = ctx_.transports.serial->writeBytes(
        reinterpret_cast<const std::uint8_t *>(payload.data()),
        payload.size());
    if (rc == 0) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Transmitted %1 byte(s) to %2")
                              .arg(static_cast<qulonglong>(payload.size()))
                              .arg(portLabel.isEmpty() ? QStringLiteral("serial port") : portLabel),
                          false);
    } else {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Serial transmit failed (rc=%1)").arg(rc), true);
    }
    return rc;
}

int R9D02SerialMonitorHost::runRecordCapture() {
    inner_->modeCombo()->setCurrentIndex(static_cast<int>(core::R8SerialApplyMode::Record));
    const bool prevSuppress = suppressDialogs_;
    inner_->setSuppressDialogs(true);
    const bool invoked = QMetaObject::invokeMethod(inner_, "onApplyClicked", Qt::DirectConnection);
    inner_->setSuppressDialogs(r9DialogsSuppressed(prevSuppress));
    if (!invoked) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Internal error: failed to invoke Serial record slot"), true);
        return -EIO;
    }

    const int err = inner_->lastApplyError();
    if (err == 0) {
        lastExportContent_ = inner_->lastRecordCsv();
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Serial record.csv captured (%1 bytes CSV)")
                              .arg(lastExportContent_.size()),
                          false);
    } else {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Serial record capture failed (rc=%1)").arg(err), true);
    }
    return err;
}

core::R8SerialSviResult R9D02SerialMonitorHost::decodeOfflineSviCsv(const QString &csvText) {
    // Pure offline decode (ZERO serial transport calls).
    inner_->setSviDecodeInput(csvText);
    inner_->modeCombo()->setCurrentIndex(static_cast<int>(core::R8SerialApplyMode::SviDecode));
    const bool prevSuppress = suppressDialogs_;
    inner_->setSuppressDialogs(true);
    const bool invoked = QMetaObject::invokeMethod(inner_, "onApplyClicked", Qt::DirectConnection);
    inner_->setSuppressDialogs(r9DialogsSuppressed(prevSuppress));
    if (!invoked) {
        core::R8SerialSviResult errRes;
        errRes.error = -EIO;
        lastSviResult_ = errRes;
        r9SetStatusBanner(statusBanner_, QStringLiteral("Internal error: failed to invoke SVI decode slot"), true);
        return lastSviResult_;
    }

    lastSviResult_ = core::r8DecodeSviCsv(csvText.toStdString());
    if (lastSviResult_.error == 0) {
        lastExportContent_ = QString::fromStdString(lastSviResult_.sviResultsCsv);
        inner_->textBrowser()->setPlainText(
            QString::fromStdString(lastSviResult_.debugMessageTxt) +
            QStringLiteral("\n--- svi_results.csv ---\n") +
            lastExportContent_);
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("SVI decoded %1 packet(s) [offline]")
                .arg(static_cast<qulonglong>(lastSviResult_.packets.size())),
            false);
    } else {
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("SVI decode failed (rc=%1): empty or invalid decode CSV").arg(lastSviResult_.error),
            true);
    }
    return lastSviResult_;
}

bool R9D02SerialMonitorHost::loadOfflineSviFile(const QString &directPath, QString *errorOut) {
    if (errorOut) errorOut->clear();
    const QString path = promptOpenFileIfEmpty(
        this,
        QStringLiteral("Load Offline SVI Decode CSV / Capture"),
        QStringLiteral("CSV / JSON Files (*.csv *.json *.txt);;All Files (*)"),
        directPath,
        suppressDialogs_,
        errorOut);
    if (path.isEmpty()) return false;

    QString text;
    if (!r9ReadBoundedUtf8File(path, text, 4u * 1024u * 1024u, errorOut)) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Failed to read SVI file: %1")
                              .arg(errorOut ? *errorOut : QStringLiteral("I/O error")),
                          true);
        return false;
    }

    QString csvInput = text;
    if (text.trimmed().startsWith(QLatin1Char('{'))) {
        QJsonObject obj;
        if (readJsonObjectRoot(text, obj, errorOut) &&
            obj.contains(QStringLiteral("decode_csv")) &&
            obj.value(QStringLiteral("decode_csv")).isString()) {
            csvInput = obj.value(QStringLiteral("decode_csv")).toString();
        }
    }

    const core::R8SerialSviResult res = decodeOfflineSviCsv(csvInput);
    if (res.error != 0 && errorOut) {
        *errorOut = QStringLiteral("SVI decode returned error %1").arg(res.error);
    }
    return res.error == 0;
}

void R9D02SerialMonitorHost::updateSlewPlot(const core::R8SerialSlewResult &res) {
    slewCurveWidget_->clearSeries();
    slewCurveWidget_->setTitle(QString::fromStdString(res.plotTitle));
    slewCurveWidget_->setAxisLabels(QString::fromStdString(res.xAxisLabel),
                                    QString::fromStdString(res.yAxisLabel));
    if (res.error != 0 || res.samples.empty()) return;

    const std::size_t n = res.samples.size();
    const std::size_t maxPlotPts = 2048u;
    const std::size_t stride = (n > maxPlotPts) ? (n / maxPlotPts) : 1u;

    QVector<QPointF> pts;
    pts.reserve(static_cast<int>(std::min(n, maxPlotPts + 2u)));
    for (std::size_t i = 0; i < n; i += stride) {
        pts.push_back(QPointF(res.samples[i].timeNs, res.samples[i].rawCode));
    }
    if ((n - 1u) % stride != 0u) {
        pts.push_back(QPointF(res.samples[n - 1u].timeNs, res.samples[n - 1u].rawCode));
    }

    slewCurveWidget_->addSeries(R9SimpleCurveWidget::Series(
        QStringLiteral("Slew (440ns)"), QColor(0x4f, 0xc3, 0xf7), pts, true));
}

core::R8SerialSlewResult R9D02SerialMonitorHost::runLiveSlewRate(std::size_t packSize) {
    inner_->modeCombo()->setCurrentIndex(static_cast<int>(core::R8SerialApplyMode::SlewRate));
    core::R8SerialSlewResult res;
    res.plotTitle = "Slew Rate";
    res.xAxisLabel = "Time in ns";
    res.yAxisLabel = "Voltage";

    if (!ctx_.transports.serial) {
        res.error = -ENODEV;
        res.detail = "No serial transport";
        lastSlewResult_ = res;
        updateSlewPlot(res);
        r9SetStatusBanner(statusBanner_, QStringLiteral("Slew Rate failed: no serial transport"), true);
        return res;
    }

    std::vector<std::uint8_t> raw;
    const int rc = ctx_.transports.serial->captureBound(packSize, raw);
    if (rc != 0) {
        res.error = rc;
        res.detail = "Serial capture failed";
        lastSlewResult_ = res;
        updateSlewPlot(res);
        r9SetStatusBanner(statusBanner_, QStringLiteral("Slew Rate capture failed (rc=%1)").arg(rc), true);
        return res;
    }

    return decodeOfflineSlewBytes(raw);
}

core::R8SerialSlewResult R9D02SerialMonitorHost::decodeOfflineSlewBytes(
    const std::vector<std::uint8_t> &rawBytes) {
    lastSlewResult_ = core::r8DecodeSlewRateBytes(rawBytes);
    updateSlewPlot(lastSlewResult_);
    if (lastSlewResult_.error == 0) {
        lastExportContent_ = formatSlewCsv(lastSlewResult_);
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("Slew Rate decoded %1 point(s) @ 440 ns step")
                .arg(static_cast<qulonglong>(lastSlewResult_.samples.size())),
            false);
    } else {
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("Slew Rate decode failed (rc=%1): %2")
                .arg(lastSlewResult_.error)
                .arg(QString::fromStdString(lastSlewResult_.detail)),
            true);
    }
    return lastSlewResult_;
}

bool R9D02SerialMonitorHost::loadOfflineSlewFile(const QString &directPath, QString *errorOut) {
    if (errorOut) errorOut->clear();
    const QString path = promptOpenFileIfEmpty(
        this,
        QStringLiteral("Load Offline Slew-Rate Capture"),
        QStringLiteral("JSON / CSV Captures (*.json *.csv *.txt);;All Files (*)"),
        directPath,
        suppressDialogs_,
        errorOut);
    if (path.isEmpty()) return false;

    QString text;
    if (!r9ReadBoundedUtf8File(path, text, 4u * 1024u * 1024u, errorOut)) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Failed to read slew capture: %1")
                              .arg(errorOut ? *errorOut : QStringLiteral("I/O error")),
                          true);
        return false;
    }

    std::vector<std::uint8_t> rawBytes;
    if (!parseSlewBytesText(text, rawBytes, errorOut)) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Slew capture parse error: %1")
                              .arg(errorOut ? *errorOut : QStringLiteral("invalid input")),
                          true);
        return false;
    }

    const core::R8SerialSlewResult res = decodeOfflineSlewBytes(rawBytes);
    if (res.error != 0 && errorOut) {
        *errorOut = QString::fromStdString(res.detail);
    }
    return res.error == 0;
}

bool R9D02SerialMonitorHost::exportData(const QString &directPath, QString *errorOut) {
    QString content = lastExportContent_;
    if (content.isEmpty()) {
        content = inner_->textBrowser()->toPlainText();
    }
    if (content.isEmpty()) {
        if (errorOut) *errorOut = QStringLiteral("No serial log or decoded output available to export");
        r9SetStatusBanner(statusBanner_, QStringLiteral("Nothing to export — poll, record, or decode first"), true);
        return false;
    }
    const bool ok = r9SaveTextFileOrPrompt(
        this,
        QStringLiteral("Export Serial Output"),
        QStringLiteral("CSV / Text Files (*.csv *.txt);;All Files (*)"),
        content,
        directPath,
        suppressDialogs_,
        errorOut);
    if (ok) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Serial output exported"), false);
    } else if (errorOut && !errorOut->isEmpty()) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Serial export failed: %1").arg(*errorOut), true);
    }
    return ok;
}

void R9D02SerialMonitorHost::closeEvent(QCloseEvent *event) {
    if (inner_) inner_->close();
    QWidget::closeEvent(event);
}

void R9D02SerialMonitorHost::onScanPortsClicked() { (void)scanAndOpenPorts(); }
void R9D02SerialMonitorHost::onPollRxClicked() { pollReceiveOnce(); }
void R9D02SerialMonitorHost::onSendClicked() { (void)sendWithConfirm(); }
void R9D02SerialMonitorHost::onRecordClicked() { (void)runRecordCapture(); }

void R9D02SerialMonitorHost::onLoadSviClicked() {
    QString err;
    (void)loadOfflineSviFile(QString(), &err);
}

void R9D02SerialMonitorHost::onSlewRateClicked() { (void)runLiveSlewRate(); }

void R9D02SerialMonitorHost::onLoadSlewClicked() {
    QString err;
    (void)loadOfflineSlewFile(QString(), &err);
}

void R9D02SerialMonitorHost::onInnerApplyClicked() {
    const int mode = inner_->modeCombo()->currentIndex();
    if (mode == static_cast<int>(core::R8SerialApplyMode::Record)) {
        (void)runRecordCapture();
    } else if (mode == static_cast<int>(core::R8SerialApplyMode::SviDecode)) {
        const bool prevSuppress = suppressDialogs_;
        inner_->setSuppressDialogs(true);
        const bool invoked = QMetaObject::invokeMethod(inner_, "onApplyClicked", Qt::DirectConnection);
        inner_->setSuppressDialogs(r9DialogsSuppressed(prevSuppress));
        if (!invoked) {
            r9SetStatusBanner(statusBanner_, QStringLiteral("Internal error: failed to invoke SVI decode slot"), true);
            return;
        }
        const int err = inner_->lastApplyError();
        if (err == 0) {
            lastExportContent_ = inner_->lastSviResultsCsv();
            r9SetStatusBanner(statusBanner_, QStringLiteral("SVI Decode complete"), false);
        } else {
            r9SetStatusBanner(statusBanner_,
                              QStringLiteral("SVI Decode failed (rc=%1) — load a decode CSV first").arg(err),
                              true);
        }
    } else if (mode == static_cast<int>(core::R8SerialApplyMode::SlewRate)) {
        (void)runLiveSlewRate();
    }
}

void R9D02SerialMonitorHost::onExportClicked() {
    QString err;
    (void)exportData(QString(), &err);
}

// ===========================================================================
// D02 Panel 4: R9D02WheaMonitorHost
// ===========================================================================
R9D02WheaMonitorHost::R9D02WheaMonitorHost(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      suppressDialogs_(r9DialogsSuppressed(ctx.suppressDialogs)),
      pollButton_(new QPushButton(QStringLiteral("Poll Live"), this)),
      autoPollCheck_(new QCheckBox(QStringLiteral("Auto-Poll (10s)"), this)),
      parseTextButton_(new QPushButton(QStringLiteral("Parse Offline Text"), this)),
      loadFileButton_(new QPushButton(QStringLiteral("Load Offline Log"), this)),
      exportButton_(new QPushButton(QStringLiteral("Export"), this)),
      statusBanner_(r9MakeStatusBanner(
          this,
          QStringLiteral("r9D02WheaStatusBanner"),
          QStringLiteral("WHEA / Linux MCE Monitor ready (Read-Only; lazy sysfs — click Poll Live or Parse Offline)"))),
      inner_(new R8WheaMonitorWidget(ctx_.transports.whea.get(), this)),
      offlineInputEdit_(new QPlainTextEdit(this)) {
    setObjectName(QStringLiteral("r9D02WheaMonitorPanel"));
    setWindowTitle(QStringLiteral("WHEA / Linux MCE & EDAC Error Monitor"));

    pollButton_->setObjectName(QStringLiteral("r9D02WheaPollButton"));
    autoPollCheck_->setObjectName(QStringLiteral("r9D02WheaAutoPollCheck"));
    parseTextButton_->setObjectName(QStringLiteral("r9D02WheaParseTextButton"));
    loadFileButton_->setObjectName(QStringLiteral("r9D02WheaLoadFileButton"));
    exportButton_->setObjectName(QStringLiteral("r9D02WheaExportButton"));
    offlineInputEdit_->setObjectName(QStringLiteral("r9D02WheaOfflineInput"));

    autoPollCheck_->setChecked(false);
    offlineInputEdit_->setPlaceholderText(
        QStringLiteral("Paste EVTX XML lines (EventID 12 / Microsoft-Windows-WHEA-Logger) "
                       "or JSON {\"xml_lines\":[...]} and click Parse Offline Text"));

    auto *root = new QVBoxLayout(this);
    auto *toolbar = new QHBoxLayout();
    toolbar->addWidget(pollButton_);
    toolbar->addWidget(autoPollCheck_);
    toolbar->addStretch(1);
    toolbar->addWidget(parseTextButton_);
    toolbar->addWidget(loadFileButton_);
    toolbar->addWidget(exportButton_);

    auto *offlineBox = new QGroupBox(QStringLiteral("Offline EVTX XML / Capture Input"), this);
    auto *offlineLayout = new QVBoxLayout(offlineBox);
    offlineLayout->setContentsMargins(6, 6, 6, 6);
    offlineLayout->addWidget(offlineInputEdit_);

    auto *splitter = new QSplitter(Qt::Vertical, this);
    splitter->addWidget(inner_);
    splitter->addWidget(offlineBox);
    splitter->setStretchFactor(0, 3);
    splitter->setStretchFactor(1, 1);

    root->addLayout(toolbar);
    root->addWidget(statusBanner_);
    root->addWidget(splitter, 1);

    connect(pollButton_, &QPushButton::clicked, this, &R9D02WheaMonitorHost::onPollClicked);
    connect(autoPollCheck_, &QCheckBox::toggled, this, &R9D02WheaMonitorHost::onAutoPollToggled);
    connect(parseTextButton_, &QPushButton::clicked, this, &R9D02WheaMonitorHost::onParseTextClicked);
    connect(loadFileButton_, &QPushButton::clicked, this, &R9D02WheaMonitorHost::onLoadFileClicked);
    connect(exportButton_, &QPushButton::clicked, this, &R9D02WheaMonitorHost::onExportClicked);
}

R9D02WheaMonitorHost::~R9D02WheaMonitorHost() {
    // Destroy inner widget BEFORE ctx_.transports.whea is released.
    if (inner_) {
        inner_->stopPolling();
        delete inner_;
        inner_ = nullptr;
    }
}

core::R8WheaReport R9D02WheaMonitorHost::pollLive() {
    lastReport_ = inner_->pollNow();
    if (lastReport_.error != 0) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("WHEA live poll failed (rc=%1)").arg(lastReport_.error),
                          true);
    } else if (lastReport_.linuxMceFallbackUsed) {
        if (lastReport_.linuxRas.populated) {
            const core::R8LinuxRasSummary &ras = lastReport_.linuxRas;
            QString msg = QStringLiteral(
                "WHEA live poll: Linux RAS/EDAC active [Read-Only] | Errors: %1 "
                "(CE: %2, UE: %3, MCE: %4) | MCs: %5")
                .arg(static_cast<qulonglong>(lastReport_.totalRecentBootErrors))
                .arg(static_cast<qulonglong>(ras.totalCeErrors))
                .arg(static_cast<qulonglong>(ras.totalUeErrors))
                .arg(static_cast<qulonglong>(ras.kmsgMceEvents))
                .arg(static_cast<qulonglong>(ras.memoryControllers.size()));
            if (!ras.dimmLabelsWithErrors.empty()) {
                QStringList dimms;
                const std::size_t maxShown = std::min<std::size_t>(ras.dimmLabelsWithErrors.size(), 4u);
                for (std::size_t i = 0; i < maxShown; ++i) {
                    dimms << QString::fromStdString(ras.dimmLabelsWithErrors[i]);
                }
                if (ras.dimmLabelsWithErrors.size() > maxShown) {
                    dimms << QStringLiteral("+%1 more")
                                 .arg(static_cast<qulonglong>(ras.dimmLabelsWithErrors.size() - maxShown));
                }
                msg += QStringLiteral(" | Affected DIMMs: %1").arg(dimms.join(QStringLiteral(", ")));
            }
            if (!ras.kmsgAccessible) {
                msg += QStringLiteral(" | kmsg unavailable (rc=%1)").arg(ras.kmsgError);
            }
            const bool isAlert = (ras.totalUeErrors > 0u);
            r9SetStatusBanner(statusBanner_, msg, isAlert);
        } else {
            r9SetStatusBanner(statusBanner_,
                              QStringLiteral("WHEA live poll: Linux MCE/EDAC fallback active [Read-Only]"),
                              false);
        }
    } else {
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("WHEA live poll (%1) | Recent boot errors: %2 | Previous: %3 | Skipped: %4")
                .arg(QString::fromStdString(lastReport_.status))
                .arg(static_cast<qulonglong>(lastReport_.totalRecentBootErrors))
                .arg(static_cast<qulonglong>(lastReport_.previousBoot.size()))
                .arg(static_cast<qulonglong>(lastReport_.malformedRecordsSkipped)),
            false);
    }
    return lastReport_;
}

core::R8WheaReport R9D02WheaMonitorHost::parseOfflineText(const QString &rawText) {
    std::vector<std::string> lines;
    const QString trimmed = rawText.trimmed();
    if (trimmed.startsWith(QLatin1Char('{'))) {
        QJsonObject obj;
        QString jsonErr;
        if (!readJsonObjectRoot(trimmed, obj, &jsonErr)) {
            core::R8WheaReport errRep;
            errRep.error = -EINVAL;
            errRep.status = "invalid_json";
            errRep.formattedText = std::string("Invalid JSON WHEA capture: ") + jsonErr.toStdString();
            lastReport_ = errRep;
            inner_->textBrowser()->setPlainText(QString::fromStdString(errRep.formattedText));
            r9SetStatusBanner(statusBanner_, QString::fromStdString(errRep.formattedText), true);
            return errRep;
        }
        if (obj.contains(QStringLiteral("xml_lines")) && obj.value(QStringLiteral("xml_lines")).isArray()) {
            const QJsonArray arr = obj.value(QStringLiteral("xml_lines")).toArray();
            lines.reserve(static_cast<std::size_t>(arr.size()));
            for (int i = 0; i < arr.size(); ++i) {
                if (arr.at(i).isString()) {
                    lines.push_back(arr.at(i).toString().toStdString());
                }
            }
        }
    } else {
        lines = splitUtf8Lines(rawText);
    }

    // Pure offline parse (nullptr resolver -> ZERO live /proc or sysfs calls).
    lastReport_ = core::R8WheaMonitorController::parseLines(lines, nullptr);
    inner_->textBrowser()->setPlainText(QString::fromStdString(lastReport_.formattedText));
    r9SetStatusBanner(
        statusBanner_,
        QStringLiteral("Offline WHEA parsed (%1) | Recent: %2 | Previous: %3 | Malformed skipped: %4")
            .arg(QString::fromStdString(lastReport_.status))
            .arg(static_cast<qulonglong>(lastReport_.totalRecentBootErrors))
            .arg(static_cast<qulonglong>(lastReport_.previousBoot.size()))
            .arg(static_cast<qulonglong>(lastReport_.malformedRecordsSkipped)),
        false);
    return lastReport_;
}

bool R9D02WheaMonitorHost::loadOfflineFile(const QString &directPath, QString *errorOut) {
    if (errorOut) errorOut->clear();
    const QString path = promptOpenFileIfEmpty(
        this,
        QStringLiteral("Load Offline WHEA / EVTX XML Log"),
        QStringLiteral("Log / XML / JSON Files (*.xml *.txt *.log *.json);;All Files (*)"),
        directPath,
        suppressDialogs_,
        errorOut);
    if (path.isEmpty()) return false;

    QString text;
    if (!r9ReadBoundedUtf8File(path, text, 4u * 1024u * 1024u, errorOut)) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Failed to read WHEA log: %1")
                              .arg(errorOut ? *errorOut : QStringLiteral("I/O error")),
                          true);
        return false;
    }
    offlineInputEdit_->setPlainText(text);
    const core::R8WheaReport rep = parseOfflineText(text);
    if (rep.error != 0 && errorOut) {
        *errorOut = QString::fromStdString(rep.formattedText);
    }
    return rep.error == 0;
}

bool R9D02WheaMonitorHost::exportReport(const QString &directPath, QString *errorOut) {
    const QString content = inner_->textBrowser()->toPlainText();
    if (content.isEmpty()) {
        if (errorOut) *errorOut = QStringLiteral("No WHEA report available to export");
        r9SetStatusBanner(statusBanner_, QStringLiteral("Nothing to export — poll or parse offline log first"), true);
        return false;
    }
    const bool ok = r9SaveTextFileOrPrompt(
        this,
        QStringLiteral("Export WHEA Monitor Report"),
        QStringLiteral("Text Reports (*.txt);;All Files (*)"),
        content,
        directPath,
        suppressDialogs_,
        errorOut);
    if (ok) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("WHEA report exported"), false);
    } else if (errorOut && !errorOut->isEmpty()) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("WHEA export failed: %1").arg(*errorOut), true);
    }
    return ok;
}

void R9D02WheaMonitorHost::closeEvent(QCloseEvent *event) {
    autoPollCheck_->blockSignals(true);
    autoPollCheck_->setChecked(false);
    autoPollCheck_->blockSignals(false);
    if (inner_) inner_->stopPolling();
    QWidget::closeEvent(event);
}

void R9D02WheaMonitorHost::onPollClicked() { (void)pollLive(); }

void R9D02WheaMonitorHost::onAutoPollToggled(bool checked) {
    if (!inner_) return;
    if (checked) {
        inner_->startPolling();
    } else {
        inner_->stopPolling();
    }
}

void R9D02WheaMonitorHost::onParseTextClicked() { (void)parseOfflineText(offlineInputEdit_->toPlainText()); }

void R9D02WheaMonitorHost::onLoadFileClicked() {
    QString err;
    (void)loadOfflineFile(QString(), &err);
}

void R9D02WheaMonitorHost::onExportClicked() {
    QString err;
    (void)exportReport(QString(), &err);
}

// ===========================================================================
// Tab Group Factory Helper
// ===========================================================================
void addR9D02Tabs(QTabWidget *tabs, const R9PanelLiveContext &ctx) {
    if (!tabs) return;
    tabs->addTab(new R9D02ArcMonitorHost(ctx, tabs), QStringLiteral("ARC Monitor"));
    tabs->addTab(new R9D02CryoCoolerHost(ctx, tabs), QStringLiteral("Cryo Cooler"));
    tabs->addTab(new R9D02SerialMonitorHost(ctx, tabs), QStringLiteral("Serial Monitor"));
    tabs->addTab(new R9D02WheaMonitorHost(ctx, tabs), QStringLiteral("WHEA Monitor"));
}

} } // namespace octool::gui
