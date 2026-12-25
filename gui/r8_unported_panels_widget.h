// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "core/r8_unported_panels.h"

#include <QString>
#include <QWidget>
#include <array>
#include <vector>

class QCheckBox;
class QCloseEvent;
class QComboBox;
class QFrame;
class QLabel;
class QLineEdit;
class QPaintEvent;
class QPushButton;
class QSlider;
class QTabWidget;
class QTextBrowser;
class QTimer;

namespace octool { namespace gui {

// ===========================================================================
// Body 1: R8ArcMonitorWidget (arc_pm0 -- "ARC Monitor")
// ===========================================================================
class R8ArcMonitorWidget : public QWidget {
    Q_OBJECT
public:
    explicit R8ArcMonitorWidget(core::R8IgclBackend *backend, QWidget *parent = nullptr);
    ~R8ArcMonitorWidget() override;

    void setSuppressDialogs(bool suppress) { suppressDialogs_ = suppress; }
    core::R8ArcOpenResult openMonitor();
    core::R8ArcRefreshResult pollOnce(std::int64_t nowNs);
    void stopMonitor();

    QTextBrowser *textBrowser() const { return textBrowser_; }
    QTimer *refreshTimer() const { return timer_; }
    const QString &lastDialogTitle() const { return lastDialogTitle_; }
    const QString &lastDialogMessage() const { return lastDialogMessage_; }
    const core::R8ArcMonitorController &controller() const { return controller_; }

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onRefreshTick();

private:
    core::R8ArcMonitorController controller_;
    QTextBrowser *textBrowser_;
    QTimer *timer_;
    bool suppressDialogs_;
    QString lastDialogTitle_;
    QString lastDialogMessage_;
};

// ===========================================================================
// Body 2: R8CryoCoolerWidget (intel_cryo_cooler -- "Cryo Cooler")
// ===========================================================================
class R8CryoCoolerWidget : public QWidget {
    Q_OBJECT
public:
    explicit R8CryoCoolerWidget(core::R8CryoTransport *transport,
                                core::R8CryoCrcMode crcMode = core::R8CryoCrcMode::SafeUnsigned,
                                bool verifyRxCrc = false,
                                QWidget *parent = nullptr);
    ~R8CryoCoolerWidget() override;

    void setSuppressDialogs(bool suppress) { suppressDialogs_ = suppress; }
    int connectPort(const QString &port);
    void disconnectPort();
    int pollTelemetryOnce();
    int pollHeartbeatOnce();

    QLabel *telemetryValueLabel(std::size_t idx) const;
    QLabel *heartbeatValueLabel(std::size_t idx) const;
    QCheckBox *realtimeCheckBox() const { return checkBox_; }
    QCheckBox *enableCryoCheckBox() const { return checkBox2_; }
    QCheckBox *unregulatedCheckBox() const { return checkBox3_; }
    QLineEdit *settingLineEdit(std::size_t idx) const;
    QComboBox *lowPowerCombo() const { return comboBox_; }
    QComboBox *tempSensorCombo() const { return comboBox2_; }
    QPushButton *applyButton() const { return pushButton_; }
    QLabel *statusLabel() const { return statusLabel_; }
    QTimer *monitorTimer() const { return monitorTimer_; }
    QTimer *heartbeatTimer() const { return heartbeatTimer_; }
    const QString &lastDialogMessage() const { return lastDialogMessage_; }
    const core::R8CryoCoolerController &controller() const { return controller_; }

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onRealtimeToggled(bool checked);
    void onEnableCryoToggled(bool checked);
    void onApplyClicked();
    void onMonitorTick();
    void onHeartbeatTick();

private:
    void applyTelemetryToUi(const core::R8CryoTelemetry &t);
    void updateControlsEnabled();

    core::R8CryoCoolerController controller_;
    std::array<QLabel *, 16> telemetryValues_;
    std::array<QLabel *, 18> heartbeatValues_;
    QCheckBox *checkBox_;
    QCheckBox *checkBox2_;
    QCheckBox *checkBox3_;
    std::array<QLineEdit *, 7> settingEdits_;
    QComboBox *comboBox_;
    QComboBox *comboBox2_;
    QPushButton *pushButton_;
    QLabel *statusLabel_;
    QTimer *monitorTimer_;
    QTimer *heartbeatTimer_;
    bool suppressDialogs_;
    QString lastDialogMessage_;
};

// ===========================================================================
// Body 3: R8DramRgbWidget (dimm_rgb -- "DRAM RGB")
// ===========================================================================
class R8DramRgbWidget : public QWidget {
    Q_OBJECT
public:
    explicit R8DramRgbWidget(core::R8SmbusI2cTransport *bus, core::R8Clock *clock,
                             core::R8DramRgbPreambleMode preambleMode =
                                 core::R8DramRgbPreambleMode::SafeControllerAddress,
                             QWidget *parent = nullptr);
    ~R8DramRgbWidget() override;

    void setSuppressDialogs(bool suppress) { suppressDialogs_ = suppress; }
    core::R8DramRgbProbeResult probeAndPopulate();
    int stepAnimationOnce();
    void stopAnimation();

    QComboBox *targetCombo() const { return comboBox_; }
    QComboBox *modeCombo() const { return comboBox2_; }
    QSlider *redSlider() const { return redSlider_; }
    QSlider *greenSlider() const { return greenSlider_; }
    QSlider *blueSlider() const { return blueSlider_; }
    QFrame *previewFrame() const { return previewFrame_; }
    QPushButton *randomButton() const { return randomButton_; }
    QPushButton *applyButton() const { return applyButton_; }
    QTimer *animationTimer() const { return animTimer_; }
    const QString &lastDialogMessage() const { return lastDialogMessage_; }
    const core::R8DramRgbController &controller() const { return controller_; }

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onColorSliderChanged();
    void onRandomClicked();
    void onApplyClicked();
    void onAnimationTick();

private:
    void updateColorPreview();

    core::R8DramRgbController controller_;
    QComboBox *comboBox_;
    QSlider *redSlider_;
    QSlider *greenSlider_;
    QSlider *blueSlider_;
    QLabel *redValLabel_;
    QLabel *greenValLabel_;
    QLabel *blueValLabel_;
    QFrame *previewFrame_;
    QPushButton *randomButton_;
    QComboBox *comboBox2_;
    QPushButton *applyButton_;
    QLabel *statusLabel_;
    QTimer *animTimer_;
    bool suppressDialogs_;
    QString lastDialogMessage_;
};

// ===========================================================================
// Body 4: R8SerialMonWidget (serial_mon -- "Serial")
// ===========================================================================
class R8SerialMonWidget : public QWidget {
    Q_OBJECT
public:
    explicit R8SerialMonWidget(core::R8SerialTransport *transport, QWidget *parent = nullptr);
    ~R8SerialMonWidget() override;

    void setSuppressDialogs(bool suppress) { suppressDialogs_ = suppress; }
    int initializeMonitor();
    void pollReceiveOnce();
    void setSviDecodeInput(const QString &csvText) { sviDecodeInput_ = csvText; }

    QTextBrowser *textBrowser() const { return textBrowser_; }
    QComboBox *portCombo() const { return portCombo_; }
    QLineEdit *txBaudEdit() const { return txBaudEdit_; }
    QLineEdit *rxBaudEdit() const { return rxBaudEdit_; }
    QLineEdit *dataEdit() const { return dataEdit_; }
    QPushButton *sendButton() const { return sendButton_; }
    QComboBox *modeCombo() const { return modeCombo_; }
    QPushButton *applyButton() const { return applyButton_; }
    QPushButton *saveLogButton() const { return saveLogButton_; }
    QPushButton *clearButton() const { return clearButton_; }
    QCheckBox *pauseCheckBox() const { return pauseCheckBox_; }
    QTimer *rxTimer() const { return rxTimer_; }
    QTimer *browseTimer() const { return browseTimer_; }

    const QString &lastDialogMessage() const { return lastDialogMessage_; }
    const QString &lastSavedLog() const { return lastSavedLog_; }
    const QString &lastRecordCsv() const { return lastRecordCsv_; }
    const QString &lastSviResultsCsv() const { return lastSviResultsCsv_; }
    std::size_t lastSlewSampleCount() const { return lastSlewSampleCount_; }
    int lastApplyError() const { return lastApplyError_; }
    const core::R8SerialMonController &controller() const { return controller_; }

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onPortChanged(int index);
    void onTxBaudChanged(const QString &text);
    void onRxBaudChanged(const QString &text);
    void onSendClicked();
    void onApplyClicked();
    void onSaveLogClicked();
    void onClearClicked();
    void onPauseToggled(bool checked);
    void onRxTick();
    void onBrowseTick();

private:
    core::R8SerialMonController controller_;
    QTextBrowser *textBrowser_;
    QComboBox *portCombo_;
    QLineEdit *txBaudEdit_;
    QLineEdit *rxBaudEdit_;
    QLineEdit *dataEdit_;
    QPushButton *sendButton_;
    QComboBox *modeCombo_;
    QPushButton *applyButton_;
    QPushButton *saveLogButton_;
    QPushButton *clearButton_;
    QCheckBox *pauseCheckBox_;
    QLabel *statusLabel_;
    QTimer *rxTimer_;
    QTimer *browseTimer_;
    bool suppressDialogs_;
    QString sviDecodeInput_;
    QString lastDialogMessage_;
    QString lastSavedLog_;
    QString lastRecordCsv_;
    QString lastSviResultsCsv_;
    std::size_t lastSlewSampleCount_;
    int lastApplyError_;
};

// ===========================================================================
// Body 5: R8WheaMonitorWidget (whea_monitor -- "WHEA Monitor")
// ===========================================================================
class R8WheaMonitorWidget : public QWidget {
    Q_OBJECT
public:
    explicit R8WheaMonitorWidget(core::R8WheaLogSource *source, QWidget *parent = nullptr);
    ~R8WheaMonitorWidget() override;

    core::R8WheaReport pollNow();
    void startPolling();
    void stopPolling();

    QTextBrowser *textBrowser() const { return textBrowser_; }
    QTimer *pollTimer() const { return pollTimer_; }
    const core::R8WheaReport &lastReport() const { return lastReport_; }

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onPollTick();

private:
    core::R8WheaMonitorController controller_;
    QTextBrowser *textBrowser_;
    QTimer *pollTimer_;
    core::R8WheaReport lastReport_;
};

// ===========================================================================
// Body 6: R8ForceSensorCompatWidget
//         (Clean Qt5 QPainter bar chart for BOTH Old 4-zone & New 8-zone)
// ===========================================================================
class R8ForceSensorCanvas : public QWidget {
    Q_OBJECT
public:
    explicit R8ForceSensorCanvas(const core::R8ForceSensorDispatchSpec &spec,
                                 QWidget *parent = nullptr);
    void setSamples(const std::vector<core::R8ForceSensorZoneSample> &samples);
    std::size_t overlayCount() const { return overlayValues_.size(); }

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    core::R8ForceSensorDispatchSpec spec_;
    std::vector<core::R8ForceSensorZoneSample> samples_;
    std::vector<std::int64_t> overlayValues_; // Strictly sized to spec_.zoneCount (4 or 8)!
};

class R8ForceSensorCompatWidget : public QWidget {
    Q_OBJECT
public:
    explicit R8ForceSensorCompatWidget(core::R8EcTransport *ec,
                                       core::R8ForceSensorEdition edition,
                                       QWidget *parent = nullptr);
    ~R8ForceSensorCompatWidget() override;

    core::R8ForceSensorPollResult pollNow();
    void startPolling();
    void stopPolling();

    const core::R8ForceSensorDispatchSpec &spec() const { return controller_.spec(); }
    R8ForceSensorCanvas *canvas() const { return canvas_; }
    QComboBox *ledModeCombo() const { return ledCombo_; } // nullptr on LinuxElfR8!
    const std::vector<QLabel *> &zoneValueLabels() const { return valueLabels_; }
    QTimer *pollTimer() const { return pollTimer_; }
    int lastLedWriteError() const { return lastLedWriteError_; }

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onPollTick();
    void onLedModeActivated(int index);

private:
    core::R8ForceSensorCompatController controller_;
    R8ForceSensorCanvas *canvas_;
    std::vector<QLabel *> valueLabels_;
    QComboBox *ledCombo_;
    QLabel *statusLabel_;
    QTimer *pollTimer_;
    int lastLedWriteError_;
};

// ===========================================================================
// Body 7: R8Am5TunersWidget (TRX50 am5_tuners -- "AM5 Tuners")
// ===========================================================================
class R8Am5TunersWidget : public QWidget {
    Q_OBJECT
public:
    explicit R8Am5TunersWidget(core::R8EcTransport *ec, core::R8Clock *clock,
                               QWidget *parent = nullptr);

    void setSuppressDialogs(bool suppress) { suppressDialogs_ = suppress; }
    core::R8Am5TunersOpResult refreshFromHardware();
    core::R8Am5TunersOpResult applyToHardware();

    QLineEdit *fieldLineEdit(std::size_t idx) const;
    QCheckBox *flagCheckBox(std::size_t idx) const;
    QLabel *flagLabel(std::size_t idx) const;
    QPushButton *applyButton() const { return applyButton_; }
    const QString &lastDialogMessage() const { return lastDialogMessage_; }
    int lastError() const { return lastError_; }

private slots:
    void onApplyClicked();

private:
    void applyStateToUi(const core::R8Am5TunersState &st);

    core::R8Am5TunersController controller_;
    std::array<QLineEdit *, 11> fieldEdits_;
    std::array<QCheckBox *, 11> flagChecks_;
    std::array<QLabel *, 11> flagLabels_;
    QPushButton *applyButton_;
    QLabel *statusLabel_;
    bool suppressDialogs_;
    QString lastDialogMessage_;
    int lastError_;
};

// ===========================================================================
// Body 8: R8Am5VrmModuleWidget (TRX50 am5_vrm_module + vrm192c)
//         Supports both "TR5 VCore0 Tuners" @ 0x84 & "TR5 VCore1 Tuners" @ 0x90
// ===========================================================================
class R8Am5VrmModuleWidget : public QWidget {
    Q_OBJECT
public:
    explicit R8Am5VrmModuleWidget(core::R8EcTransport *ec, core::R8Clock *clock,
                                  const core::R8Am5VrmInstanceConfig &config =
                                      core::R8Am5VrmInstanceConfig(),
                                  QWidget *parent = nullptr);

    void setSuppressDialogs(bool suppress) { suppressDialogs_ = suppress; }
    core::R8Am5VrmOpResult initializeAndRefresh();
    core::R8Am5VrmOpResult refreshFromHardware();
    core::R8Am5VrmOpResult applyRailFromUi(int railIndex);

    QLineEdit *vcoreVMinEdit() const { return vcoreVMin_; }
    QLineEdit *vcoreVMaxEdit() const { return vcoreVMax_; }
    QLineEdit *vcoreGamerLlEdit() const { return vcoreGamerLl_; }
    QComboBox *vcoreIoutCombo() const { return vcoreIout_; }
    QComboBox *vcoreTempCombo() const { return vcoreTemp_; }
    QComboBox *vcoreSlewUpCombo() const { return vcoreSlewUp_; }
    QComboBox *vcoreSlewDownCombo() const { return vcoreSlewDown_; }
    QLineEdit *vcoreFreqEdit() const { return vcoreFreq_; }
    QPushButton *vcoreApplyButton() const { return vcoreApplyBtn_; }

    QLineEdit *vsocVMinEdit() const { return vsocVMin_; }
    QLineEdit *vsocVMaxEdit() const { return vsocVMax_; }
    QLineEdit *vsocGamerLlEdit() const { return vsocGamerLl_; }
    QComboBox *vsocIoutCombo() const { return vsocIout_; }
    QComboBox *vsocTempCombo() const { return vsocTemp_; }
    QComboBox *vsocSlewUpCombo() const { return vsocSlewUp_; }
    QComboBox *vsocSlewDownCombo() const { return vsocSlewDown_; }
    QLineEdit *vsocFreqEdit() const { return vsocFreq_; }
    QPushButton *vsocApplyButton() const { return vsocApplyBtn_; }

    const core::R8Am5VrmController &controller() const { return controller_; }
    const QString &lastDialogMessage() const { return lastDialogMessage_; }
    int lastError() const { return lastError_; }

private slots:
    void onApplyVCoreClicked();
    void onApplyVSocClicked();

private:
    void populateRailUi(int railIndex, const core::R8Am5VrmRailState &rail);
    bool readRailFromUi(int railIndex, core::R8Am5VrmRailState &out, QString &errOut) const;

    core::R8Am5VrmController controller_;
    QLineEdit *vcoreVMin_;
    QLineEdit *vcoreVMax_;
    QLineEdit *vcoreGamerLl_;
    QComboBox *vcoreIout_;
    QComboBox *vcoreTemp_;
    QComboBox *vcoreSlewUp_;
    QComboBox *vcoreSlewDown_;
    QLineEdit *vcoreFreq_;
    QPushButton *vcoreApplyBtn_;

    QLineEdit *vsocVMin_;
    QLineEdit *vsocVMax_;
    QLineEdit *vsocGamerLl_;
    QComboBox *vsocIout_;
    QComboBox *vsocTemp_;
    QComboBox *vsocSlewUp_;
    QComboBox *vsocSlewDown_;
    QLineEdit *vsocFreq_;
    QPushButton *vsocApplyBtn_;

    QLabel *statusLabel_;
    bool suppressDialogs_;
    QString lastDialogMessage_;
    int lastError_;
};

} }
