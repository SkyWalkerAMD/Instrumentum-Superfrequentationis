// SPDX-License-Identifier: GPL-2.0-only
#include "r8_unported_panels_widget.h"

#include <QCheckBox>
#include <QCloseEvent>
#include <QColor>
#include <QComboBox>
#include <QElapsedTimer>
#include <QFont>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QLinearGradient>
#include <QMessageBox>
#include <QPainter>
#include <QPen>
#include <QPushButton>
#include <QSlider>
#include <QTextBrowser>
#include <QTimer>
#include <QVBoxLayout>

#include <cstdlib>

namespace octool { namespace gui {

namespace {

void maybeShowWarning(QWidget *parent, bool suppress, const QString &title,
                      const QString &msg, QString &lastTitle, QString &lastMsg) {
    lastTitle = title;
    lastMsg = msg;
    if (!suppress) {
        QMessageBox::warning(parent, title, msg, QMessageBox::Ok);
    }
}

void maybeShowInfo(QWidget *parent, bool suppress, const QString &title,
                   const QString &msg, QString &lastMsg) {
    lastMsg = msg;
    if (!suppress) {
        QMessageBox::information(parent, title, msg, QMessageBox::Ok);
    }
}

} // namespace

// ===========================================================================
// Body 1: R8ArcMonitorWidget
// ===========================================================================
R8ArcMonitorWidget::R8ArcMonitorWidget(core::R8IgclBackend *backend, QWidget *parent)
    : QWidget(parent),
      controller_(backend),
      textBrowser_(new QTextBrowser(this)),
      timer_(new QTimer(this)),
      suppressDialogs_(false) {
    setObjectName(QStringLiteral("arc_pm0"));
    setWindowTitle(QStringLiteral("ARC Monitor"));
    resize(1150, 1060);

    textBrowser_->setObjectName(QStringLiteral("textBrowser"));
    QFont mono(QStringLiteral("Courier New"), 8);
    textBrowser_->setFont(mono);
    textBrowser_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOn);
    textBrowser_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOn);

    QVBoxLayout *layout = new QVBoxLayout(this);
    layout->setContentsMargins(10, 10, 10, 10);
    layout->addWidget(textBrowser_);

    timer_->setInterval(500);
    connect(timer_, &QTimer::timeout, this, &R8ArcMonitorWidget::onRefreshTick);
}

R8ArcMonitorWidget::~R8ArcMonitorWidget() {
    stopMonitor();
}

core::R8ArcOpenResult R8ArcMonitorWidget::openMonitor() {
    const core::R8ArcOpenResult res = controller_.open();
    if (res.error != 0) {
        // NEVER call exit(0)! Display non-fatal error status and alert cleanly.
        textBrowser_->setPlainText(
            QStringLiteral("ARC Monitor unavailable (%1): %2")
                .arg(QString::fromStdString(res.status),
                     QString::fromStdString(res.dialogMessage)));
        maybeShowWarning(this, suppressDialogs_,
                         QString::fromStdString(res.dialogTitle),
                         QString::fromStdString(res.dialogMessage),
                         lastDialogTitle_, lastDialogMessage_);
        return res;
    }
    timer_->start(500);
    return res;
}

core::R8ArcRefreshResult R8ArcMonitorWidget::pollOnce(std::int64_t nowNs) {
    const core::R8ArcRefreshResult res = controller_.refresh(0, nowNs);
    if (res.error == 0) {
        textBrowser_->setPlainText(QString::fromStdString(res.formattedText));
    }
    return res;
}

void R8ArcMonitorWidget::stopMonitor() {
    if (timer_ && timer_->isActive()) timer_->stop();
    controller_.close();
}

void R8ArcMonitorWidget::closeEvent(QCloseEvent *event) {
    stopMonitor();
    QWidget::closeEvent(event);
}

void R8ArcMonitorWidget::onRefreshTick() {
    static QElapsedTimer wall;
    if (!wall.isValid()) wall.start();
    (void)pollOnce(wall.nsecsElapsed());
}

// ===========================================================================
// Body 2: R8CryoCoolerWidget
// ===========================================================================
R8CryoCoolerWidget::R8CryoCoolerWidget(core::R8CryoTransport *transport,
                                       core::R8CryoCrcMode crcMode,
                                       bool verifyRxCrc, QWidget *parent)
    : QWidget(parent),
      controller_(transport, crcMode, verifyRxCrc),
      checkBox_(new QCheckBox(QStringLiteral("Real-time Telemetry"), this)),
      checkBox2_(new QCheckBox(QStringLiteral("Enable Cryo"), this)),
      checkBox3_(new QCheckBox(QStringLiteral("Unregulated"), this)),
      comboBox_(new QComboBox(this)),
      comboBox2_(new QComboBox(this)),
      pushButton_(new QPushButton(QStringLiteral("Apply Settings"), this)),
      statusLabel_(new QLabel(QStringLiteral("Device not connected"), this)),
      monitorTimer_(new QTimer(this)),
      heartbeatTimer_(new QTimer(this)),
      suppressDialogs_(false) {
    setObjectName(QStringLiteral("intel_cryo_cooler"));
    setWindowTitle(QStringLiteral("Cryo Cooler"));

    checkBox_->setObjectName(QStringLiteral("checkBox"));
    checkBox2_->setObjectName(QStringLiteral("checkBox_2"));
    checkBox3_->setObjectName(QStringLiteral("checkBox_3"));
    comboBox_->setObjectName(QStringLiteral("comboBox"));
    comboBox2_->setObjectName(QStringLiteral("comboBox_2"));
    pushButton_->setObjectName(QStringLiteral("pushButton"));

    comboBox_->addItems({QStringLiteral("Disabled"), QStringLiteral("Enabled")});
    comboBox2_->addItems({QStringLiteral("Digital"), QStringLiteral("Thermistor")});

    QHBoxLayout *root = new QHBoxLayout(this);

    // Column 1: 16 Monitor telemetry rows
    QGroupBox *monBox = new QGroupBox(QStringLiteral("Monitor"), this);
    QFormLayout *monForm = new QFormLayout(monBox);
    const auto &telNames = core::r8CryoTelemetryFieldNames();
    for (std::size_t i = 0; i < 16; ++i) {
        telemetryValues_[i] = new QLabel(QString::fromLatin1(telNames[i]), monBox);
        monForm->addRow(QString::fromLatin1(telNames[i]), telemetryValues_[i]);
    }
    root->addWidget(monBox);

    // Column 2: 18 Heartbeat Status rows
    QGroupBox *stBox = new QGroupBox(QStringLiteral("Status"), this);
    QFormLayout *stForm = new QFormLayout(stBox);
    const auto &hbNames = core::r8CryoHeartbeatFlagNames();
    for (std::size_t i = 0; i < 18; ++i) {
        heartbeatValues_[i] = new QLabel(QStringLiteral("false"), stBox);
        stForm->addRow(QString::fromLatin1(hbNames[i]), heartbeatValues_[i]);
    }
    root->addWidget(stBox);

    // Column 3: Mode checkboxes + 9 Settings controls
    QWidget *rightCol = new QWidget(this);
    QVBoxLayout *rightLayout = new QVBoxLayout(rightCol);
    rightLayout->addWidget(statusLabel_);
    rightLayout->addWidget(checkBox_);
    rightLayout->addWidget(checkBox2_);
    rightLayout->addWidget(checkBox3_);

    static const char *kSettingLabels[7] = {
        "TEC Power Level", "PID Point Offset ", "P Coef", "I Coef",
        "D Coef", "Target CPU Temp", "Thermistor Coef"
    };
    static const char *kSettingObjNames[7] = {
        "lineEdit", "lineEdit_2", "lineEdit_3", "lineEdit_4",
        "lineEdit_5", "lineEdit_6", "lineEdit_7"
    };
    QFormLayout *setForm = new QFormLayout();
    for (std::size_t i = 0; i < 7; ++i) {
        settingEdits_[i] = new QLineEdit(rightCol);
        settingEdits_[i]->setObjectName(QString::fromLatin1(kSettingObjNames[i]));
        setForm->addRow(QString::fromLatin1(kSettingLabels[i]), settingEdits_[i]);
    }
    settingEdits_[0]->setText(QStringLiteral("0"));
    settingEdits_[1]->setText(QStringLiteral("0.000"));
    settingEdits_[2]->setText(QStringLiteral("100.000"));
    settingEdits_[3]->setText(QStringLiteral("1.000"));
    settingEdits_[4]->setText(QStringLiteral("0.000"));
    settingEdits_[5]->setText(QStringLiteral("20.000")); // exact ctor default
    settingEdits_[6]->setText(QStringLiteral("1.000"));
    setForm->addRow(QStringLiteral("Low Power Mode"), comboBox_);
    setForm->addRow(QStringLiteral("Temp Sensor Mode"), comboBox2_);
    rightLayout->addLayout(setForm);
    rightLayout->addWidget(pushButton_);
    rightLayout->addStretch();
    root->addWidget(rightCol);

    monitorTimer_->setInterval(500);
    heartbeatTimer_->setInterval(2000);
    connect(monitorTimer_, &QTimer::timeout, this, &R8CryoCoolerWidget::onMonitorTick);
    connect(heartbeatTimer_, &QTimer::timeout, this, &R8CryoCoolerWidget::onHeartbeatTick);
    connect(checkBox_, &QCheckBox::toggled, this, &R8CryoCoolerWidget::onRealtimeToggled);
    connect(checkBox2_, &QCheckBox::toggled, this, &R8CryoCoolerWidget::onEnableCryoToggled);
    connect(pushButton_, &QPushButton::clicked, this, &R8CryoCoolerWidget::onApplyClicked);

    updateControlsEnabled();
}

R8CryoCoolerWidget::~R8CryoCoolerWidget() {
    disconnectPort();
}

int R8CryoCoolerWidget::connectPort(const QString &port) {
    const int rc = controller_.connect(port.toStdString());
    if (rc == 0) {
        statusLabel_->setText(QStringLiteral("Connected (%1)").arg(port));
    } else {
        statusLabel_->setText(QStringLiteral("Device not connected"));
    }
    updateControlsEnabled();
    return rc;
}

void R8CryoCoolerWidget::disconnectPort() {
    if (monitorTimer_ && monitorTimer_->isActive()) monitorTimer_->stop();
    if (heartbeatTimer_ && heartbeatTimer_->isActive()) heartbeatTimer_->stop();
    controller_.disconnect();
    statusLabel_->setText(QStringLiteral("Device not connected"));
    updateControlsEnabled();
}

int R8CryoCoolerWidget::pollTelemetryOnce() {
    core::R8CryoTelemetry t;
    const int rc = controller_.pollTelemetry(t);
    if (rc == 0) {
        applyTelemetryToUi(t);
    } else {
        statusLabel_->setText(QStringLiteral("Telemetry error (%1)").arg(rc));
    }
    return rc;
}

int R8CryoCoolerWidget::pollHeartbeatOnce() {
    std::uint32_t bits = 0;
    std::array<bool, 18> flags;
    const int rc = controller_.pollHeartbeat(bits, flags);
    if (rc == 0) {
        for (std::size_t i = 0; i < 18; ++i) {
            heartbeatValues_[i]->setText(flags[i] ? QStringLiteral("true") : QStringLiteral("false"));
        }
    }
    return rc;
}

QLabel *R8CryoCoolerWidget::telemetryValueLabel(std::size_t idx) const {
    return (idx < telemetryValues_.size()) ? telemetryValues_[idx] : nullptr;
}

QLabel *R8CryoCoolerWidget::heartbeatValueLabel(std::size_t idx) const {
    return (idx < heartbeatValues_.size()) ? heartbeatValues_[idx] : nullptr;
}

QLineEdit *R8CryoCoolerWidget::settingLineEdit(std::size_t idx) const {
    return (idx < settingEdits_.size()) ? settingEdits_[idx] : nullptr;
}

void R8CryoCoolerWidget::closeEvent(QCloseEvent *event) {
    disconnectPort();
    QWidget::closeEvent(event);
}

void R8CryoCoolerWidget::updateControlsEnabled() {
    const bool ok = controller_.isConnected();
    checkBox_->setEnabled(ok);
    checkBox2_->setEnabled(ok);
    checkBox3_->setEnabled(ok);
    pushButton_->setEnabled(ok);
}

void R8CryoCoolerWidget::applyTelemetryToUi(const core::R8CryoTelemetry &t) {
    telemetryValues_[0]->setText(QString::number(t.hwVersion));
    telemetryValues_[1]->setText(QString::fromStdString(t.fwVersion));
    telemetryValues_[2]->setText(QString::number(t.tecTempC, 'f', 2));
    telemetryValues_[3]->setText(QString::number(t.pcbTempC, 'f', 2));
    telemetryValues_[4]->setText(QString::number(t.humidityPct, 'f', 2));
    telemetryValues_[5]->setText(QString::number(t.dewPointTempC, 'f', 2));
    telemetryValues_[6]->setText(QString::number(t.tecVoltageV, 'f', 3));
    telemetryValues_[7]->setText(QString::number(t.tecCurrentA, 'f', 3));
    telemetryValues_[8]->setText(QString::number(t.thermistorCoef, 'f', 3));
    telemetryValues_[9]->setText(QString::number(t.powerLevel));
    telemetryValues_[10]->setText(t.lowPowerMode ? QStringLiteral("Enabled") : QStringLiteral("Disabled"));
    telemetryValues_[11]->setText(t.tempSensorMode ? QStringLiteral("Thermistor") : QStringLiteral("Digital"));
    telemetryValues_[12]->setText(QString::number(t.pidPointOffset, 'f', 3));
    telemetryValues_[13]->setText(QString::number(t.pCoef, 'f', 3));
    telemetryValues_[14]->setText(QString::number(t.iCoef, 'f', 3));
    telemetryValues_[15]->setText(QString::number(t.dCoef, 'f', 3));

    for (std::size_t i = 0; i < 18; ++i) {
        heartbeatValues_[i]->setText(
            t.heartbeatFlags[i] ? QStringLiteral("true") : QStringLiteral("false"));
    }
}

void R8CryoCoolerWidget::onRealtimeToggled(bool checked) {
    if (controller_.setRealtimeTelemetry(checked) == 0 && checked) {
        monitorTimer_->start(500);
    } else {
        monitorTimer_->stop();
    }
}

void R8CryoCoolerWidget::onEnableCryoToggled(bool checked) {
    if (controller_.setEnableCryo(checked) == 0 && checked) {
        heartbeatTimer_->start(2000);
    } else {
        heartbeatTimer_->stop();
    }
}

void R8CryoCoolerWidget::onApplyClicked() {
    // Matches verified raw-ELF behavior (#60): checkBox_3 (Unregulated) is
    // evaluated inside on_pushButton_clicked!
    if (checkBox3_->isChecked()) {
        const int rc = controller_.setUnregulated(true);
        if (rc == 0) {
            statusLabel_->setText(QStringLiteral("Unregulated preset applied"));
            maybeShowInfo(this, suppressDialogs_, QStringLiteral("Cryo Cooler"),
                          QStringLiteral("Unregulated Applied!"), lastDialogMessage_);
        } else {
            statusLabel_->setText(QStringLiteral("Unregulated error (%1)").arg(rc));
        }
        return;
    }

    bool ok0 = false, ok1 = false, ok2 = false, ok3 = false, ok4 = false, ok5 = false, ok6 = false;
    core::R8CryoSettings s;
    s.powerLevel = settingEdits_[0]->text().toUInt(&ok0);
    s.setpointOffset = settingEdits_[1]->text().toFloat(&ok1);
    s.pCoef = settingEdits_[2]->text().toFloat(&ok2);
    s.iCoef = settingEdits_[3]->text().toFloat(&ok3);
    s.dCoef = settingEdits_[4]->text().toFloat(&ok4);
    s.targetCpuTemp = settingEdits_[5]->text().toFloat(&ok5);
    s.thermistorCoef = settingEdits_[6]->text().toFloat(&ok6);
    s.lowPowerMode = static_cast<std::uint32_t>(comboBox_->currentIndex() > 0 ? 1 : 0);
    s.tempSensorMode = static_cast<std::uint32_t>(comboBox2_->currentIndex() > 0 ? 1 : 0);

    if (!ok0 || !ok1 || !ok2 || !ok3 || !ok4 || !ok5 || !ok6) {
        QString dummyTitle;
        statusLabel_->setText(QStringLiteral("Invalid numeric setting"));
        maybeShowWarning(this, suppressDialogs_, QStringLiteral("Error"),
                         QStringLiteral("Invalid Cryo setting"), dummyTitle, lastDialogMessage_);
        return;
    }

    const int rc = controller_.applySettings(s);
    if (rc == 0) {
        statusLabel_->setText(QStringLiteral("Settings applied"));
        maybeShowInfo(this, suppressDialogs_, QStringLiteral("Cryo Cooler"),
                      QStringLiteral("Applied!"), lastDialogMessage_);
    } else {
        QString dummyTitle;
        statusLabel_->setText(QStringLiteral("Apply failed (%1)").arg(rc));
        maybeShowWarning(this, suppressDialogs_, QStringLiteral("Error"),
                         QStringLiteral("Apply failed"), dummyTitle, lastDialogMessage_);
    }
}

void R8CryoCoolerWidget::onMonitorTick() { (void)pollTelemetryOnce(); }
void R8CryoCoolerWidget::onHeartbeatTick() { (void)pollHeartbeatOnce(); }

// ===========================================================================
// Body 3: R8DramRgbWidget
// ===========================================================================
R8DramRgbWidget::R8DramRgbWidget(core::R8SmbusI2cTransport *bus, core::R8Clock *clock,
                                 core::R8DramRgbPreambleMode preambleMode, QWidget *parent)
    : QWidget(parent),
      controller_(bus, clock, preambleMode),
      comboBox_(new QComboBox(this)),
      redSlider_(new QSlider(Qt::Horizontal, this)),
      greenSlider_(new QSlider(Qt::Horizontal, this)),
      blueSlider_(new QSlider(Qt::Horizontal, this)),
      redValLabel_(new QLabel(QStringLiteral("255"), this)),
      greenValLabel_(new QLabel(QStringLiteral("0"), this)),
      blueValLabel_(new QLabel(QStringLiteral("0"), this)),
      previewFrame_(new QFrame(this)),
      randomButton_(new QPushButton(QStringLiteral("Random"), this)),
      comboBox2_(new QComboBox(this)),
      applyButton_(new QPushButton(QStringLiteral("Apply"), this)),
      statusLabel_(new QLabel(QStringLiteral("Ready"), this)),
      animTimer_(new QTimer(this)),
      suppressDialogs_(false) {
    setObjectName(QStringLiteral("dimm_rgb"));
    setWindowTitle(QStringLiteral("DRAM RGB"));
    resize(529, 270);

    comboBox_->setObjectName(QStringLiteral("comboBox"));
    redSlider_->setObjectName(QStringLiteral("horizontalSlider"));
    greenSlider_->setObjectName(QStringLiteral("horizontalSlider_2"));
    blueSlider_->setObjectName(QStringLiteral("horizontalSlider_3"));
    redValLabel_->setObjectName(QStringLiteral("label_4"));
    greenValLabel_->setObjectName(QStringLiteral("label_5"));
    blueValLabel_->setObjectName(QStringLiteral("label_6"));
    previewFrame_->setObjectName(QStringLiteral("frame"));
    randomButton_->setObjectName(QStringLiteral("pushButton"));
    comboBox2_->setObjectName(QStringLiteral("comboBox_2"));
    applyButton_->setObjectName(QStringLiteral("pushButton_2"));

    redSlider_->setRange(0, 255);
    greenSlider_->setRange(0, 255);
    blueSlider_->setRange(0, 255);
    redSlider_->setValue(255);
    greenSlider_->setValue(0);
    blueSlider_->setValue(0);

    previewFrame_->setFrameShape(QFrame::Box);
    previewFrame_->setFrameShadow(QFrame::Raised);
    previewFrame_->setMinimumSize(120, 80);

    comboBox2_->addItems({
        QStringLiteral("Dark"),
        QStringLiteral("Static"),
        QStringLiteral("Static Pulsate"),
        QStringLiteral("Running Random")
    });

    QGridLayout *grid = new QGridLayout(this);
    grid->addWidget(comboBox_, 0, 0, 1, 2);
    grid->addWidget(randomButton_, 0, 3);
    grid->addWidget(new QLabel(QStringLiteral("Red"), this), 1, 0);
    grid->addWidget(redSlider_, 1, 1);
    grid->addWidget(redValLabel_, 1, 2);
    grid->addWidget(previewFrame_, 1, 3, 3, 1);
    grid->addWidget(new QLabel(QStringLiteral("Green"), this), 2, 0);
    grid->addWidget(greenSlider_, 2, 1);
    grid->addWidget(greenValLabel_, 2, 2);
    grid->addWidget(new QLabel(QStringLiteral("Blue"), this), 3, 0);
    grid->addWidget(blueSlider_, 3, 1);
    grid->addWidget(blueValLabel_, 3, 2);
    grid->addWidget(comboBox2_, 4, 0, 1, 3);
    grid->addWidget(applyButton_, 4, 3);
    grid->addWidget(statusLabel_, 5, 0, 1, 4);

    animTimer_->setInterval(50);
    connect(redSlider_, &QSlider::valueChanged, this, &R8DramRgbWidget::onColorSliderChanged);
    connect(greenSlider_, &QSlider::valueChanged, this, &R8DramRgbWidget::onColorSliderChanged);
    connect(blueSlider_, &QSlider::valueChanged, this, &R8DramRgbWidget::onColorSliderChanged);
    connect(randomButton_, &QPushButton::clicked, this, &R8DramRgbWidget::onRandomClicked);
    connect(applyButton_, &QPushButton::clicked, this, &R8DramRgbWidget::onApplyClicked);
    connect(animTimer_, &QTimer::timeout, this, &R8DramRgbWidget::onAnimationTick);

    updateColorPreview();
}

R8DramRgbWidget::~R8DramRgbWidget() {
    stopAnimation();
}

core::R8DramRgbProbeResult R8DramRgbWidget::probeAndPopulate() {
    comboBox_->clear();
    const core::R8DramRgbProbeResult res = controller_.probeSlots();
    if (res.error != 0) {
        QString dummyTitle;
        const QString msg = res.dialogMessage.empty()
                                ? QStringLiteral("SMBus probe fault")
                                : QString::fromStdString(res.dialogMessage);
        statusLabel_->setText(msg);
        maybeShowWarning(this, suppressDialogs_, QStringLiteral("Error"), msg,
                         dummyTitle, lastDialogMessage_);
        applyButton_->setEnabled(false);
        return res;
    }
    const auto labels = controller_.targetLabels();
    for (std::size_t i = 0; i < labels.size(); ++i) {
        comboBox_->addItem(QString::fromStdString(labels[i]));
    }
    applyButton_->setEnabled(true);
    statusLabel_->setText(QStringLiteral("Found %1 DIMM RGB slot(s)").arg(res.dimmSlots.size()));
    return res;
}

int R8DramRgbWidget::stepAnimationOnce() {
    const int rc = controller_.stepAnimation();
    if (rc != 0) {
        stopAnimation();
        statusLabel_->setText(QStringLiteral("Animation stopped on SMBus error (%1)").arg(rc));
    }
    return rc;
}

void R8DramRgbWidget::stopAnimation() {
    if (animTimer_ && animTimer_->isActive()) animTimer_->stop();
    controller_.stopAnimation();
}

void R8DramRgbWidget::closeEvent(QCloseEvent *event) {
    // Fixes original ELF empty closeEvent bug: stop & clean animation timer immediately!
    stopAnimation();
    QWidget::closeEvent(event);
}

void R8DramRgbWidget::updateColorPreview() {
    const int r = redSlider_->value();
    const int g = greenSlider_->value();
    const int b = blueSlider_->value();
    redValLabel_->setText(QString::number(r));
    greenValLabel_->setText(QString::number(g));
    blueValLabel_->setText(QString::number(b));
    previewFrame_->setStyleSheet(
        QStringLiteral("background-color: rgb(%1, %2, %3);").arg(r).arg(g).arg(b));
}

void R8DramRgbWidget::onColorSliderChanged() { updateColorPreview(); }

void R8DramRgbWidget::onRandomClicked() {
    redSlider_->setValue(std::rand() % 256);
    greenSlider_->setValue(std::rand() % 256);
    blueSlider_->setValue(std::rand() % 256);
}

void R8DramRgbWidget::onApplyClicked() {
    stopAnimation();
    const int idx = comboBox_->currentIndex();
    const int target = (idx < 0 || static_cast<std::size_t>(idx) >= controller_.dimmSlots().size()) ? -1 : idx;
    const auto mode = static_cast<core::R8DramRgbMode>(comboBox2_->currentIndex());
    const core::R8DramRgbLed color(static_cast<std::uint8_t>(redSlider_->value()),
                                   static_cast<std::uint8_t>(greenSlider_->value()),
                                   static_cast<std::uint8_t>(blueSlider_->value()));
    const int rc = controller_.applyMode(target, mode, color);
    if (rc != 0) {
        statusLabel_->setText(QStringLiteral("Apply error (%1)").arg(rc));
        return;
    }
    if (controller_.animationActive()) {
        animTimer_->start(50);
    }
    statusLabel_->setText(QStringLiteral("Applied mode %1").arg(comboBox2_->currentText()));
}

void R8DramRgbWidget::onAnimationTick() { (void)stepAnimationOnce(); }

// ===========================================================================
// Body 4: R8SerialMonWidget
// ===========================================================================
R8SerialMonWidget::R8SerialMonWidget(core::R8SerialTransport *transport, QWidget *parent)
    : QWidget(parent),
      controller_(transport),
      textBrowser_(new QTextBrowser(this)),
      portCombo_(new QComboBox(this)),
      txBaudEdit_(new QLineEdit(QStringLiteral("2000000"), this)),
      rxBaudEdit_(new QLineEdit(QStringLiteral("8000000"), this)),
      dataEdit_(new QLineEdit(this)),
      sendButton_(new QPushButton(QStringLiteral("Send"), this)),
      modeCombo_(new QComboBox(this)),
      applyButton_(new QPushButton(QStringLiteral("Apply"), this)),
      saveLogButton_(new QPushButton(QStringLiteral("Save Log"), this)),
      clearButton_(new QPushButton(QStringLiteral("Clear"), this)),
      pauseCheckBox_(new QCheckBox(QStringLiteral("Pause"), this)),
      statusLabel_(new QLabel(QStringLiteral("Ready"), this)),
      rxTimer_(new QTimer(this)),
      browseTimer_(new QTimer(this)),
      suppressDialogs_(false),
      lastSlewSampleCount_(0),
      lastApplyError_(0) {
    setObjectName(QStringLiteral("serial_mon"));
    setWindowTitle(QStringLiteral("Serial"));
    resize(602, 888);

    textBrowser_->setObjectName(QStringLiteral("textBrowser"));
    portCombo_->setObjectName(QStringLiteral("comboBox"));
    txBaudEdit_->setObjectName(QStringLiteral("lineEdit_3"));
    rxBaudEdit_->setObjectName(QStringLiteral("lineEdit"));
    dataEdit_->setObjectName(QStringLiteral("lineEdit_2"));
    sendButton_->setObjectName(QStringLiteral("pushButton"));
    modeCombo_->setObjectName(QStringLiteral("comboBox_2"));
    applyButton_->setObjectName(QStringLiteral("pushButton_2"));
    saveLogButton_->setObjectName(QStringLiteral("pushButton_3"));
    clearButton_->setObjectName(QStringLiteral("pushButton_4"));
    pauseCheckBox_->setObjectName(QStringLiteral("checkBox"));

    modeCombo_->addItems({
        QStringLiteral("Record"),
        QStringLiteral("SVI Decode"),
        QStringLiteral("Slew Rate")
    });

    QVBoxLayout *root = new QVBoxLayout(this);
    QHBoxLayout *topRow = new QHBoxLayout();
    topRow->addWidget(new QLabel(QStringLiteral("Port"), this));
    topRow->addWidget(portCombo_);
    topRow->addWidget(new QLabel(QStringLiteral("TX Baud Rate"), this));
    topRow->addWidget(txBaudEdit_);
    topRow->addWidget(new QLabel(QStringLiteral("RX Baud Rate"), this));
    topRow->addWidget(rxBaudEdit_);
    root->addLayout(topRow);

    root->addWidget(textBrowser_, 1);

    QHBoxLayout *sendRow = new QHBoxLayout();
    sendRow->addWidget(new QLabel(QStringLiteral("Data"), this));
    sendRow->addWidget(dataEdit_, 1);
    sendRow->addWidget(sendButton_);
    root->addLayout(sendRow);

    QHBoxLayout *modeRow = new QHBoxLayout();
    modeRow->addWidget(modeCombo_, 1);
    modeRow->addWidget(applyButton_);
    modeRow->addWidget(saveLogButton_);
    modeRow->addWidget(clearButton_);
    modeRow->addWidget(pauseCheckBox_);
    root->addLayout(modeRow);
    root->addWidget(statusLabel_);

    rxTimer_->setInterval(1);
    browseTimer_->setInterval(100);
    connect(portCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &R8SerialMonWidget::onPortChanged);
    connect(txBaudEdit_, &QLineEdit::textChanged, this, &R8SerialMonWidget::onTxBaudChanged);
    connect(rxBaudEdit_, &QLineEdit::textChanged, this, &R8SerialMonWidget::onRxBaudChanged);
    connect(sendButton_, &QPushButton::clicked, this, &R8SerialMonWidget::onSendClicked);
    connect(applyButton_, &QPushButton::clicked, this, &R8SerialMonWidget::onApplyClicked);
    connect(saveLogButton_, &QPushButton::clicked, this, &R8SerialMonWidget::onSaveLogClicked);
    connect(clearButton_, &QPushButton::clicked, this, &R8SerialMonWidget::onClearClicked);
    connect(pauseCheckBox_, &QCheckBox::toggled, this, &R8SerialMonWidget::onPauseToggled);
    connect(rxTimer_, &QTimer::timeout, this, &R8SerialMonWidget::onRxTick);
    connect(browseTimer_, &QTimer::timeout, this, &R8SerialMonWidget::onBrowseTick);
}

R8SerialMonWidget::~R8SerialMonWidget() {
    if (rxTimer_) rxTimer_->stop();
    if (browseTimer_) browseTimer_->stop();
    controller_.shutdown();
}

int R8SerialMonWidget::initializeMonitor() {
    const int rc = controller_.initialize();
    portCombo_->blockSignals(true);
    portCombo_->clear();
    const auto &ports = controller_.availablePorts();
    for (std::size_t i = 0; i < ports.size(); ++i) {
        portCombo_->addItem(QString::fromStdString(ports[i]));
    }
    portCombo_->blockSignals(false);
    if (ports.empty()) {
        statusLabel_->setText(QStringLiteral("No COM ports (port=0xFF)"));
    } else {
        statusLabel_->setText(QStringLiteral("Opened %1").arg(QString::fromStdString(ports[0])));
    }
    return rc;
}

void R8SerialMonWidget::pollReceiveOnce() {
    (void)controller_.pollReceive();
    if (!controller_.isPaused()) {
        textBrowser_->setPlainText(QString::fromStdString(controller_.logText()));
    }
}

void R8SerialMonWidget::closeEvent(QCloseEvent *event) {
    // Cleanly stop timers and disconnect ALL signals (including lineEdit_3!).
    rxTimer_->stop();
    browseTimer_->stop();
    disconnect(txBaudEdit_, nullptr, this, nullptr);
    disconnect(rxBaudEdit_, nullptr, this, nullptr);
    disconnect(portCombo_, nullptr, this, nullptr);
    controller_.shutdown();
    QWidget::closeEvent(event);
}

void R8SerialMonWidget::onPortChanged(int index) { (void)controller_.selectPort(index); }
void R8SerialMonWidget::onTxBaudChanged(const QString &text) { (void)controller_.setTxBaudText(text.toStdString()); }
void R8SerialMonWidget::onRxBaudChanged(const QString &text) { (void)controller_.setRxBaudText(text.toStdString()); }

void R8SerialMonWidget::onSendClicked() {
    const int rc = controller_.sendText(dataEdit_->text().toStdString());
    statusLabel_->setText(rc == 0 ? QStringLiteral("Sent") : QStringLiteral("Send error (%1)").arg(rc));
}

void R8SerialMonWidget::onApplyClicked() {
    lastApplyError_ = 0;
    const int mode = modeCombo_->currentIndex();
    if (mode == static_cast<int>(core::R8SerialApplyMode::Record)) {
        const auto rec = controller_.runRecord();
        lastApplyError_ = rec.error;
        if (rec.error == 0) {
            lastRecordCsv_ = QString::fromStdString(rec.recordCsv);
            maybeShowInfo(this, suppressDialogs_, QStringLiteral("Apply"),
                          QString::fromStdString(rec.dialogMessage), lastDialogMessage_);
            statusLabel_->setText(QStringLiteral("record.csv captured (%1 samples)").arg(rec.sampleCount));
        } else {
            statusLabel_->setText(QStringLiteral("Record failed (%1)").arg(rec.error));
        }
    } else if (mode == static_cast<int>(core::R8SerialApplyMode::SviDecode)) {
        const auto svi = controller_.runSviDecode(sviDecodeInput_.toStdString());
        lastApplyError_ = svi.error;
        if (svi.error == 0) {
            lastSviResultsCsv_ = QString::fromStdString(svi.sviResultsCsv);
            maybeShowInfo(this, suppressDialogs_, QStringLiteral("Apply"),
                          QString::fromStdString(svi.dialogMessage), lastDialogMessage_);
            statusLabel_->setText(QStringLiteral("SVI decoded %1 packet(s)").arg(svi.packets.size()));
        } else {
            QString dummy;
            maybeShowWarning(this, suppressDialogs_, QStringLiteral("Error"),
                             QStringLiteral("Empty or invalid decode.csv"), dummy, lastDialogMessage_);
            statusLabel_->setText(QStringLiteral("SVI Decode failed (%1)").arg(svi.error));
        }
    } else if (mode == static_cast<int>(core::R8SerialApplyMode::SlewRate)) {
        const auto slew = controller_.runSlewRate();
        lastApplyError_ = slew.error;
        lastSlewSampleCount_ = slew.samples.size();
        if (slew.error == 0) {
            statusLabel_->setText(QStringLiteral("Slew Rate decoded %1 point(s)").arg(slew.samples.size()));
        } else {
            QString dummy;
            maybeShowWarning(this, suppressDialogs_, QStringLiteral("Error"),
                             QString::fromStdString(slew.detail), dummy, lastDialogMessage_);
            statusLabel_->setText(QStringLiteral("Slew Rate failed (%1)").arg(slew.error));
        }
    }
}

void R8SerialMonWidget::onSaveLogClicked() {
    std::string dlg;
    lastSavedLog_ = QString::fromStdString(controller_.buildSaveLogContent(dlg));
    maybeShowInfo(this, suppressDialogs_, QStringLiteral("Apply"),
                  QString::fromStdString(dlg), lastDialogMessage_);
}

void R8SerialMonWidget::onClearClicked() {
    controller_.clearLog();
    textBrowser_->clear();
}

void R8SerialMonWidget::onPauseToggled(bool checked) { controller_.setPaused(checked); }
void R8SerialMonWidget::onRxTick() { (void)controller_.pollReceive(); }
void R8SerialMonWidget::onBrowseTick() {
    if (!controller_.isPaused()) {
        textBrowser_->setPlainText(QString::fromStdString(controller_.logText()));
    }
}

// ===========================================================================
// Body 5: R8WheaMonitorWidget
// ===========================================================================
R8WheaMonitorWidget::R8WheaMonitorWidget(core::R8WheaLogSource *source, QWidget *parent)
    : QWidget(parent),
      controller_(source),
      textBrowser_(new QTextBrowser(this)),
      pollTimer_(new QTimer(this)) {
    setObjectName(QStringLiteral("whea_monitor"));
    setWindowTitle(QStringLiteral("WHEA Monitor"));
    resize(431, 444);

    textBrowser_->setObjectName(QStringLiteral("textBrowser"));
    QFont f = textBrowser_->font();
    f.setPointSize(9);
    textBrowser_->setFont(f);

    QVBoxLayout *layout = new QVBoxLayout(this);
    layout->setContentsMargins(10, 10, 10, 10);
    layout->addWidget(textBrowser_);

    pollTimer_->setInterval(10000);
    connect(pollTimer_, &QTimer::timeout, this, &R8WheaMonitorWidget::onPollTick);
}

R8WheaMonitorWidget::~R8WheaMonitorWidget() {
    stopPolling();
}

core::R8WheaReport R8WheaMonitorWidget::pollNow() {
    lastReport_ = controller_.poll();
    textBrowser_->setPlainText(QString::fromStdString(lastReport_.formattedText));
    return lastReport_;
}

void R8WheaMonitorWidget::startPolling() { pollTimer_->start(10000); }
void R8WheaMonitorWidget::stopPolling() { if (pollTimer_ && pollTimer_->isActive()) pollTimer_->stop(); }

void R8WheaMonitorWidget::closeEvent(QCloseEvent *event) {
    stopPolling();
    QWidget::closeEvent(event);
}

void R8WheaMonitorWidget::onPollTick() { (void)pollNow(); }

// ===========================================================================
// Body 6: R8ForceSensorCanvas + R8ForceSensorCompatWidget
// ===========================================================================
R8ForceSensorCanvas::R8ForceSensorCanvas(const core::R8ForceSensorDispatchSpec &spec, QWidget *parent)
    : QWidget(parent),
      spec_(spec),
      overlayValues_(spec.overlayVectorSize, 0) {
    setMinimumSize(spec.windowWidth - 40, 420);
}

void R8ForceSensorCanvas::setSamples(const std::vector<core::R8ForceSensorZoneSample> &samples) {
    samples_ = samples;
    overlayValues_.assign(spec_.overlayVectorSize, 0);
    const std::size_t n = (samples.size() < overlayValues_.size()) ? samples.size() : overlayValues_.size();
    for (std::size_t i = 0; i < n; ++i) {
        overlayValues_[i] = (spec_.protocol == core::R8ForceSensorProtocol::Legacy4ZoneEcPage3)
                                ? samples[i].gfPerCm2
                                : static_cast<std::int64_t>(samples[i].percent);
    }
    update();
}

void R8ForceSensorCanvas::paintEvent(QPaintEvent *) {
    QPainter painter(this);
    const QRect plotArea = rect().adjusted(40, 20, -20, -30);

    // Exact vertical background gradient matching Old vs New ELF
    QLinearGradient grad(plotArea.topLeft(), plotArea.bottomLeft());
    if (spec_.protocol == core::R8ForceSensorProtocol::Legacy4ZoneEcPage3) {
        grad.setColorAt(0.00, QColor(0xFF, 0x00, 0x00));
        grad.setColorAt(0.25, QColor(0xFF, 0x55, 0x55));
        grad.setColorAt(0.36, QColor(0xF0, 0x90, 0x99));
        grad.setColorAt(0.76, QColor(0x00, 0xAA, 0xFF));
        grad.setColorAt(1.00, QColor(0x00, 0x00, 0xFF));
    } else {
        grad.setColorAt(0.00, QColor(0xFF, 0x00, 0x00));
        grad.setColorAt(0.25, QColor(0xF0, 0x90, 0x99));
        grad.setColorAt(0.2501, QColor(0xFF, 0x55, 0x55));
        grad.setColorAt(0.75, QColor(0x00, 0xAA, 0xFF));
        grad.setColorAt(1.00, QColor(0x00, 0x00, 0xFF));
    }
    painter.fillRect(plotArea, grad);

    // Bars + overlay text (Arial 10pt Bold, Qt::white verified in #57/#60!)
    const std::size_t count = spec_.zoneCount;
    if (count > 0 && plotArea.width() > 0 && plotArea.height() > 0) {
        const double slotW = static_cast<double>(plotArea.width()) / static_cast<double>(count);
        const double barW = slotW * 0.55;
        QFont labelFont(QStringLiteral("Arial"), 10, QFont::Bold);
        for (std::size_t i = 0; i < count; ++i) {
            const int pct = (i < samples_.size()) ? samples_[i].percent : 0;
            const int clamped = pct < 0 ? 0 : (pct > 100 ? 100 : pct);
            const auto rgb = (i < samples_.size())
                                 ? samples_[i].color
                                 : core::r8ForceSensorWarmthColor(spec_.protocol, clamped);
            // BUG-12: core::r8ForceSensorWarmthColor already applies lighter(108).
            const QColor barColor(rgb.r, rgb.g, rgb.b);
            const double cx = plotArea.left() + (static_cast<double>(i) + 0.5) * slotW;
            const double h = static_cast<double>(plotArea.height()) * (static_cast<double>(clamped) / 100.0);
            const double topY = plotArea.bottom() - h;
            const QRectF barRect(cx - barW * 0.5, topY, barW, h);
            painter.fillRect(barRect, barColor);

            painter.setFont(labelFont);
            painter.setPen(QColor(Qt::white));
            const QString zoneName = (i < spec_.zoneNames.size())
                                         ? QString::fromStdString(spec_.zoneNames[i])
                                         : QString();
            const QString valStr = QString::number(overlayValues_[i]) + QString::fromLatin1(spec_.unitSuffix);
            painter.drawText(QPointF(cx - 28.0, topY - 25.0), zoneName);
            painter.drawText(QPointF(cx - 28.0, topY - 12.0), valStr);
        }
    }

    // 5 Foreground guide lines: solid 1px Qt::white + Bold label at (left+5, y-2) (#57/#60)
    const QColor guideColor(Qt::white);
    QPen guidePen(guideColor);
    guidePen.setWidth(1);
    painter.setPen(guidePen);
    QFont fgFont = painter.font();
    fgFont.setWeight(QFont::Bold);
    painter.setFont(fgFont);
    for (std::size_t i = 0; i < spec_.guideLines.size(); ++i) {
        const double y = plotArea.bottom() -
                         (static_cast<double>(spec_.guideLines[i].percent) *
                          static_cast<double>(plotArea.height()) / 100.0);
        painter.drawLine(QLineF(plotArea.left(), y, plotArea.right(), y));
        painter.drawText(QPointF(plotArea.left() + 5.0, y - 2.0),
                         QString::fromLatin1(spec_.guideLines[i].label));
    }
}

R8ForceSensorCompatWidget::R8ForceSensorCompatWidget(core::R8EcTransport *ec,
                                                     core::R8ForceSensorEdition edition,
                                                     QWidget *parent)
    : QWidget(parent),
      controller_(ec, edition),
      canvas_(new R8ForceSensorCanvas(controller_.spec(), this)),
      ledCombo_(nullptr),
      statusLabel_(new QLabel(QStringLiteral("Ready"), this)),
      pollTimer_(new QTimer(this)),
      lastLedWriteError_(0) {
    const auto &sp = controller_.spec();
    setObjectName(QString::fromLatin1(sp.widgetClass));
    setWindowTitle(QString::fromLatin1(sp.windowTitle));
    resize(sp.windowWidth, sp.windowHeight);

    QVBoxLayout *root = new QVBoxLayout(this);
    root->addWidget(canvas_, 1);

    QHBoxLayout *valRow = new QHBoxLayout();
    valueLabels_.reserve(sp.zoneCount);
    for (std::size_t i = 0; i < sp.zoneCount; ++i) {
        QLabel *lbl = new QLabel(QString::fromStdString(sp.zoneNames[i]) + QStringLiteral(": 0"), this);
        valRow->addWidget(lbl);
        valueLabels_.push_back(lbl);
    }
    root->addLayout(valRow);

    if (sp.supportsLedMode) {
        ledCombo_ = new QComboBox(this);
        ledCombo_->setObjectName(QStringLiteral("ledModeCombo"));
        const auto &modes = core::r8ForceSensorLegacyLedModeNames();
        for (std::size_t i = 0; i < modes.size(); ++i) {
            ledCombo_->addItem(QString::fromLatin1(modes[i]));
        }
        connect(ledCombo_, QOverload<int>::of(&QComboBox::activated),
                this, &R8ForceSensorCompatWidget::onLedModeActivated);
        root->addWidget(ledCombo_);
    }

    root->addWidget(statusLabel_);
    pollTimer_->setInterval(sp.pollIntervalMs);
    connect(pollTimer_, &QTimer::timeout, this, &R8ForceSensorCompatWidget::onPollTick);
}

R8ForceSensorCompatWidget::~R8ForceSensorCompatWidget() {
    stopPolling();
}

core::R8ForceSensorPollResult R8ForceSensorCompatWidget::pollNow() {
    const auto res = controller_.poll();
    if (res.error != 0) {
        statusLabel_->setText(QStringLiteral("EC poll error (%1)").arg(res.error));
        return res;
    }
    canvas_->setSamples(res.zones);
    for (std::size_t i = 0; i < res.zones.size() && i < valueLabels_.size(); ++i) {
        if (controller_.spec().protocol == core::R8ForceSensorProtocol::Legacy4ZoneEcPage3) {
            valueLabels_[i]->setText(
                QStringLiteral("%1: %2% (%3 gf/cm2)")
                    .arg(QString::fromStdString(res.zones[i].name))
                    .arg(res.zones[i].percent)
                    .arg(static_cast<qlonglong>(res.zones[i].gfPerCm2)));
        } else {
            valueLabels_[i]->setText(
                QStringLiteral("%1: %2%")
                    .arg(QString::fromStdString(res.zones[i].name))
                    .arg(res.zones[i].percent));
        }
    }
    if (ledCombo_ && res.ledMode >= 0 && res.ledMode < ledCombo_->count()) {
        ledCombo_->setCurrentIndex(res.ledMode);
    }
    statusLabel_->setText(QStringLiteral("Updated (%1 zones)").arg(res.zones.size()));
    return res;
}

void R8ForceSensorCompatWidget::startPolling() { pollTimer_->start(controller_.spec().pollIntervalMs); }
void R8ForceSensorCompatWidget::stopPolling() { if (pollTimer_ && pollTimer_->isActive()) pollTimer_->stop(); }

void R8ForceSensorCompatWidget::closeEvent(QCloseEvent *event) {
    stopPolling();
    QWidget::closeEvent(event);
}

void R8ForceSensorCompatWidget::onPollTick() { (void)pollNow(); }

void R8ForceSensorCompatWidget::onLedModeActivated(int index) {
    lastLedWriteError_ = controller_.writeLedMode(index);
    if (lastLedWriteError_ != 0) {
        statusLabel_->setText(QStringLiteral("LED write failed (%1)").arg(lastLedWriteError_));
    }
}

// ===========================================================================
// Body 7: R8Am5TunersWidget
// ===========================================================================
R8Am5TunersWidget::R8Am5TunersWidget(core::R8EcTransport *ec, core::R8Clock *clock,
                                     QWidget *parent)
    : QWidget(parent),
      controller_(ec, clock),
      applyButton_(new QPushButton(QStringLiteral("Apply"), this)),
      statusLabel_(new QLabel(QStringLiteral("Ready"), this)),
      suppressDialogs_(false),
      lastError_(0) {
    setObjectName(QStringLiteral("am5_tuners"));
    setWindowTitle(QStringLiteral("AM5 Tuners"));
    resize(480, 796);
    applyButton_->setObjectName(QStringLiteral("pushButton"));

    QVBoxLayout *root = new QVBoxLayout(this);
    QFormLayout *numForm = new QFormLayout();
    const auto &fields = core::r8Am5TunerFieldsMeta();
    for (std::size_t i = 0; i < 11; ++i) {
        fieldEdits_[i] = new QLineEdit(QStringLiteral("0"), this);
        fieldEdits_[i]->setObjectName(QString::fromLatin1(fields[i].control));
        numForm->addRow(QString::fromLatin1(fields[i].label), fieldEdits_[i]);
    }
    root->addLayout(numForm);

    QGridLayout *flagGrid = new QGridLayout();
    const auto &flags = core::r8Am5TunerFlagsMeta();
    for (std::size_t i = 0; i < 11; ++i) {
        flagLabels_[i] = new QLabel(QString::fromLatin1(flags[i].label), this);
        flagChecks_[i] = new QCheckBox(QStringLiteral("Enable"), this);
        flagChecks_[i]->setObjectName(QString::fromLatin1(flags[i].control));
        flagGrid->addWidget(flagLabels_[i], static_cast<int>(i), 0);
        flagGrid->addWidget(flagChecks_[i], static_cast<int>(i), 1);
        if (flags[i].hiddenByDefault) {
            // Exact original ctor visibility: EC_TEST1, EC_A_VSS_40, ZX_BW_EC hidden!
            flagLabels_[i]->setHidden(true);
            flagChecks_[i]->setHidden(true);
        }
    }
    root->addLayout(flagGrid);
    root->addWidget(applyButton_);
    root->addWidget(statusLabel_);

    connect(applyButton_, &QPushButton::clicked, this, &R8Am5TunersWidget::onApplyClicked);
}

core::R8Am5TunersOpResult R8Am5TunersWidget::refreshFromHardware() {
    const auto res = controller_.refresh();
    lastError_ = res.error;
    if (res.error == 0) {
        applyStateToUi(res.state);
        statusLabel_->setText(QStringLiteral("Refreshed"));
    } else {
        statusLabel_->setText(QString::fromStdString(res.detail));
    }
    return res;
}

core::R8Am5TunersOpResult R8Am5TunersWidget::applyToHardware() {
    core::R8Am5TunersState desired;
    for (std::size_t i = 0; i < 11; ++i) {
        bool ok = false;
        const int v = fieldEdits_[i]->text().toInt(&ok);
        if (!ok || v < -127 || v > 127) {
            core::R8Am5TunersOpResult err;
            err.error = -EINVAL;
            err.detail = "Invalid field value (expected -127..+127)";
            lastError_ = err.error;
            statusLabel_->setText(QString::fromStdString(err.detail));
            return err;
        }
        desired.values[i] = v;
    }
    for (std::size_t i = 0; i < 11; ++i) {
        desired.flags[i] = flagChecks_[i]->isChecked();
    }

    const auto res = controller_.apply(desired, true);
    lastError_ = res.error;
    if (res.error == 0) {
        applyStateToUi(res.state);
        maybeShowInfo(this, suppressDialogs_, QStringLiteral("Write"),
                      QStringLiteral("Applied!"), lastDialogMessage_);
        statusLabel_->setText(QStringLiteral("Applied!"));
    } else {
        statusLabel_->setText(QString::fromStdString(res.detail));
    }
    return res;
}

QLineEdit *R8Am5TunersWidget::fieldLineEdit(std::size_t idx) const {
    return (idx < fieldEdits_.size()) ? fieldEdits_[idx] : nullptr;
}

QCheckBox *R8Am5TunersWidget::flagCheckBox(std::size_t idx) const {
    return (idx < flagChecks_.size()) ? flagChecks_[idx] : nullptr;
}

QLabel *R8Am5TunersWidget::flagLabel(std::size_t idx) const {
    return (idx < flagLabels_.size()) ? flagLabels_[idx] : nullptr;
}

void R8Am5TunersWidget::applyStateToUi(const core::R8Am5TunersState &st) {
    for (std::size_t i = 0; i < 11; ++i) {
        fieldEdits_[i]->setText(QString::number(st.values[i]));
        flagChecks_[i]->setChecked(st.flags[i]);
    }
}

void R8Am5TunersWidget::onApplyClicked() { (void)applyToHardware(); }

// ===========================================================================
// Body 8: R8Am5VrmModuleWidget
// ===========================================================================
R8Am5VrmModuleWidget::R8Am5VrmModuleWidget(core::R8EcTransport *ec, core::R8Clock *clock,
                                           const core::R8Am5VrmInstanceConfig &config,
                                           QWidget *parent)
    : QWidget(parent),
      controller_(ec, clock, config),
      vcoreVMin_(new QLineEdit(this)),
      vcoreVMax_(new QLineEdit(this)),
      vcoreGamerLl_(new QLineEdit(this)),
      vcoreIout_(new QComboBox(this)),
      vcoreTemp_(new QComboBox(this)),
      vcoreSlewUp_(new QComboBox(this)),
      vcoreSlewDown_(new QComboBox(this)),
      vcoreFreq_(new QLineEdit(this)),
      vcoreApplyBtn_(new QPushButton(QStringLiteral("Apply"), this)),
      vsocVMin_(new QLineEdit(this)),
      vsocVMax_(new QLineEdit(this)),
      vsocGamerLl_(new QLineEdit(this)),
      vsocIout_(new QComboBox(this)),
      vsocTemp_(new QComboBox(this)),
      vsocSlewUp_(new QComboBox(this)),
      vsocSlewDown_(new QComboBox(this)),
      vsocFreq_(new QLineEdit(this)),
      vsocApplyBtn_(new QPushButton(QStringLiteral("Apply"), this)),
      statusLabel_(new QLabel(QStringLiteral("Ready"), this)),
      suppressDialogs_(false),
      lastError_(0) {
    setObjectName(QStringLiteral("am5_vrm_module"));
    setWindowTitle(QString::fromStdString(config.title));
    resize(493, 644);

    vcoreVMin_->setObjectName(QStringLiteral("lineEdit"));
    vcoreVMax_->setObjectName(QStringLiteral("lineEdit_2"));
    vcoreGamerLl_->setObjectName(QStringLiteral("lineEdit_3"));
    vcoreIout_->setObjectName(QStringLiteral("comboBox"));
    vcoreTemp_->setObjectName(QStringLiteral("comboBox_2"));
    vcoreSlewUp_->setObjectName(QStringLiteral("comboBox_3"));
    vcoreSlewDown_->setObjectName(QStringLiteral("comboBox_4"));
    vcoreFreq_->setObjectName(QStringLiteral("lineEdit_7"));
    vcoreApplyBtn_->setObjectName(QStringLiteral("pushButton"));

    vsocVMin_->setObjectName(QStringLiteral("lineEdit_4"));
    vsocVMax_->setObjectName(QStringLiteral("lineEdit_5"));
    vsocGamerLl_->setObjectName(QStringLiteral("lineEdit_6"));
    vsocIout_->setObjectName(QStringLiteral("comboBox_5"));
    vsocTemp_->setObjectName(QStringLiteral("comboBox_6"));
    vsocSlewUp_->setObjectName(QStringLiteral("comboBox_7"));
    vsocSlewDown_->setObjectName(QStringLiteral("comboBox_8"));
    vsocFreq_->setObjectName(QStringLiteral("lineEdit_8"));
    vsocApplyBtn_->setObjectName(QStringLiteral("pushButton_2"));

    auto fillCombos = [](QComboBox *iout, QComboBox *temp, QComboBox *up, QComboBox *down) {
        const auto &io = core::r8Am5VrmIoutScaleItems();
        for (std::size_t i = 0; i < io.size(); ++i) iout->addItem(QString::fromLatin1(io[i]));
        const auto &tp = core::r8Am5VrmTempScaleItems();
        for (std::size_t i = 0; i < tp.size(); ++i) temp->addItem(QString::fromLatin1(tp[i]));
        const auto &su = core::r8Am5VrmSlewUpItems();
        for (std::size_t i = 0; i < su.size(); ++i) up->addItem(QString::fromLatin1(su[i]));
        const auto &sd = core::r8Am5VrmSlewDownItems();
        for (std::size_t i = 0; i < sd.size(); ++i) down->addItem(QString::fromLatin1(sd[i]));
    };
    fillCombos(vcoreIout_, vcoreTemp_, vcoreSlewUp_, vcoreSlewDown_);
    fillCombos(vsocIout_, vsocTemp_, vsocSlewUp_, vsocSlewDown_);

    QVBoxLayout *root = new QVBoxLayout(this);

    QGroupBox *vcoreBox = new QGroupBox(QStringLiteral("VCore"), this);
    QFormLayout *vcForm = new QFormLayout(vcoreBox);
    vcForm->addRow(QStringLiteral("VMin"), vcoreVMin_);
    vcForm->addRow(QStringLiteral("VMax"), vcoreVMax_);
    vcForm->addRow(QStringLiteral("Gamer LL Override MOhms"), vcoreGamerLl_);
    vcForm->addRow(QStringLiteral("IOut Scale"), vcoreIout_);
    vcForm->addRow(QStringLiteral("Temp Scale"), vcoreTemp_);
    vcForm->addRow(QStringLiteral("DVID Slew Up"), vcoreSlewUp_);
    vcForm->addRow(QStringLiteral("DVID Slew Down"), vcoreSlewDown_);
    vcForm->addRow(QStringLiteral("Frequency"), vcoreFreq_);
    vcForm->addRow(vcoreApplyBtn_);
    root->addWidget(vcoreBox);

    QFrame *sep = new QFrame(this);
    sep->setFrameShape(QFrame::HLine);
    sep->setFrameShadow(QFrame::Sunken);
    root->addWidget(sep);

    QGroupBox *vsocBox = new QGroupBox(QStringLiteral("VSOC"), this);
    QFormLayout *vsForm = new QFormLayout(vsocBox);
    vsForm->addRow(QStringLiteral("VMin"), vsocVMin_);
    vsForm->addRow(QStringLiteral("VMax"), vsocVMax_);
    vsForm->addRow(QStringLiteral("Gamer LL Override MOhms"), vsocGamerLl_);
    vsForm->addRow(QStringLiteral("IOut Scale"), vsocIout_);
    vsForm->addRow(QStringLiteral("Temp Scale"), vsocTemp_);
    vsForm->addRow(QStringLiteral("DVID Slew Up"), vsocSlewUp_);
    vsForm->addRow(QStringLiteral("DVID Slew Down"), vsocSlewDown_);
    vsForm->addRow(QStringLiteral("Frequency"), vsocFreq_);
    vsForm->addRow(vsocApplyBtn_);
    root->addWidget(vsocBox);
    root->addWidget(statusLabel_);

    connect(vcoreApplyBtn_, &QPushButton::clicked, this, &R8Am5VrmModuleWidget::onApplyVCoreClicked);
    connect(vsocApplyBtn_, &QPushButton::clicked, this, &R8Am5VrmModuleWidget::onApplyVSocClicked);
}

core::R8Am5VrmOpResult R8Am5VrmModuleWidget::initializeAndRefresh() {
    const auto res = controller_.initialize();
    lastError_ = res.error;
    if (res.error == 0 && res.resumeError == 0) {
        populateRailUi(0, res.state.vcore);
        populateRailUi(1, res.state.vsoc);
        statusLabel_->setText(
            QStringLiteral("Initialized addr 0x%1 (exp %2)")
                .arg(static_cast<unsigned>(res.state.address), 2, 16, QLatin1Char('0'))
                .arg(res.state.voutExponent));
    } else {
        statusLabel_->setText(QString::fromStdString(res.detail));
    }
    return res;
}

core::R8Am5VrmOpResult R8Am5VrmModuleWidget::refreshFromHardware() {
    const auto res = controller_.refresh();
    lastError_ = res.error;
    if (res.error == 0 && res.resumeError == 0) {
        populateRailUi(0, res.state.vcore);
        populateRailUi(1, res.state.vsoc);
        statusLabel_->setText(QStringLiteral("Refreshed"));
    } else {
        statusLabel_->setText(QString::fromStdString(res.detail));
    }
    return res;
}

core::R8Am5VrmOpResult R8Am5VrmModuleWidget::applyRailFromUi(int railIndex) {
    core::R8Am5VrmRailState desired;
    QString err;
    if (!readRailFromUi(railIndex, desired, err)) {
        core::R8Am5VrmOpResult res;
        res.error = -EINVAL;
        res.detail = err.toStdString();
        lastError_ = res.error;
        statusLabel_->setText(err);
        return res;
    }

    const auto res = controller_.applyRail(railIndex, desired);
    lastError_ = res.error;
    if (res.error == 0 && res.resumeError == 0) {
        populateRailUi(0, res.state.vcore);
        populateRailUi(1, res.state.vsoc);
        maybeShowInfo(this, suppressDialogs_, QStringLiteral("Write"),
                      QStringLiteral("Applied!"), lastDialogMessage_);
        statusLabel_->setText(QStringLiteral("Applied!"));
    } else {
        statusLabel_->setText(QString::fromStdString(res.detail));
    }
    return res;
}

void R8Am5VrmModuleWidget::populateRailUi(int railIndex, const core::R8Am5VrmRailState &rail) {
    if (railIndex == 0) {
        vcoreVMin_->setText(QString::number(rail.vMinMv));
        vcoreVMax_->setText(QString::number(rail.vMaxMv));
        vcoreGamerLl_->setText(QString::number(rail.gamerLlMOhms, 'f', 3));
        vcoreIout_->setCurrentIndex(rail.ioutScaleIdx);
        vcoreTemp_->setCurrentIndex(rail.tempScaleIdx);
        vcoreSlewUp_->setCurrentIndex(rail.slewUpIdx);
        vcoreSlewDown_->setCurrentIndex(rail.slewDownIdx);
        vcoreFreq_->setText(QString::number(rail.frequencyKhz));
    } else {
        vsocVMin_->setText(QString::number(rail.vMinMv));
        vsocVMax_->setText(QString::number(rail.vMaxMv));
        vsocGamerLl_->setText(QString::number(rail.gamerLlMOhms, 'f', 3));
        vsocIout_->setCurrentIndex(rail.ioutScaleIdx);
        vsocTemp_->setCurrentIndex(rail.tempScaleIdx);
        vsocSlewUp_->setCurrentIndex(rail.slewUpIdx);
        vsocSlewDown_->setCurrentIndex(rail.slewDownIdx);
        vsocFreq_->setText(QString::number(rail.frequencyKhz));
    }
}

bool R8Am5VrmModuleWidget::readRailFromUi(int railIndex, core::R8Am5VrmRailState &out,
                                          QString &errOut) const {
    const QLineEdit *vminE = (railIndex == 0) ? vcoreVMin_ : vsocVMin_;
    const QLineEdit *vmaxE = (railIndex == 0) ? vcoreVMax_ : vsocVMax_;
    const QLineEdit *llE = (railIndex == 0) ? vcoreGamerLl_ : vsocGamerLl_;
    const QComboBox *ioC = (railIndex == 0) ? vcoreIout_ : vsocIout_;
    const QComboBox *tpC = (railIndex == 0) ? vcoreTemp_ : vsocTemp_;
    const QComboBox *suC = (railIndex == 0) ? vcoreSlewUp_ : vsocSlewUp_;
    const QComboBox *sdC = (railIndex == 0) ? vcoreSlewDown_ : vsocSlewDown_;
    const QLineEdit *frE = (railIndex == 0) ? vcoreFreq_ : vsocFreq_;

    bool ok1 = false, ok2 = false, ok3 = false, ok4 = false;
    out.vMinMv = vminE->text().toInt(&ok1);
    out.vMaxMv = vmaxE->text().toInt(&ok2);
    out.gamerLlMOhms = llE->text().toDouble(&ok3);
    out.frequencyKhz = frE->text().toInt(&ok4);
    out.ioutScaleIdx = ioC->currentIndex();
    out.tempScaleIdx = tpC->currentIndex();
    out.slewUpIdx = suC->currentIndex();
    out.slewDownIdx = sdC->currentIndex();
    if (!ok1 || !ok2 || !ok3 || !ok4) {
        errOut = QStringLiteral("Invalid numeric VRM rail input");
        return false;
    }
    return true;
}

void R8Am5VrmModuleWidget::onApplyVCoreClicked() { (void)applyRailFromUi(0); }
void R8Am5VrmModuleWidget::onApplyVSocClicked() { (void)applyRailFromUi(1); }

} }
