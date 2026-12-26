// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "r8_unported_panels_widget.h"
#include "r9_common_ui.h"

#include <QElapsedTimer>
#include <QString>
#include <QStringList>
#include <QWidget>

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

class QCheckBox;
class QCloseEvent;
class QComboBox;
class QLabel;
class QPlainTextEdit;
class QPushButton;
class QTabWidget;

namespace octool { namespace gui {

// ===========================================================================
// D02 Panel 1: Intel ARC GPU Monitor (r9.d02.arc_monitor, Read-Only)
// Catalog objectName: "r9D02ArcMonitorPanel"
// CLI parity: r9-arc-monitor [open, refresh]
// ===========================================================================
class R9D02ArcMonitorHost : public QWidget {
    Q_OBJECT
public:
    explicit R9D02ArcMonitorHost(const R9PanelLiveContext &ctx, QWidget *parent = nullptr);
    ~R9D02ArcMonitorHost() override;

    void setSuppressDialogs(bool suppress);
    bool suppressDialogs() const { return suppressDialogs_; }

    core::R8ArcOpenResult openLive();
    core::R8ArcRefreshResult refreshOnce(std::int64_t nowNs = -1);
    void closeLive();

    bool loadOfflineCaptureJson(const QString &jsonText, QString *errorOut = nullptr);
    bool loadOfflineCaptureFile(const QString &directPath = QString(), QString *errorOut = nullptr);
    bool exportReport(const QString &directPath = QString(), QString *errorOut = nullptr);

    R8ArcMonitorWidget *innerWidget() const { return inner_; }
    QLabel *statusBanner() const { return statusBanner_; }
    QPushButton *openButton() const { return openButton_; }
    QPushButton *refreshButton() const { return refreshButton_; }
    QPushButton *closeButton() const { return closeButton_; }
    QCheckBox *autoPollCheckBox() const { return autoPollCheck_; }
    QPushButton *loadOfflineButton() const { return loadOfflineButton_; }
    QPushButton *exportButton() const { return exportButton_; }

    const core::R8ArcOpenResult &lastOpenResult() const { return lastOpen_; }
    const core::R8ArcRefreshResult &lastRefreshResult() const { return lastRefresh_; }
    bool hasOfflineData() const { return offlineLoaded_; }

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onOpenClicked();
    void onRefreshClicked();
    void onCloseClicked();
    void onAutoPollToggled(bool checked);
    void onLoadOfflineClicked();
    void onExportClicked();

private:
    R9PanelLiveContext ctx_;
    bool suppressDialogs_;
    bool offlineLoaded_;
    QElapsedTimer wallClock_;
    QPushButton *openButton_;
    QPushButton *refreshButton_;
    QPushButton *closeButton_;
    QCheckBox *autoPollCheck_;
    QPushButton *loadOfflineButton_;
    QPushButton *exportButton_;
    QLabel *statusBanner_;
    R8ArcMonitorWidget *inner_;
    core::R8ArcOpenResult lastOpen_;
    core::R8ArcRefreshResult lastRefresh_;
};

// ===========================================================================
// D02 Panel 2: Intel Cryo Cooler Controller (r9.d02.cryo_cooler, Gated Writes)
// Catalog objectName: "r9D02CryoCoolerPanel"
// CLI parity: r9-cryo-cooler [ports, telemetry, heartbeat, apply, reset]
// ===========================================================================
class R9D02CryoCoolerHost : public QWidget {
    Q_OBJECT
public:
    explicit R9D02CryoCoolerHost(const R9PanelLiveContext &ctx, QWidget *parent = nullptr);
    ~R9D02CryoCoolerHost() override;

    void setSuppressDialogs(bool suppress);
    bool suppressDialogs() const { return suppressDialogs_; }
    void setConfirmHook(R9ConfirmHook hook) { confirmHook_ = std::move(hook); }

    QStringList scanPorts();
    int connectPort(const QString &port);
    void disconnectPort();
    int pollTelemetry();
    int pollHeartbeat();
    int applySettingsWithConfirm();
    int resetBoardWithConfirm();

    bool loadOfflineCaptureJson(const QString &jsonText, QString *errorOut = nullptr);
    bool loadOfflineCaptureFile(const QString &directPath = QString(), QString *errorOut = nullptr);
    bool exportTelemetryJson(const QString &directPath = QString(), QString *errorOut = nullptr);

    R8CryoCoolerWidget *innerWidget() const { return inner_; }
    QLabel *statusBanner() const { return statusBanner_; }
    QComboBox *portCombo() const { return portCombo_; }
    QPushButton *scanPortsButton() const { return scanPortsButton_; }
    QPushButton *connectButton() const { return connectButton_; }
    QPushButton *disconnectButton() const { return disconnectButton_; }
    QPushButton *telemetryButton() const { return telemetryButton_; }
    QPushButton *heartbeatButton() const { return heartbeatButton_; }
    QPushButton *applyButton() const { return applyButton_; }
    QPushButton *resetButton() const { return resetButton_; }
    QPushButton *loadOfflineButton() const { return loadOfflineButton_; }
    QPushButton *exportButton() const { return exportButton_; }
    bool hasOfflineData() const { return offlineLoaded_; }

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onScanPortsClicked();
    void onConnectClicked();
    void onDisconnectClicked();
    void onTelemetryClicked();
    void onHeartbeatClicked();
    void onApplyClicked();
    void onResetClicked();
    void onEnableCryoToggled(bool checked);
    void onLoadOfflineClicked();
    void onExportClicked();

private:
    void updateToolbarState();
    void populateOfflineTelemetryUi(const core::R8CryoTelemetry &t);

    R9PanelLiveContext ctx_;
    bool suppressDialogs_;
    bool offlineLoaded_;
    R9ConfirmHook confirmHook_;
    QComboBox *portCombo_;
    QPushButton *scanPortsButton_;
    QPushButton *connectButton_;
    QPushButton *disconnectButton_;
    QPushButton *telemetryButton_;
    QPushButton *heartbeatButton_;
    QPushButton *applyButton_;
    QPushButton *resetButton_;
    QPushButton *loadOfflineButton_;
    QPushButton *exportButton_;
    QLabel *statusBanner_;
    R8CryoCoolerWidget *inner_;
};

// ===========================================================================
// D02 Panel 3: Serial Monitor, SVI Decoder & Slew Rate (r9.d02.serial_monitor)
// Catalog objectName: "r9D02SerialMonitorPanel"
// CLI parity: r9-serial-monitor [ports, send, record, svi-decode, slew-rate]
// ===========================================================================
class R9D02SerialMonitorHost : public QWidget {
    Q_OBJECT
public:
    explicit R9D02SerialMonitorHost(const R9PanelLiveContext &ctx, QWidget *parent = nullptr);
    ~R9D02SerialMonitorHost() override;

    void setSuppressDialogs(bool suppress);
    bool suppressDialogs() const { return suppressDialogs_; }
    void setConfirmHook(R9ConfirmHook hook) { confirmHook_ = std::move(hook); }

    int scanAndOpenPorts();
    void pollReceiveOnce();
    int sendWithConfirm(const QString &overrideData = QString());
    int runRecordCapture();
    core::R8SerialSviResult decodeOfflineSviCsv(const QString &csvText);
    bool loadOfflineSviFile(const QString &directPath = QString(), QString *errorOut = nullptr);
    core::R8SerialSlewResult runLiveSlewRate(std::size_t packSize = core::R8SerialSlewPackSize);
    core::R8SerialSlewResult decodeOfflineSlewBytes(const std::vector<std::uint8_t> &rawBytes);
    bool loadOfflineSlewFile(const QString &directPath = QString(), QString *errorOut = nullptr);
    bool exportData(const QString &directPath = QString(), QString *errorOut = nullptr);

    R8SerialMonWidget *innerWidget() const { return inner_; }
    R9SimpleCurveWidget *slewCurveWidget() const { return slewCurveWidget_; }
    QLabel *statusBanner() const { return statusBanner_; }
    QPushButton *scanPortsButton() const { return scanPortsButton_; }
    QPushButton *pollRxButton() const { return pollRxButton_; }
    QPushButton *sendButton() const { return sendButton_; }
    QPushButton *recordButton() const { return recordButton_; }
    QPushButton *loadSviButton() const { return loadSviButton_; }
    QPushButton *slewRateButton() const { return slewRateButton_; }
    QPushButton *loadSlewButton() const { return loadSlewButton_; }
    QPushButton *exportButton() const { return exportButton_; }

    const core::R8SerialSviResult &lastSviResult() const { return lastSviResult_; }
    const core::R8SerialSlewResult &lastSlewResult() const { return lastSlewResult_; }
    const QString &lastExportContent() const { return lastExportContent_; }

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onScanPortsClicked();
    void onPollRxClicked();
    void onSendClicked();
    void onRecordClicked();
    void onLoadSviClicked();
    void onSlewRateClicked();
    void onLoadSlewClicked();
    void onInnerApplyClicked();
    void onExportClicked();

private:
    void updateSlewPlot(const core::R8SerialSlewResult &res);

    R9PanelLiveContext ctx_;
    bool suppressDialogs_;
    R9ConfirmHook confirmHook_;
    QPushButton *scanPortsButton_;
    QPushButton *pollRxButton_;
    QPushButton *sendButton_;
    QPushButton *recordButton_;
    QPushButton *loadSviButton_;
    QPushButton *slewRateButton_;
    QPushButton *loadSlewButton_;
    QPushButton *exportButton_;
    QLabel *statusBanner_;
    R8SerialMonWidget *inner_;
    R9SimpleCurveWidget *slewCurveWidget_;
    core::R8SerialSviResult lastSviResult_;
    core::R8SerialSlewResult lastSlewResult_;
    QString lastExportContent_;
};

// ===========================================================================
// D02 Panel 4: WHEA / Linux MCE & EDAC Error Monitor (r9.d02.whea_monitor, RO)
// Catalog objectName: "r9D02WheaMonitorPanel"
// CLI parity: r9-whea-monitor [poll, parse]
// ===========================================================================
class R9D02WheaMonitorHost : public QWidget {
    Q_OBJECT
public:
    explicit R9D02WheaMonitorHost(const R9PanelLiveContext &ctx, QWidget *parent = nullptr);
    ~R9D02WheaMonitorHost() override;

    void setSuppressDialogs(bool suppress) { suppressDialogs_ = suppress; }
    bool suppressDialogs() const { return suppressDialogs_; }

    core::R8WheaReport pollLive();
    core::R8WheaReport parseOfflineText(const QString &rawText);
    bool loadOfflineFile(const QString &directPath = QString(), QString *errorOut = nullptr);
    bool exportReport(const QString &directPath = QString(), QString *errorOut = nullptr);

    R8WheaMonitorWidget *innerWidget() const { return inner_; }
    QLabel *statusBanner() const { return statusBanner_; }
    QPlainTextEdit *offlineInputEdit() const { return offlineInputEdit_; }
    QPushButton *pollButton() const { return pollButton_; }
    QCheckBox *autoPollCheckBox() const { return autoPollCheck_; }
    QPushButton *parseTextButton() const { return parseTextButton_; }
    QPushButton *loadFileButton() const { return loadFileButton_; }
    QPushButton *exportButton() const { return exportButton_; }

    const core::R8WheaReport &lastReport() const { return lastReport_; }

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onPollClicked();
    void onAutoPollToggled(bool checked);
    void onParseTextClicked();
    void onLoadFileClicked();
    void onExportClicked();

private:
    R9PanelLiveContext ctx_;
    bool suppressDialogs_;
    QPushButton *pollButton_;
    QCheckBox *autoPollCheck_;
    QPushButton *parseTextButton_;
    QPushButton *loadFileButton_;
    QPushButton *exportButton_;
    QLabel *statusBanner_;
    R8WheaMonitorWidget *inner_;
    QPlainTextEdit *offlineInputEdit_;
    core::R8WheaReport lastReport_;
};

// Mounts all 4 live-wired D02 OS-device host panels into `tabs`.
void addR9D02Tabs(QTabWidget *tabs, const R9PanelLiveContext &ctx);

} } // namespace octool::gui
