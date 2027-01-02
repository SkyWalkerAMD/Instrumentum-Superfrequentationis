// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d11_ui_util_widget.h"

#include "platform/linux_r9_devices.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QColor>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFont>
#include <QFontDatabase>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QLabel>
#include <QLineEdit>
#include <QPointF>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QStringList>
#include <QTabWidget>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QThread>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <sstream>
#include <string>
#include <utility>

namespace octool { namespace gui {

namespace {

const int kMaxMonitorRows = 200;

struct VClampHostDetectResult {
    bool detected;
    bool isAmd;

    VClampHostDetectResult() : detected(false), isAmd(false) {}
};

VClampHostDetectResult detectVClampHostFromBus(core::R8LowLevelBus *lowLevel) {
    VClampHostDetectResult res;
    if (!lowLevel) return res;
    std::uint32_t idReg = 0u;
    if (lowLevel->pciRead(0u, 0u, 0u, 0x00u, 4, idReg) == 0 &&
        idReg != 0u && idReg != 0xFFFFFFFFu) {
        const std::uint16_t vendor = static_cast<std::uint16_t>(idReg & 0xFFFFu);
        if (vendor == 0x1022u || vendor == 0x1002u) {
            res.detected = true;
            res.isAmd = true;
            return res;
        }
        if (vendor == 0x8086u) {
            res.detected = true;
            res.isAmd = false;
            return res;
        }
    }
    const core::CpuIdReply r0 = lowLevel->cpuid(0u, 0x00000000u, 0u);
    if (r0.error == 0 && (r0.words[1] != 0u || r0.words[2] != 0u || r0.words[3] != 0u)) {
        res.detected = true;
        res.isAmd = (r0.words[1] == 0x68747541u &&  // "Auth"
                     r0.words[3] == 0x69746e65u &&  // "enti"
                     r0.words[2] == 0x444d4163u);   // "cAMD"
        return res;
    }
    return res;
}

QColor seriesColorAt(int idx) {
    static const QRgb kPalette[8] = {
        0x4fc3f7u, // Light Blue (Voltage / Curve 0)
        0xff8a65u, // Deep Orange (Power / Curve 1)
        0xffd54fu, // Amber (VRM Temp / Curve 2)
        0x81c784u, // Green (Avg Freq / Curve 3)
        0xba68c8u, // Purple (Slowest Core / Curve 4)
        0x4db6acu, // Teal (Fastest Core / Curve 5)
        0xf06292u, // Pink (Avg Temp / Curve 6)
        0xe57373u  // Red (Hottest Temp / Curve 7)
    };
    const int safeIdx = (idx >= 0) ? (idx % 8) : 0;
    return QColor(kPalette[safeIdx]);
}

bool parseUnsignedCpuList(const QString &text,
                          std::vector<unsigned> &out,
                          QString &errOut) {
    out.clear();
    errOut.clear();
    const std::string raw = text.trimmed().toStdString();
    if (raw.empty()) {
        errOut = QStringLiteral("CPU ID list is empty");
        return false;
    }
    std::istringstream iss(raw);
    std::string tok;
    while (iss >> tok) {
        char *end = nullptr;
        errno = 0;
        const long val = std::strtol(tok.c_str(), &end, 10);
        if (errno != 0 || end == tok.c_str() || *end != '\0' || val < 0 || val > 65535L) {
            out.clear();
            errOut = QStringLiteral("Invalid logical CPU ID token: %1")
                         .arg(QString::fromStdString(tok));
            return false;
        }
        out.push_back(static_cast<unsigned>(val));
    }
    if (out.empty()) {
        errOut = QStringLiteral("CPU ID list is empty");
        return false;
    }
    return true;
}

bool parseOptionalDoubleList(const QString &text,
                             std::vector<double> &out,
                             QString &errOut) {
    out.clear();
    errOut.clear();
    const std::string raw = text.trimmed().toStdString();
    if (raw.empty()) return true;
    std::istringstream iss(raw);
    std::string tok;
    while (iss >> tok) {
        char *end = nullptr;
        errno = 0;
        const double val = std::strtod(tok.c_str(), &end);
        if (errno != 0 || end == tok.c_str() || *end != '\0' || !std::isfinite(val)) {
            out.clear();
            errOut = QStringLiteral("Invalid numeric token: %1")
                         .arg(QString::fromStdString(tok));
            return false;
        }
        out.push_back(val);
    }
    return true;
}

QString formatCpuList(const std::vector<unsigned> &cpus) {
    QStringList parts;
    parts.reserve(static_cast<int>(cpus.size()));
    for (std::size_t i = 0; i < cpus.size(); ++i) {
        parts.push_back(QString::number(cpus[i]));
    }
    return parts.join(QLatin1Char(' '));
}

QString formatVClampZone(core::R84VClampZone zone) {
    switch (zone) {
    case core::R84VClampZone::WithinRange:
        return QStringLiteral("WithinRange");
    case core::R84VClampZone::AboveVMax:
        return QStringLiteral("AboveVMax");
    case core::R84VClampZone::BelowVMin:
        return QStringLiteral("BelowVMin");
    }
    return QStringLiteral("Unknown");
}

void configureReadOnlyTable(QTableWidget *table, const QStringList &headers) {
    table->setColumnCount(headers.size());
    table->setHorizontalHeaderLabels(headers);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setAlternatingRowColors(true);
    table->verticalHeader()->setVisible(false);
    table->horizontalHeader()->setStretchLastSection(true);
}

void appendBoundedRow(QTableWidget *table, const QStringList &cells) {
    if (!table) return;
    while (table->rowCount() >= kMaxMonitorRows) {
        table->removeRow(0);
    }
    const int row = table->rowCount();
    table->insertRow(row);
    const int cols = std::min(table->columnCount(), cells.size());
    for (int c = 0; c < cols; ++c) {
        table->setItem(row, c, new QTableWidgetItem(cells.at(c)));
    }
}

class ForwardingAmdMmioClock final : public core::R84AmdMmioClock {
public:
    explicit ForwardingAmdMmioClock(std::shared_ptr<core::R84AmdMmioClock> target)
        : target_(std::move(target)) {}

    int setBclk(double bclkMhz) override {
        return target_ ? target_->setBclk(bclkMhz) : -ENODEV;
    }
    int getBclk(double &outMhz) override {
        outMhz = 0.0;
        return target_ ? target_->getBclk(outMhz) : -ENODEV;
    }

private:
    std::shared_ptr<core::R84AmdMmioClock> target_;
};

class OfflineEcBank3 final : public core::R8EcTransport {
public:
    explicit OfflineEcBank3(const std::array<std::uint8_t, 6> &bytes)
        : bytes_(bytes) {}

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        out = 0u;
        if (bank != 3u || offset < 0x36u || offset > 0x3bu) return -ENOENT;
        out = bytes_[static_cast<std::size_t>(offset - 0x36u)];
        return 0;
    }
    int writeEcRamByte(std::uint8_t, std::uint8_t, std::uint8_t) override { return -EPERM; }
    int readEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t &out) override {
        out = 0u;
        return -ENOTSUP;
    }
    int writeEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t) override { return -EPERM; }
    int stopEc() override { return 0; }
    int startEc() override { return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override {
        return -ENOTSUP;
    }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override {
        return -EPERM;
    }

private:
    std::array<std::uint8_t, 6> bytes_;
};

} // namespace

// ============================================================================
// Construction & Lifecycle (ZERO hardware/timer/file I/O in constructor!)
// ============================================================================

R9D11UiUtilPanel::R9D11UiUtilPanel(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      suppressDialogs_(ctx.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")),
      confirmHook_(),
      ocSink_(nullptr),
      vrmController_(nullptr),
      amdMmio_(),
      fontModel_(core::R84FontSpec("Sans Serif", core::R84FontControlModel::kDefaultPointSize, 400, false, false)),
      lastFontResult_(),
      lastAffinityResult_(),
      lastOcResult_(),
      pfModel_(core::R84MainWindow2Model::createMode1(1, 5u, core::R84S07Mode::SafeHardwareMode)),
      lastPfVrmCode_(5u),
      lastPfCpuOnlyMode_(false),
      lastPfVrmReading_(),
      lastPfTelemetryResult_(),
      dmiSysRoot_("/sys"),
      vclampAmdUserSet_(false),
      vclampBoardUserSet_(false),
      vclampModel_(),
      lastVClampCurves_(),
      lastVClampSample_(),
      lastIntelTempResult_(),
      lastIntelMinMaxFreqResult_(),
      lastIntelAvgFreqResult_(),
      lastCaptureResult_(),
      affinitySession_(),
      sessionLogicalCpus_(0u),
      sessionTr5Es_(false),
      cachedProcesses_(),
      intelSamples_(),
      exportPlotTitle_(),
      exportPlotXLabel_(),
      exportPlotYLabel_(),
      exportPlotSeries_(),
      tabs_(nullptr),
      statusBanner_(nullptr),
      capturePathEdit_(nullptr),
      loadCaptureBtn_(nullptr),
      fontSlider_(nullptr),
      fontSpinBox_(nullptr),
      fontClampCheck_(nullptr),
      fontApplyAppCheck_(nullptr),
      fontApplyBtn_(nullptr),
      fontResetBtn_(nullptr),
      fontPreviewSans_(nullptr),
      fontPreviewBold_(nullptr),
      fontPreviewMono_(nullptr),
      fontResultLabel_(nullptr),
      exportCurvePlot_(nullptr),
      plotPresetCombo_(nullptr),
      plotLoadPresetBtn_(nullptr),
      plotImportJsonBtn_(nullptr),
      plotExportCsvBtn_(nullptr),
      plotExportJsonBtn_(nullptr),
      plotDataTable_(nullptr),
      plotBoundsLabel_(nullptr),
      affinityFilterEdit_(nullptr),
      affinityLogicalCpusSpin_(nullptr),
      affinityRefreshBtn_(nullptr),
      affinityProcTable_(nullptr),
      affinityModeCombo_(nullptr),
      affinityTargetProcEdit_(nullptr),
      affinityThreadsEdit_(nullptr),
      affinityMaskPreviewLabel_(nullptr),
      affinityApplyBtn_(nullptr),
      ocProfileCombo_(nullptr),
      ocPlatformCombo_(nullptr),
      ocTr5EsCheck_(nullptr),
      ocEclkModeSpin_(nullptr),
      ocCurrentRatioSpin_(nullptr),
      ocCurrentVcoreSpin_(nullptr),
      ocEnableRatioCheck_(nullptr),
      ocTargetRatioSpin_(nullptr),
      ocEnableVcoreCheck_(nullptr),
      ocTargetVcoreSpin_(nullptr),
      ocEnableBclkCheck_(nullptr),
      ocTargetBclkSpin_(nullptr),
      ocHasSprBdfCheck_(nullptr),
      ocSprBusSpin_(nullptr),
      ocSprDevSpin_(nullptr),
      ocSprFnSpin_(nullptr),
      ocApplyBtn_(nullptr),
      ocResultLabel_(nullptr),
      pfCurveWidget_(nullptr),
      pfVrmCodeSpin_(nullptr),
      pfVrmVoltSpin_(nullptr),
      pfVrmPowerSpin_(nullptr),
      pfVrmTempSpin_(nullptr),
      pfSioVcoreSpin_(nullptr),
      pfSioFlag23bCheck_(nullptr),
      pfSioFlag23cCheck_(nullptr),
      pfUseLiveMsrCheck_(nullptr),
      pfManualVrmCheck_(nullptr),
      pfProbeLiveVrmCheck_(nullptr),
      pfCoresEdit_(nullptr),
      pfTjMaxSpin_(nullptr),
      pfBclkSpin_(nullptr),
      pfChannelChecks_{{nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr}},
      pfSampleOnceBtn_(nullptr),
      pfToggleTimerBtn_(nullptr),
      pfPollMsSpin_(nullptr),
      pfClearBtn_(nullptr),
      pfSendToExportBtn_(nullptr),
      pfTable_(nullptr),
      pfTooltipLabel_(nullptr),
      pfTimer_(new QTimer(this)),
      vclampCurveWidget_(nullptr),
      vclampIsAmdCheck_(nullptr),
      vclampBoardProductEdit_(nullptr),
      vclampColdTempSpin_(nullptr),
      vclampHotTempSpin_(nullptr),
      vclampSampleTempSpin_(nullptr),
      vclampSioVcoreMvSpin_(nullptr),
      vclampEcByteSpins_{{nullptr, nullptr, nullptr, nullptr, nullptr, nullptr}},
      vclampDetectHostBtn_(nullptr),
      vclampReadLiveBtn_(nullptr),
      vclampEvalOfflineBtn_(nullptr),
      vclampToggleTimerBtn_(nullptr),
      vclampPollMsSpin_(nullptr),
      vclampClearBtn_(nullptr),
      vclampSendToExportBtn_(nullptr),
      vclampSummaryLabel_(nullptr),
      vclampTable_(nullptr),
      vclampTimer_(new QTimer(this)),
      intelCurveWidget_(nullptr),
      intelCoresEdit_(nullptr),
      intelTjMaxSpin_(nullptr),
      intelBclkSpin_(nullptr),
      intelArlNvlCheck_(nullptr),
      intelGranularEdit_(nullptr),
      intelPlotMetricCombo_(nullptr),
      intelSampleOnceBtn_(nullptr),
      intelToggleTimerBtn_(nullptr),
      intelPollMsSpin_(nullptr),
      intelClearBtn_(nullptr),
      intelSendToExportBtn_(nullptr),
      intelSummaryLabel_(nullptr),
      intelTable_(nullptr),
      intelTimer_(new QTimer(this)) {
    setObjectName(QStringLiteral("r9D11UiUtilPanel"));
    setWindowTitle(QStringLiteral("UI Utilities, Affinity & Telemetry Monitors (D11)"));

    // Register preview widgets in headless font model (in-memory only)
    fontModel_.registerWidget(core::R84WidgetFontState(
        "d11FontPreviewSans", core::R84FontSpec("Sans Serif", 10, 400, false, false)));
    fontModel_.registerWidget(core::R84WidgetFontState(
        "d11FontPreviewBold", core::R84FontSpec("Noto Sans", 10, 700, false, false)));
    fontModel_.registerWidget(core::R84WidgetFontState(
        "d11FontPreviewMono", core::R84FontSpec("Courier 10 Pitch", 10, 400, false, true)));

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(8, 8, 8, 8);
    root->setSpacing(6);

    // Top bar: transport readiness indicators (pointer check only, zero syscalls) + offline capture loader
    auto *topRow = new QHBoxLayout();
    auto *titleLbl = new QLabel(
        QStringLiteral("<b>D11 Utility &amp; Monitoring Workbench</b> "
                       "(<code>r9-ui-util</code>: font-size, plot-export, affinity-*, "
                       "pf-monitor, vclamp-monitor, intel-temp-freq)"),
        this);
    titleLbl->setObjectName(QStringLiteral("d11TitleLabel"));
    titleLbl->setWordWrap(true);
    topRow->addWidget(titleLbl, 1);

    auto *badgeLbl = new QLabel(
        QStringLiteral("Bus:%1 | EC:%2 | Affinity:%3")
            .arg(ctx_.transports.hasLowLevel() ? QStringLiteral("Live") : QStringLiteral("Offline"),
                 ctx_.hasEc() ? QStringLiteral("Live") : QStringLiteral("Offline"),
                 ctx_.hasAffinity() ? QStringLiteral("Live") : QStringLiteral("Offline")),
        this);
    badgeLbl->setObjectName(QStringLiteral("d11TransportBadge"));
    topRow->addWidget(badgeLbl);
    root->addLayout(topRow);

    auto *capRow = new QHBoxLayout();
    capRow->addWidget(new QLabel(QStringLiteral("Offline Capture JSON:"), this));
    capturePathEdit_ = new QLineEdit(this);
    capturePathEdit_->setObjectName(QStringLiteral("d11CapturePathEdit"));
    capturePathEdit_->setPlaceholderText(QStringLiteral("Optional S07 capture JSON path..."));
    capRow->addWidget(capturePathEdit_, 1);
    loadCaptureBtn_ = new QPushButton(QStringLiteral("Load Capture JSON"), this);
    loadCaptureBtn_->setObjectName(QStringLiteral("d11LoadCaptureBtn"));
    capRow->addWidget(loadCaptureBtn_);
    root->addLayout(capRow);

    // Main 6-tab workbench covering all 8 r9-ui-util subcommands
    tabs_ = new QTabWidget(this);
    tabs_->setObjectName(QStringLiteral("d11Tabs"));
    tabs_->addTab(buildFontTab(), QStringLiteral("Font Size"));
    tabs_->addTab(buildPlotExportTab(), QStringLiteral("Plot & Export"));
    tabs_->addTab(buildAffinityTab(), QStringLiteral("Affinity & OC"));
    tabs_->addTab(buildPfMonitorTab(), QStringLiteral("PF Monitor"));
    tabs_->addTab(buildVClampTab(), QStringLiteral("V_Clamp Monitor"));
    tabs_->addTab(buildIntelTempFreqTab(), QStringLiteral("Intel Temp/Freq"));
    root->addWidget(tabs_, 1);

    statusBanner_ = r9MakeStatusBanner(
        this,
        QStringLiteral("d11StatusBanner"),
        QStringLiteral("Ready (all live polls OFF by default; affinity/OC writes explicitly gated)."));
    r9SetStatusBanner(statusBanner_, statusBanner_->text(), false);
    root->addWidget(statusBanner_);

    // Wire optional timers (all strictly STOPPED in constructor!)
    pfTimer_->setInterval(core::R84MainWindow2Model::kPfMonitorTimerMs);
    connect(pfTimer_, &QTimer::timeout, this, &R9D11UiUtilPanel::onPfTimerTick);

    vclampTimer_->setInterval(core::R84MainWindow2Model::kDynamicVClampTimerMs);
    connect(vclampTimer_, &QTimer::timeout, this, &R9D11UiUtilPanel::onVClampTimerTick);

    intelTimer_->setInterval(1000);
    connect(intelTimer_, &QTimer::timeout, this, &R9D11UiUtilPanel::onIntelTimerTick);

    connect(loadCaptureBtn_, &QPushButton::clicked, this, &R9D11UiUtilPanel::onLoadCaptureClicked);

    // Populate offline in-memory sample curve for Plot & Export (zero HW/file I/O)
    loadPlotPreset(3);
    updateAffinityMaskPreview();
}

R9D11UiUtilPanel::~R9D11UiUtilPanel() {
    stopAllMonitoring();
}

void R9D11UiUtilPanel::closeEvent(QCloseEvent *event) {
    stopAllMonitoring();
    QWidget::closeEvent(event);
}

void R9D11UiUtilPanel::stopAllMonitoring() {
    stopPfPolling();
    stopVClampPolling();
    stopIntelPolling();
    if (affinitySession_) {
        affinitySession_->closeSession();
        affinitySession_.reset();
    }
}

void R9D11UiUtilPanel::setAmdMmioClock(std::shared_ptr<core::R84AmdMmioClock> amdMmio) {
    amdMmio_ = std::move(amdMmio);
    if (affinitySession_) {
        affinitySession_->closeSession();
        affinitySession_.reset();
    }
}

QString R9D11UiUtilPanel::statusText() const {
    return statusBanner_ ? statusBanner_->text() : QString();
}

void R9D11UiUtilPanel::setStatus(const QString &message, bool isError) {
    r9SetStatusBanner(statusBanner_, message, isError);
}

// ============================================================================
// Tab Builders
// ============================================================================

QWidget *R9D11UiUtilPanel::buildFontTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("d11FontTab"));
    auto *layout = new QVBoxLayout(page);

    auto *ctrlBox = new QGroupBox(QStringLiteral("Application Font Size (r9-ui-util font-size)"), page);
    auto *ctrlGrid = new QGridLayout(ctrlBox);

    const int initPt = (qApp && QApplication::font().pointSize() >= core::R84FontControlModel::kMinSafePointSize &&
                        QApplication::font().pointSize() <= core::R84FontControlModel::kMaxSafePointSize)
                           ? QApplication::font().pointSize()
                           : core::R84FontControlModel::kDefaultPointSize;

    ctrlGrid->addWidget(new QLabel(QStringLiteral("Point Size (safe 6..48 pt):"), ctrlBox), 0, 0);

    fontSlider_ = new QSlider(Qt::Horizontal, ctrlBox);
    fontSlider_->setObjectName(QStringLiteral("d11FontSlider"));
    fontSlider_->setRange(core::R84FontControlModel::kMinSafePointSize,
                          core::R84FontControlModel::kMaxSafePointSize);
    fontSlider_->setValue(initPt);
    ctrlGrid->addWidget(fontSlider_, 0, 1);

    fontSpinBox_ = new QSpinBox(ctrlBox);
    fontSpinBox_->setObjectName(QStringLiteral("d11FontSpinBox"));
    fontSpinBox_->setRange(1, 96);
    fontSpinBox_->setValue(initPt);
    fontSpinBox_->setSuffix(QStringLiteral(" pt"));
    ctrlGrid->addWidget(fontSpinBox_, 0, 2);

    fontClampCheck_ = new QCheckBox(QStringLiteral("Clamp out-of-range to [6, 48] pt"), ctrlBox);
    fontClampCheck_->setObjectName(QStringLiteral("d11FontClampCheck"));
    fontClampCheck_->setChecked(false);
    ctrlGrid->addWidget(fontClampCheck_, 1, 0, 1, 2);

    fontApplyAppCheck_ = new QCheckBox(
        QStringLiteral("Apply live to QApplication (preserve per-widget family/weight/monospace)"),
        ctrlBox);
    fontApplyAppCheck_->setObjectName(QStringLiteral("d11FontApplyAppCheck"));
    fontApplyAppCheck_->setChecked(true);
    ctrlGrid->addWidget(fontApplyAppCheck_, 2, 0, 1, 3);

    auto *btnRow = new QHBoxLayout();
    fontApplyBtn_ = new QPushButton(QStringLiteral("Apply Font Size"), ctrlBox);
    fontApplyBtn_->setObjectName(QStringLiteral("d11FontApplyBtn"));
    fontResetBtn_ = new QPushButton(QStringLiteral("Reset Default (10 pt)"), ctrlBox);
    fontResetBtn_->setObjectName(QStringLiteral("d11FontResetBtn"));
    btnRow->addWidget(fontApplyBtn_);
    btnRow->addWidget(fontResetBtn_);
    btnRow->addStretch(1);
    ctrlGrid->addLayout(btnRow, 3, 0, 1, 3);
    layout->addWidget(ctrlBox);

    auto *previewBox = new QGroupBox(QStringLiteral("Live Font Family-Preservation Preview"), page);
    auto *previewLayout = new QVBoxLayout(previewBox);

    fontPreviewSans_ = new QLabel(
        QStringLiteral("Regular UI Label — Sans Serif telemetry text (1250 mV @ 5400 MHz)"),
        previewBox);
    fontPreviewSans_->setObjectName(QStringLiteral("d11FontPreviewSans"));
    QFont sansF = fontPreviewSans_->font();
    sansF.setPointSize(initPt);
    fontPreviewSans_->setFont(sansF);
    previewLayout->addWidget(fontPreviewSans_);

    fontPreviewBold_ = new QLabel(
        QStringLiteral("Bold Section Header — Weight 700 preserved across font-size updates"),
        previewBox);
    fontPreviewBold_->setObjectName(QStringLiteral("d11FontPreviewBold"));
    QFont boldF = fontPreviewBold_->font();
    boldF.setBold(true);
    boldF.setPointSize(initPt);
    fontPreviewBold_->setFont(boldF);
    previewLayout->addWidget(fontPreviewBold_);

    fontPreviewMono_ = new QLabel(
        QStringLiteral("Monospace Register Dump — MSR 0x19C = 0x00000000_88240000 | EC[3,0x36]=0x00DC"),
        previewBox);
    fontPreviewMono_->setObjectName(QStringLiteral("d11FontPreviewMono"));
    QFont monoF = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    monoF.setFixedPitch(true);
    monoF.setPointSize(initPt);
    fontPreviewMono_->setFont(monoF);
    previewLayout->addWidget(fontPreviewMono_);

    layout->addWidget(previewBox);

    fontResultLabel_ = new QLabel(
        QStringLiteral("Current point size: %1 pt (safe bounds 6..48 pt; families preserved)").arg(initPt),
        page);
    fontResultLabel_->setObjectName(QStringLiteral("d11FontResultLabel"));
    fontResultLabel_->setWordWrap(true);
    layout->addWidget(fontResultLabel_);
    layout->addStretch(1);

    connect(fontSlider_, &QSlider::valueChanged, this, &R9D11UiUtilPanel::onFontSliderChanged);
    connect(fontSpinBox_, static_cast<void (QSpinBox::*)(int)>(&QSpinBox::valueChanged),
            this, &R9D11UiUtilPanel::onFontSpinChanged);
    connect(fontApplyBtn_, &QPushButton::clicked, this, &R9D11UiUtilPanel::onApplyFontClicked);
    connect(fontResetBtn_, &QPushButton::clicked, this, &R9D11UiUtilPanel::onResetFontClicked);

    return page;
}

QWidget *R9D11UiUtilPanel::buildPlotExportTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("d11PlotExportTab"));
    auto *layout = new QVBoxLayout(page);

    auto *bar = new QHBoxLayout();
    bar->addWidget(new QLabel(QStringLiteral("Data Source:"), page));
    plotPresetCombo_ = new QComboBox(page);
    plotPresetCombo_->setObjectName(QStringLiteral("d11PlotPresetCombo"));
    plotPresetCombo_->addItem(QStringLiteral("PF Monitor History"));
    plotPresetCombo_->addItem(QStringLiteral("Dynamic VClamp Curves"));
    plotPresetCombo_->addItem(QStringLiteral("Intel Temp/Freq Samples"));
    plotPresetCombo_->addItem(QStringLiteral("Sample V/F Curve (mwindow4/7)"));
    plotPresetCombo_->addItem(QStringLiteral("Cores Scaling (7 Benchmarks)"));
    plotPresetCombo_->setCurrentIndex(3);
    bar->addWidget(plotPresetCombo_, 1);

    plotLoadPresetBtn_ = new QPushButton(QStringLiteral("Sync / Load Source"), page);
    plotLoadPresetBtn_->setObjectName(QStringLiteral("d11PlotLoadPresetBtn"));
    plotImportJsonBtn_ = new QPushButton(QStringLiteral("Import JSON"), page);
    plotImportJsonBtn_->setObjectName(QStringLiteral("d11PlotImportJsonBtn"));
    plotExportCsvBtn_ = new QPushButton(QStringLiteral("Export CSV"), page);
    plotExportCsvBtn_->setObjectName(QStringLiteral("d11PlotExportCsvBtn"));
    plotExportJsonBtn_ = new QPushButton(QStringLiteral("Export JSON"), page);
    plotExportJsonBtn_->setObjectName(QStringLiteral("d11PlotExportJsonBtn"));

    bar->addWidget(plotLoadPresetBtn_);
    bar->addWidget(plotImportJsonBtn_);
    bar->addWidget(plotExportCsvBtn_);
    bar->addWidget(plotExportJsonBtn_);
    layout->addLayout(bar);

    exportCurvePlot_ = new R9SimpleCurveWidget(page);
    exportCurvePlot_->setObjectName(QStringLiteral("d11PlotExportCurve"));
    layout->addWidget(exportCurvePlot_, 2);

    plotBoundsLabel_ = new QLabel(QStringLiteral("Bounds: --"), page);
    plotBoundsLabel_->setObjectName(QStringLiteral("d11PlotBoundsLabel"));
    plotBoundsLabel_->setWordWrap(true);
    layout->addWidget(plotBoundsLabel_);

    plotDataTable_ = new QTableWidget(page);
    plotDataTable_->setObjectName(QStringLiteral("d11PlotDataTable"));
    QStringList cols;
    cols << QStringLiteral("Series") << QStringLiteral("X") << QStringLiteral("Y");
    configureReadOnlyTable(plotDataTable_, cols);
    layout->addWidget(plotDataTable_, 1);

    connect(plotLoadPresetBtn_, &QPushButton::clicked, this, &R9D11UiUtilPanel::onLoadPlotPresetClicked);
    connect(plotImportJsonBtn_, &QPushButton::clicked, this, &R9D11UiUtilPanel::onImportPlotJsonClicked);
    connect(plotExportCsvBtn_, &QPushButton::clicked, this, &R9D11UiUtilPanel::onExportPlotCsvClicked);
    connect(plotExportJsonBtn_, &QPushButton::clicked, this, &R9D11UiUtilPanel::onExportPlotJsonClicked);

    return page;
}

QWidget *R9D11UiUtilPanel::buildAffinityTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("d11AffinityTab"));
    auto *layout = new QVBoxLayout(page);

    // Section A: affinity-list
    auto *listBox = new QGroupBox(QStringLiteral("Process Enumeration (r9-ui-util affinity-list)"), page);
    auto *listLayout = new QVBoxLayout(listBox);

    auto *listBar = new QHBoxLayout();
    listBar->addWidget(new QLabel(QStringLiteral("Filter:"), listBox));
    affinityFilterEdit_ = new QLineEdit(listBox);
    affinityFilterEdit_->setObjectName(QStringLiteral("d11AffinityFilterEdit"));
    affinityFilterEdit_->setPlaceholderText(QStringLiteral("Filter by process name or PID..."));
    listBar->addWidget(affinityFilterEdit_, 1);

    listBar->addWidget(new QLabel(QStringLiteral("Logical CPUs:"), listBox));
    affinityLogicalCpusSpin_ = new QSpinBox(listBox);
    affinityLogicalCpusSpin_->setObjectName(QStringLiteral("d11AffinityLogicalCpusSpin"));
    affinityLogicalCpusSpin_->setRange(1, 1024);
    const int detectedThreads = QThread::idealThreadCount();
    const int initLogicalCpus = detectedThreads > 0 ? detectedThreads : 16;
    affinityLogicalCpusSpin_->setValue(initLogicalCpus);
    listBar->addWidget(affinityLogicalCpusSpin_);

    affinityRefreshBtn_ = new QPushButton(QStringLiteral("Refresh Processes"), listBox);
    affinityRefreshBtn_->setObjectName(QStringLiteral("d11AffinityRefreshBtn"));
    listBar->addWidget(affinityRefreshBtn_);
    listLayout->addLayout(listBar);

    affinityProcTable_ = new QTableWidget(listBox);
    affinityProcTable_->setObjectName(QStringLiteral("d11AffinityProcTable"));
    QStringList procCols;
    procCols << QStringLiteral("PID") << QStringLiteral("Process Name") << QStringLiteral("Status");
    configureReadOnlyTable(affinityProcTable_, procCols);
    affinityProcTable_->setMaximumHeight(170);
    listLayout->addWidget(affinityProcTable_);
    layout->addWidget(listBox);

    // Lower split: affinity-apply (left) & affinity-oc (right)
    auto *lowerRow = new QHBoxLayout();

    // Section B: affinity-apply (gated by r9ConfirmHardwareWrite)
    auto *applyBox = new QGroupBox(
        QStringLiteral("Affinity Apply (r9-ui-util affinity-apply, Write-Gated)"), page);
    auto *applyForm = new QFormLayout(applyBox);

    affinityModeCombo_ = new QComboBox(applyBox);
    affinityModeCombo_->setObjectName(QStringLiteral("d11AffinityModeCombo"));
    affinityModeCombo_->addItem(QStringLiteral("ALT+D (All Logical CPUs -> Target)"));
    affinityModeCombo_->addItem(QStringLiteral("ALT+E (Custom Thread List -> Target)"));
    affinityModeCombo_->addItem(QStringLiteral("ALT+F (Custom Thread List -> Target)"));
    affinityModeCombo_->addItem(QStringLiteral("Dump Affinity (Others -> Mask, Exempt Target)"));
    affinityModeCombo_->setCurrentIndex(1);
    applyForm->addRow(QStringLiteral("Mode:"), affinityModeCombo_);

    affinityTargetProcEdit_ = new QLineEdit(applyBox);
    affinityTargetProcEdit_->setObjectName(QStringLiteral("d11AffinityTargetProcEdit"));
    affinityTargetProcEdit_->setPlaceholderText(QStringLiteral("e.g. bench.exe or geekbench"));
    applyForm->addRow(QStringLiteral("Target / Exempt:"), affinityTargetProcEdit_);

    affinityThreadsEdit_ = new QLineEdit(
        initLogicalCpus >= 8 ? QStringLiteral("0 2 4 6") : QStringLiteral("0"), applyBox);
    affinityThreadsEdit_->setObjectName(QStringLiteral("d11AffinityThreadsEdit"));
    affinityThreadsEdit_->setPlaceholderText(QStringLiteral("Space-separated CPU IDs (supports >64 CPUs)"));
    applyForm->addRow(QStringLiteral("Thread IDs:"), affinityThreadsEdit_);

    affinityMaskPreviewLabel_ = new QLabel(QStringLiteral("Mask: --"), applyBox);
    affinityMaskPreviewLabel_->setObjectName(QStringLiteral("d11AffinityMaskPreviewLabel"));
    affinityMaskPreviewLabel_->setWordWrap(true);
    applyForm->addRow(QStringLiteral("Parsed Mask:"), affinityMaskPreviewLabel_);

    affinityApplyBtn_ = new QPushButton(QStringLiteral("Apply Affinity..."), applyBox);
    affinityApplyBtn_->setObjectName(QStringLiteral("d11AffinityApplyBtn"));
    applyForm->addRow(affinityApplyBtn_);
    lowerRow->addWidget(applyBox, 1);

    // Section C: affinity-oc (gated by r9ConfirmHardwareWrite)
    auto *ocBox = new QGroupBox(
        QStringLiteral("Hotkey OC Profile (r9-ui-util affinity-oc, <=1850 mV Cap, Write-Gated)"), page);
    auto *ocGrid = new QGridLayout(ocBox);

    ocGrid->addWidget(new QLabel(QStringLiteral("Profile:"), ocBox), 0, 0);
    ocProfileCombo_ = new QComboBox(ocBox);
    ocProfileCombo_->setObjectName(QStringLiteral("d11OcProfileCombo"));
    ocProfileCombo_->addItem(QStringLiteral("CTL+D (Profile 7)"));
    ocProfileCombo_->addItem(QStringLiteral("CTL+E (Profile 8)"));
    ocProfileCombo_->addItem(QStringLiteral("CTL+F (Profile 9)"));
    ocGrid->addWidget(ocProfileCombo_, 0, 1);

    ocGrid->addWidget(new QLabel(QStringLiteral("Platform:"), ocBox), 0, 2);
    ocPlatformCombo_ = new QComboBox(ocBox);
    ocPlatformCombo_->setObjectName(QStringLiteral("d11OcPlatformCombo"));
    ocPlatformCombo_->addItem(QStringLiteral("Intel ADL/RPL"));
    ocPlatformCombo_->addItem(QStringLiteral("Intel SPR"));
    ocPlatformCombo_->addItem(QStringLiteral("AMD Raphael/TR5"));
    ocGrid->addWidget(ocPlatformCombo_, 0, 3);

    ocGrid->addWidget(new QLabel(QStringLiteral("Cur Ratio:"), ocBox), 1, 0);
    ocCurrentRatioSpin_ = new QSpinBox(ocBox);
    ocCurrentRatioSpin_->setObjectName(QStringLiteral("d11OcCurrentRatioSpin"));
    ocCurrentRatioSpin_->setRange(1, 200);
    ocCurrentRatioSpin_->setValue(40);
    ocGrid->addWidget(ocCurrentRatioSpin_, 1, 1);

    ocGrid->addWidget(new QLabel(QStringLiteral("Cur VCore (mV):"), ocBox), 1, 2);
    ocCurrentVcoreSpin_ = new QSpinBox(ocBox);
    ocCurrentVcoreSpin_->setObjectName(QStringLiteral("d11OcCurrentVcoreSpin"));
    ocCurrentVcoreSpin_->setRange(100, 2500);
    ocCurrentVcoreSpin_->setValue(1200);
    ocGrid->addWidget(ocCurrentVcoreSpin_, 1, 3);

    ocEnableRatioCheck_ = new QCheckBox(QStringLiteral("Target Ratio:"), ocBox);
    ocEnableRatioCheck_->setObjectName(QStringLiteral("d11OcEnableRatioCheck"));
    ocEnableRatioCheck_->setChecked(true);
    ocGrid->addWidget(ocEnableRatioCheck_, 2, 0);
    ocTargetRatioSpin_ = new QDoubleSpinBox(ocBox);
    ocTargetRatioSpin_->setObjectName(QStringLiteral("d11OcTargetRatioSpin"));
    ocTargetRatioSpin_->setRange(1.0, 200.0);
    ocTargetRatioSpin_->setDecimals(2);
    ocTargetRatioSpin_->setSingleStep(0.25);
    ocTargetRatioSpin_->setValue(50.0);
    ocGrid->addWidget(ocTargetRatioSpin_, 2, 1);

    ocEnableVcoreCheck_ = new QCheckBox(QStringLiteral("Target VCore (mV):"), ocBox);
    ocEnableVcoreCheck_->setObjectName(QStringLiteral("d11OcEnableVcoreCheck"));
    ocEnableVcoreCheck_->setChecked(true);
    ocGrid->addWidget(ocEnableVcoreCheck_, 2, 2);
    ocTargetVcoreSpin_ = new QSpinBox(ocBox);
    ocTargetVcoreSpin_->setObjectName(QStringLiteral("d11OcTargetVcoreSpin"));
    ocTargetVcoreSpin_->setRange(100, 3000);
    ocTargetVcoreSpin_->setValue(1250);
    ocGrid->addWidget(ocTargetVcoreSpin_, 2, 3);

    ocEnableBclkCheck_ = new QCheckBox(QStringLiteral("Target BCLK (MHz):"), ocBox);
    ocEnableBclkCheck_->setObjectName(QStringLiteral("d11OcEnableBclkCheck"));
    ocEnableBclkCheck_->setChecked(false);
    ocGrid->addWidget(ocEnableBclkCheck_, 3, 0);
    ocTargetBclkSpin_ = new QDoubleSpinBox(ocBox);
    ocTargetBclkSpin_->setObjectName(QStringLiteral("d11OcTargetBclkSpin"));
    ocTargetBclkSpin_->setRange(50.0, 655.35);
    ocTargetBclkSpin_->setDecimals(2);
    ocTargetBclkSpin_->setValue(100.0);
    ocGrid->addWidget(ocTargetBclkSpin_, 3, 1);

    ocTr5EsCheck_ = new QCheckBox(QStringLiteral("TR5 ES (NULL guard)"), ocBox);
    ocTr5EsCheck_->setObjectName(QStringLiteral("d11OcTr5EsCheck"));
    ocTr5EsCheck_->setChecked(false);
    ocGrid->addWidget(ocTr5EsCheck_, 3, 2);

    auto *eclkRow = new QHBoxLayout();
    eclkRow->addWidget(new QLabel(QStringLiteral("eClk:"), ocBox));
    ocEclkModeSpin_ = new QSpinBox(ocBox);
    ocEclkModeSpin_->setObjectName(QStringLiteral("d11OcEclkModeSpin"));
    ocEclkModeSpin_->setRange(0, 2);
    ocEclkModeSpin_->setValue(0);
    eclkRow->addWidget(ocEclkModeSpin_);
    ocGrid->addLayout(eclkRow, 3, 3);

    ocHasSprBdfCheck_ = new QCheckBox(QStringLiteral("SPR PCI 8086:3252 BDF:"), ocBox);
    ocHasSprBdfCheck_->setObjectName(QStringLiteral("d11OcHasSprBdfCheck"));
    ocHasSprBdfCheck_->setChecked(false);
    ocGrid->addWidget(ocHasSprBdfCheck_, 4, 0, 1, 2);

    auto *bdfRow = new QHBoxLayout();
    ocSprBusSpin_ = new QSpinBox(ocBox);
    ocSprBusSpin_->setObjectName(QStringLiteral("d11OcSprBusSpin"));
    ocSprBusSpin_->setRange(0, 255);
    ocSprDevSpin_ = new QSpinBox(ocBox);
    ocSprDevSpin_->setObjectName(QStringLiteral("d11OcSprDevSpin"));
    ocSprDevSpin_->setRange(0, 31);
    ocSprFnSpin_ = new QSpinBox(ocBox);
    ocSprFnSpin_->setObjectName(QStringLiteral("d11OcSprFnSpin"));
    ocSprFnSpin_->setRange(0, 7);
    bdfRow->addWidget(ocSprBusSpin_);
    bdfRow->addWidget(new QLabel(QStringLiteral(":"), ocBox));
    bdfRow->addWidget(ocSprDevSpin_);
    bdfRow->addWidget(new QLabel(QStringLiteral("."), ocBox));
    bdfRow->addWidget(ocSprFnSpin_);
    ocGrid->addLayout(bdfRow, 4, 2, 1, 2);

    ocApplyBtn_ = new QPushButton(QStringLiteral("Apply OC Profile..."), ocBox);
    ocApplyBtn_->setObjectName(QStringLiteral("d11OcApplyBtn"));
    ocGrid->addWidget(ocApplyBtn_, 5, 0, 1, 4);

    ocResultLabel_ = new QLabel(QStringLiteral("OC trace: (idle)"), ocBox);
    ocResultLabel_->setObjectName(QStringLiteral("d11OcResultLabel"));
    ocResultLabel_->setWordWrap(true);
    ocGrid->addWidget(ocResultLabel_, 6, 0, 1, 4);

    lowerRow->addWidget(ocBox, 1);
    layout->addLayout(lowerRow);

    connect(affinityRefreshBtn_, &QPushButton::clicked,
            this, &R9D11UiUtilPanel::onAffinityRefreshClicked);
    connect(affinityFilterEdit_, &QLineEdit::textChanged,
            this, &R9D11UiUtilPanel::onAffinityFilterChanged);
    connect(affinityProcTable_, &QTableWidget::cellClicked,
            this, &R9D11UiUtilPanel::onAffinityProcessCellClicked);
    connect(affinityThreadsEdit_, &QLineEdit::textChanged,
            this, &R9D11UiUtilPanel::onAffinityThreadsEdited);
    connect(affinityLogicalCpusSpin_, static_cast<void (QSpinBox::*)(int)>(&QSpinBox::valueChanged),
            this, [this](int) { updateAffinityMaskPreview(); });
    connect(affinityApplyBtn_, &QPushButton::clicked,
            this, &R9D11UiUtilPanel::onAffinityApplyClicked);
    connect(ocApplyBtn_, &QPushButton::clicked,
            this, &R9D11UiUtilPanel::onOcApplyClicked);

    return page;
}

QWidget *R9D11UiUtilPanel::buildPfMonitorTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("d11PfMonitorTab"));
    auto *layout = new QVBoxLayout(page);

    auto *cfgGrid = new QGridLayout();
    cfgGrid->addWidget(new QLabel(QStringLiteral("VRM Code:"), page), 0, 0);
    pfVrmCodeSpin_ = new QSpinBox(page);
    pfVrmCodeSpin_->setObjectName(QStringLiteral("d11PfVrmCodeSpin"));
    pfVrmCodeSpin_->setRange(0, 255);
    pfVrmCodeSpin_->setValue(5);
    cfgGrid->addWidget(pfVrmCodeSpin_, 0, 1);

    cfgGrid->addWidget(new QLabel(QStringLiteral("VRM V (mV):"), page), 0, 2);
    pfVrmVoltSpin_ = new QDoubleSpinBox(page);
    pfVrmVoltSpin_->setObjectName(QStringLiteral("d11PfVrmVoltSpin"));
    pfVrmVoltSpin_->setRange(0.0, 3000.0);
    pfVrmVoltSpin_->setDecimals(1);
    pfVrmVoltSpin_->setSingleStep(10.0);
    pfVrmVoltSpin_->setValue(1250.0);
    cfgGrid->addWidget(pfVrmVoltSpin_, 0, 3);

    cfgGrid->addWidget(new QLabel(QStringLiteral("Power (W):"), page), 0, 4);
    pfVrmPowerSpin_ = new QDoubleSpinBox(page);
    pfVrmPowerSpin_->setObjectName(QStringLiteral("d11PfVrmPowerSpin"));
    pfVrmPowerSpin_->setRange(0.0, 2000.0);
    pfVrmPowerSpin_->setDecimals(1);
    pfVrmPowerSpin_->setValue(145.0);
    cfgGrid->addWidget(pfVrmPowerSpin_, 0, 5);

    cfgGrid->addWidget(new QLabel(QStringLiteral("VRM Temp (C):"), page), 0, 6);
    pfVrmTempSpin_ = new QDoubleSpinBox(page);
    pfVrmTempSpin_->setObjectName(QStringLiteral("d11PfVrmTempSpin"));
    pfVrmTempSpin_->setRange(0.0, 200.0);
    pfVrmTempSpin_->setDecimals(1);
    pfVrmTempSpin_->setValue(54.0);
    cfgGrid->addWidget(pfVrmTempSpin_, 0, 7);

    cfgGrid->addWidget(new QLabel(QStringLiteral("SIO VCore (mV):"), page), 1, 0);
    pfSioVcoreSpin_ = new QDoubleSpinBox(page);
    pfSioVcoreSpin_->setObjectName(QStringLiteral("d11PfSioVcoreSpin"));
    pfSioVcoreSpin_->setRange(0.0, 3000.0);
    pfSioVcoreSpin_->setDecimals(1);
    pfSioVcoreSpin_->setSingleStep(10.0);
    pfSioVcoreSpin_->setValue(1240.0);
    cfgGrid->addWidget(pfSioVcoreSpin_, 1, 1);

    pfSioFlag23bCheck_ = new QCheckBox(QStringLiteral("Flag23b (1.11x SIO)"), page);
    pfSioFlag23bCheck_->setObjectName(QStringLiteral("d11PfSioFlag23bCheck"));
    cfgGrid->addWidget(pfSioFlag23bCheck_, 1, 2, 1, 2);

    pfSioFlag23cCheck_ = new QCheckBox(QStringLiteral("Flag23c (SIO VCore)"), page);
    pfSioFlag23cCheck_->setObjectName(QStringLiteral("d11PfSioFlag23cCheck"));
    cfgGrid->addWidget(pfSioFlag23cCheck_, 1, 4, 1, 2);

    pfUseLiveMsrCheck_ = new QCheckBox(QStringLiteral("Read Live CPU MSR/Telemetry"), page);
    pfUseLiveMsrCheck_->setObjectName(QStringLiteral("d11PfUseLiveMsrCheck"));
    pfUseLiveMsrCheck_->setChecked(ctx_.transports.hasLowLevel());
    cfgGrid->addWidget(pfUseLiveMsrCheck_, 1, 6, 1, 2);

    cfgGrid->addWidget(new QLabel(QStringLiteral("Cores:"), page), 2, 0);
    pfCoresEdit_ = new QLineEdit(QStringLiteral("0 2 4 6"), page);
    pfCoresEdit_->setObjectName(QStringLiteral("d11PfCoresEdit"));
    cfgGrid->addWidget(pfCoresEdit_, 2, 1, 1, 3);

    cfgGrid->addWidget(new QLabel(QStringLiteral("TjMax (C):"), page), 2, 4);
    pfTjMaxSpin_ = new QSpinBox(page);
    pfTjMaxSpin_->setObjectName(QStringLiteral("d11PfTjMaxSpin"));
    pfTjMaxSpin_->setRange(60, 130);
    pfTjMaxSpin_->setValue(100);
    cfgGrid->addWidget(pfTjMaxSpin_, 2, 5);

    cfgGrid->addWidget(new QLabel(QStringLiteral("BCLK (MHz):"), page), 2, 6);
    pfBclkSpin_ = new QDoubleSpinBox(page);
    pfBclkSpin_->setObjectName(QStringLiteral("d11PfBclkSpin"));
    pfBclkSpin_->setRange(50.0, 250.0);
    pfBclkSpin_->setDecimals(2);
    pfBclkSpin_->setValue(100.0);
    cfgGrid->addWidget(pfBclkSpin_, 2, 7);

    pfManualVrmCheck_ = new QCheckBox(QStringLiteral("Manual VRM Input"), page);
    pfManualVrmCheck_->setObjectName(QStringLiteral("d11PfManualVrmCheck"));
    pfManualVrmCheck_->setChecked(!ctx_.transports.hasLowLevel());
    cfgGrid->addWidget(pfManualVrmCheck_, 3, 0, 1, 3);

    pfProbeLiveVrmCheck_ = new QCheckBox(QStringLiteral("Probe Live VRM"), page);
    pfProbeLiveVrmCheck_->setObjectName(QStringLiteral("d11PfProbeLiveVrmCheck"));
    pfProbeLiveVrmCheck_->setChecked(false);
    cfgGrid->addWidget(pfProbeLiveVrmCheck_, 3, 3, 1, 3);
    layout->addLayout(cfgGrid);

    // 8 PF Monitor channel checkboxes (matching mainwindow2 checkBox..checkBox_8)
    auto *chkRow = new QHBoxLayout();
    static const char *const kPfNames[8] = {
        "Voltage", "Power", "VRM Temp", "Avg Freq",
        "Slowest Core", "Fastest Core", "Avg Core Temp", "Hottest Core Temp"
    };
    for (int i = 0; i < 8; ++i) {
        auto *chk = new QCheckBox(QString::fromLatin1(kPfNames[i]), page);
        chk->setObjectName(QStringLiteral("d11PfCheck%1").arg(i));
        chk->setChecked(true);
        pfChannelChecks_[static_cast<std::size_t>(i)] = chk;
        chkRow->addWidget(chk);
        connect(chk, &QCheckBox::toggled, this, &R9D11UiUtilPanel::onPfChannelToggled);
    }
    layout->addLayout(chkRow);

    auto *actRow = new QHBoxLayout();
    pfSampleOnceBtn_ = new QPushButton(QStringLiteral("Sample Once"), page);
    pfSampleOnceBtn_->setObjectName(QStringLiteral("d11PfSampleOnceBtn"));
    pfToggleTimerBtn_ = new QPushButton(QStringLiteral("Start Live Poll"), page);
    pfToggleTimerBtn_->setObjectName(QStringLiteral("d11PfToggleTimerBtn"));
    pfToggleTimerBtn_->setCheckable(true);
    pfToggleTimerBtn_->setChecked(false);
    pfPollMsSpin_ = new QSpinBox(page);
    pfPollMsSpin_->setObjectName(QStringLiteral("d11PfPollMsSpin"));
    pfPollMsSpin_->setRange(100, 10000);
    pfPollMsSpin_->setValue(core::R84MainWindow2Model::kPfMonitorTimerMs);
    pfPollMsSpin_->setSuffix(QStringLiteral(" ms"));
    pfClearBtn_ = new QPushButton(QStringLiteral("Clear"), page);
    pfClearBtn_->setObjectName(QStringLiteral("d11PfClearBtn"));
    pfSendToExportBtn_ = new QPushButton(QStringLiteral("Send to Plot Export"), page);
    pfSendToExportBtn_->setObjectName(QStringLiteral("d11PfSendToExportBtn"));

    actRow->addWidget(pfSampleOnceBtn_);
    actRow->addWidget(pfToggleTimerBtn_);
    actRow->addWidget(pfPollMsSpin_);
    actRow->addWidget(pfClearBtn_);
    actRow->addWidget(pfSendToExportBtn_);
    actRow->addStretch(1);
    layout->addLayout(actRow);

    pfCurveWidget_ = new R9SimpleCurveWidget(page);
    pfCurveWidget_->setObjectName(QStringLiteral("d11PfCurveWidget"));
    pfCurveWidget_->setTitle(QStringLiteral("Power Freq Monitor"));
    pfCurveWidget_->setAxisLabels(QStringLiteral("Sample"), QStringLiteral("Telemetry"));
    layout->addWidget(pfCurveWidget_, 2);

    pfTooltipLabel_ = new QLabel(QStringLiteral("Latest tooltip: (no sample)"), page);
    pfTooltipLabel_->setObjectName(QStringLiteral("d11PfTooltipLabel"));
    pfTooltipLabel_->setWordWrap(true);
    layout->addWidget(pfTooltipLabel_);

    pfTable_ = new QTableWidget(page);
    pfTable_->setObjectName(QStringLiteral("d11PfTable"));
    QStringList pfCols;
    pfCols << QStringLiteral("Sample") << QStringLiteral("Driver")
           << QStringLiteral("Voltage (mV)") << QStringLiteral("Power (W)")
           << QStringLiteral("VRM Temp (C)") << QStringLiteral("Avg Freq")
           << QStringLiteral("Min Freq") << QStringLiteral("Max Freq")
           << QStringLiteral("Avg Temp") << QStringLiteral("Max Temp");
    configureReadOnlyTable(pfTable_, pfCols);
    pfTable_->setMaximumHeight(160);
    layout->addWidget(pfTable_, 1);

    connect(pfSampleOnceBtn_, &QPushButton::clicked,
            this, &R9D11UiUtilPanel::onPfSampleOnceClicked);
    connect(pfToggleTimerBtn_, &QPushButton::toggled,
            this, &R9D11UiUtilPanel::onPfToggleTimerToggled);
    connect(pfClearBtn_, &QPushButton::clicked,
            this, &R9D11UiUtilPanel::onPfClearClicked);
    connect(pfSendToExportBtn_, &QPushButton::clicked,
            this, &R9D11UiUtilPanel::onPfSendToExportClicked);

    return page;
}

QWidget *R9D11UiUtilPanel::buildVClampTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("d11VClampTab"));
    auto *layout = new QVBoxLayout(page);

    auto *cfgGrid = new QGridLayout();
    vclampIsAmdCheck_ = new QCheckBox(QStringLiteral("AMD (0x36/37 VMax, 0x38/39 VMin)"), page);
    vclampIsAmdCheck_->setObjectName(QStringLiteral("d11VClampIsAmdCheck"));
    vclampIsAmdCheck_->setChecked(false);
    cfgGrid->addWidget(vclampIsAmdCheck_, 0, 0, 1, 2);

    cfgGrid->addWidget(new QLabel(QStringLiteral("Board Product:"), page), 0, 2);
    vclampBoardProductEdit_ = new QLineEdit(QStringLiteral("Z790"), page);
    vclampBoardProductEdit_->setObjectName(QStringLiteral("d11VClampBoardProductEdit"));
    cfgGrid->addWidget(vclampBoardProductEdit_, 0, 3);

    cfgGrid->addWidget(new QLabel(QStringLiteral("Cold Temp (C):"), page), 0, 4);
    vclampColdTempSpin_ = new QDoubleSpinBox(page);
    vclampColdTempSpin_->setObjectName(QStringLiteral("d11VClampColdTempSpin"));
    vclampColdTempSpin_->setRange(0.0, 100.0);
    vclampColdTempSpin_->setValue(20.0);
    cfgGrid->addWidget(vclampColdTempSpin_, 0, 5);

    cfgGrid->addWidget(new QLabel(QStringLiteral("Hot Temp (C):"), page), 0, 6);
    vclampHotTempSpin_ = new QDoubleSpinBox(page);
    vclampHotTempSpin_->setObjectName(QStringLiteral("d11VClampHotTempSpin"));
    vclampHotTempSpin_->setRange(0.0, 100.0);
    vclampHotTempSpin_->setValue(80.0);
    cfgGrid->addWidget(vclampHotTempSpin_, 0, 7);

    cfgGrid->addWidget(new QLabel(QStringLiteral("Sample Temp (C):"), page), 1, 0);
    vclampSampleTempSpin_ = new QDoubleSpinBox(page);
    vclampSampleTempSpin_->setObjectName(QStringLiteral("d11VClampSampleTempSpin"));
    vclampSampleTempSpin_->setRange(-50.0, 150.0);
    vclampSampleTempSpin_->setValue(50.0);
    cfgGrid->addWidget(vclampSampleTempSpin_, 1, 1);

    cfgGrid->addWidget(new QLabel(QStringLiteral("SIO VCore (mV):"), page), 1, 2);
    vclampSioVcoreMvSpin_ = new QDoubleSpinBox(page);
    vclampSioVcoreMvSpin_->setObjectName(QStringLiteral("d11VClampSioVcoreMvSpin"));
    vclampSioVcoreMvSpin_->setRange(0.0, 3000.0);
    vclampSioVcoreMvSpin_->setDecimals(1);
    vclampSioVcoreMvSpin_->setValue(1150.0);
    cfgGrid->addWidget(vclampSioVcoreMvSpin_, 1, 3);

    // Offline/editable EC Bank 3 bytes 0x36..0x3B (6.25 mV/LSB)
    auto *ecRow = new QHBoxLayout();
    ecRow->addWidget(new QLabel(QStringLiteral("EC Bank 3:"), page));
    static const int kDefaultEcBytes[6] = {0x00, 0xE0, 0x00, 0xD0, 0x00, 0x90};
    for (int i = 0; i < 6; ++i) {
        const unsigned reg = 0x36u + static_cast<unsigned>(i);
        ecRow->addWidget(new QLabel(
            QStringLiteral("0x%1:").arg(QString::number(reg, 16).toUpper()), page));
        auto *sp = new QSpinBox(page);
        sp->setObjectName(QStringLiteral("d11VClampEc%1").arg(QString::number(reg, 16)));
        sp->setRange(0, 255);
        sp->setDisplayIntegerBase(16);
        sp->setPrefix(QStringLiteral("0x"));
        sp->setValue(kDefaultEcBytes[i]);
        vclampEcByteSpins_[static_cast<std::size_t>(i)] = sp;
        ecRow->addWidget(sp);
    }
    ecRow->addStretch(1);
    layout->addLayout(cfgGrid);
    layout->addLayout(ecRow);

    auto *actRow = new QHBoxLayout();
    vclampDetectHostBtn_ = new QPushButton(QStringLiteral("Detect Host"), page);
    vclampDetectHostBtn_->setObjectName(QStringLiteral("d11VClampDetectHostBtn"));
    vclampReadLiveBtn_ = new QPushButton(QStringLiteral("Read EC Bank 3 (Live)"), page);
    vclampReadLiveBtn_->setObjectName(QStringLiteral("d11VClampReadLiveBtn"));
    vclampEvalOfflineBtn_ = new QPushButton(QStringLiteral("Evaluate EC Bytes (Offline)"), page);
    vclampEvalOfflineBtn_->setObjectName(QStringLiteral("d11VClampEvalOfflineBtn"));
    vclampToggleTimerBtn_ = new QPushButton(QStringLiteral("Start Live Poll"), page);
    vclampToggleTimerBtn_->setObjectName(QStringLiteral("d11VClampToggleTimerBtn"));
    vclampToggleTimerBtn_->setCheckable(true);
    vclampToggleTimerBtn_->setChecked(false);
    vclampPollMsSpin_ = new QSpinBox(page);
    vclampPollMsSpin_->setObjectName(QStringLiteral("d11VClampPollMsSpin"));
    vclampPollMsSpin_->setRange(50, 5000);
    vclampPollMsSpin_->setValue(core::R84MainWindow2Model::kDynamicVClampTimerMs);
    vclampPollMsSpin_->setSuffix(QStringLiteral(" ms"));
    vclampClearBtn_ = new QPushButton(QStringLiteral("Clear"), page);
    vclampClearBtn_->setObjectName(QStringLiteral("d11VClampClearBtn"));
    vclampSendToExportBtn_ = new QPushButton(QStringLiteral("Send to Plot Export"), page);
    vclampSendToExportBtn_->setObjectName(QStringLiteral("d11VClampSendToExportBtn"));

    actRow->addWidget(vclampDetectHostBtn_);
    actRow->addWidget(vclampReadLiveBtn_);
    actRow->addWidget(vclampEvalOfflineBtn_);
    actRow->addWidget(vclampToggleTimerBtn_);
    actRow->addWidget(vclampPollMsSpin_);
    actRow->addWidget(vclampClearBtn_);
    actRow->addWidget(vclampSendToExportBtn_);
    actRow->addStretch(1);
    layout->addLayout(actRow);

    vclampCurveWidget_ = new R9SimpleCurveWidget(page);
    vclampCurveWidget_->setObjectName(QStringLiteral("d11VClampCurveWidget"));
    vclampCurveWidget_->setTitle(QStringLiteral("Dynamic VClamp (EC Bank 3 @ 6.25 mV/LSB)"));
    vclampCurveWidget_->setAxisLabels(QStringLiteral("Temperature (C)"), QStringLiteral("Voltage (mV)"));
    layout->addWidget(vclampCurveWidget_, 2);

    vclampSummaryLabel_ = new QLabel(QStringLiteral("VClamp summary: (no sample)"), page);
    vclampSummaryLabel_->setObjectName(QStringLiteral("d11VClampSummaryLabel"));
    vclampSummaryLabel_->setWordWrap(true);
    layout->addWidget(vclampSummaryLabel_);

    vclampTable_ = new QTableWidget(page);
    vclampTable_->setObjectName(QStringLiteral("d11VClampTable"));
    QStringList vcCols;
    vcCols << QStringLiteral("Step") << QStringLiteral("Temp (C)")
           << QStringLiteral("Raw SIO (mV)") << QStringLiteral("Effective (mV)")
           << QStringLiteral("1.11x") << QStringLiteral("Zone");
    configureReadOnlyTable(vclampTable_, vcCols);
    vclampTable_->setMaximumHeight(150);
    layout->addWidget(vclampTable_, 1);

    connect(vclampIsAmdCheck_, &QCheckBox::toggled, this, [this](bool) {
        vclampAmdUserSet_ = true;
    });
    connect(vclampBoardProductEdit_, &QLineEdit::textChanged, this, [this](const QString &) {
        vclampBoardUserSet_ = true;
    });
    connect(vclampDetectHostBtn_, &QPushButton::clicked,
            this, &R9D11UiUtilPanel::onVClampDetectHostClicked);
    connect(vclampReadLiveBtn_, &QPushButton::clicked,
            this, &R9D11UiUtilPanel::onVClampLiveClicked);
    connect(vclampEvalOfflineBtn_, &QPushButton::clicked,
            this, &R9D11UiUtilPanel::onVClampOfflineClicked);
    connect(vclampToggleTimerBtn_, &QPushButton::toggled,
            this, &R9D11UiUtilPanel::onVClampToggleTimerToggled);
    connect(vclampClearBtn_, &QPushButton::clicked,
            this, &R9D11UiUtilPanel::onVClampClearClicked);
    connect(vclampSendToExportBtn_, &QPushButton::clicked,
            this, &R9D11UiUtilPanel::onVClampSendToExportClicked);

    return page;
}

QWidget *R9D11UiUtilPanel::buildIntelTempFreqTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("d11IntelTempFreqTab"));
    auto *layout = new QVBoxLayout(page);

    auto *cfgGrid = new QGridLayout();
    cfgGrid->addWidget(new QLabel(QStringLiteral("Physical Core Logical IDs:"), page), 0, 0);
    intelCoresEdit_ = new QLineEdit(QStringLiteral("0 2 4 6"), page);
    intelCoresEdit_->setObjectName(QStringLiteral("d11IntelCoresEdit"));
    cfgGrid->addWidget(intelCoresEdit_, 0, 1, 1, 2);

    cfgGrid->addWidget(new QLabel(QStringLiteral("TjMax (C):"), page), 0, 3);
    intelTjMaxSpin_ = new QSpinBox(page);
    intelTjMaxSpin_->setObjectName(QStringLiteral("d11IntelTjMaxSpin"));
    intelTjMaxSpin_->setRange(60, 130);
    intelTjMaxSpin_->setValue(100);
    cfgGrid->addWidget(intelTjMaxSpin_, 0, 4);

    cfgGrid->addWidget(new QLabel(QStringLiteral("BCLK (MHz):"), page), 0, 5);
    intelBclkSpin_ = new QDoubleSpinBox(page);
    intelBclkSpin_->setObjectName(QStringLiteral("d11IntelBclkSpin"));
    intelBclkSpin_->setRange(50.0, 250.0);
    intelBclkSpin_->setDecimals(2);
    intelBclkSpin_->setValue(100.0);
    cfgGrid->addWidget(intelBclkSpin_, 0, 6);

    intelArlNvlCheck_ = new QCheckBox(QStringLiteral("ARL/NVL Granular Offset"), page);
    intelArlNvlCheck_->setObjectName(QStringLiteral("d11IntelArlNvlCheck"));
    cfgGrid->addWidget(intelArlNvlCheck_, 1, 0);

    intelGranularEdit_ = new QLineEdit(page);
    intelGranularEdit_->setObjectName(QStringLiteral("d11IntelGranularEdit"));
    intelGranularEdit_->setPlaceholderText(QStringLiteral("Optional per-core granular minus (e.g. 17 0 33 0)"));
    cfgGrid->addWidget(intelGranularEdit_, 1, 1, 1, 3);

    cfgGrid->addWidget(new QLabel(QStringLiteral("Plot Metric:"), page), 1, 4);
    intelPlotMetricCombo_ = new QComboBox(page);
    intelPlotMetricCombo_->setObjectName(QStringLiteral("d11IntelPlotMetricCombo"));
    intelPlotMetricCombo_->addItem(QStringLiteral("Frequencies (MHz)"));
    intelPlotMetricCombo_->addItem(QStringLiteral("Temperatures (C)"));
    intelPlotMetricCombo_->addItem(QStringLiteral("Both (Freq MHz & Temp x50)"));
    cfgGrid->addWidget(intelPlotMetricCombo_, 1, 5, 1, 2);
    layout->addLayout(cfgGrid);

    auto *actRow = new QHBoxLayout();
    intelSampleOnceBtn_ = new QPushButton(QStringLiteral("Sample MSR 0x19C & 0x198"), page);
    intelSampleOnceBtn_->setObjectName(QStringLiteral("d11IntelSampleOnceBtn"));
    intelToggleTimerBtn_ = new QPushButton(QStringLiteral("Start Live Poll"), page);
    intelToggleTimerBtn_->setObjectName(QStringLiteral("d11IntelToggleTimerBtn"));
    intelToggleTimerBtn_->setCheckable(true);
    intelToggleTimerBtn_->setChecked(false);
    intelPollMsSpin_ = new QSpinBox(page);
    intelPollMsSpin_->setObjectName(QStringLiteral("d11IntelPollMsSpin"));
    intelPollMsSpin_->setRange(100, 10000);
    intelPollMsSpin_->setValue(1000);
    intelPollMsSpin_->setSuffix(QStringLiteral(" ms"));
    intelClearBtn_ = new QPushButton(QStringLiteral("Clear"), page);
    intelClearBtn_->setObjectName(QStringLiteral("d11IntelClearBtn"));
    intelSendToExportBtn_ = new QPushButton(QStringLiteral("Send to Plot Export"), page);
    intelSendToExportBtn_->setObjectName(QStringLiteral("d11IntelSendToExportBtn"));

    actRow->addWidget(intelSampleOnceBtn_);
    actRow->addWidget(intelToggleTimerBtn_);
    actRow->addWidget(intelPollMsSpin_);
    actRow->addWidget(intelClearBtn_);
    actRow->addWidget(intelSendToExportBtn_);
    actRow->addStretch(1);
    layout->addLayout(actRow);

    intelCurveWidget_ = new R9SimpleCurveWidget(page);
    intelCurveWidget_->setObjectName(QStringLiteral("d11IntelCurveWidget"));
    intelCurveWidget_->setTitle(QStringLiteral("Intel Core Temp (MSR 0x19C) & Freq (MSR 0x198)"));
    intelCurveWidget_->setAxisLabels(QStringLiteral("Sample"), QStringLiteral("Frequency (MHz)"));
    layout->addWidget(intelCurveWidget_, 2);

    intelSummaryLabel_ = new QLabel(QStringLiteral("Intel Temp/Freq: (no sample)"), page);
    intelSummaryLabel_->setObjectName(QStringLiteral("d11IntelSummaryLabel"));
    intelSummaryLabel_->setWordWrap(true);
    layout->addWidget(intelSummaryLabel_);

    intelTable_ = new QTableWidget(page);
    intelTable_->setObjectName(QStringLiteral("d11IntelTable"));
    QStringList itCols;
    itCols << QStringLiteral("Sample") << QStringLiteral("CPUs")
           << QStringLiteral("MSR") << QStringLiteral("Avg Temp (C)")
           << QStringLiteral("Max Temp (C)") << QStringLiteral("Avg Freq (MHz)")
           << QStringLiteral("Min Freq (MHz)") << QStringLiteral("Max Freq (MHz)")
           << QStringLiteral("Exact Avg (MHz)") << QStringLiteral("BCLK (MHz)");
    configureReadOnlyTable(intelTable_, itCols);
    intelTable_->setMaximumHeight(160);
    layout->addWidget(intelTable_, 1);

    connect(intelSampleOnceBtn_, &QPushButton::clicked,
            this, &R9D11UiUtilPanel::onIntelSampleOnceClicked);
    connect(intelToggleTimerBtn_, &QPushButton::toggled,
            this, &R9D11UiUtilPanel::onIntelToggleTimerToggled);
    connect(intelClearBtn_, &QPushButton::clicked,
            this, &R9D11UiUtilPanel::onIntelClearClicked);
    connect(intelPlotMetricCombo_, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D11UiUtilPanel::onIntelPlotMetricChanged);
    connect(intelSendToExportBtn_, &QPushButton::clicked,
            this, &R9D11UiUtilPanel::onIntelSendToExportClicked);

    return page;
}

// ============================================================================
// 1. font-size Implementation
// ============================================================================

core::R84FontApplyResult R9D11UiUtilPanel::applyFontSizeFromUi() {
    return applyFontSizeValue(fontSpinBox_->value(),
                              fontClampCheck_->isChecked(),
                              fontApplyAppCheck_->isChecked());
}

core::R84FontApplyResult R9D11UiUtilPanel::applyFontSizeValue(int pointSize,
                                                              bool clampOutOfRange,
                                                              bool applyToQApp) {
    const std::string text = std::to_string(pointSize);
    lastFontResult_ = fontModel_.applyFontSize(
        text, core::R84S07Mode::SafeHardwareMode, clampOutOfRange);

    if (!lastFontResult_.applied) {
        const QString msg = QStringLiteral("Font size rejected (err=%1): %2")
                                .arg(lastFontResult_.error)
                                .arg(QString::fromStdString(lastFontResult_.feedback));
        fontResultLabel_->setText(msg);
        setStatus(msg, true);
        return lastFontResult_;
    }

    const int appliedPt = lastFontResult_.appliedPointSize;

    // Update preview labels preserving family, bold weight, and monospace fixedPitch
    QLabel *const previews[3] = {fontPreviewSans_, fontPreviewBold_, fontPreviewMono_};
    for (int i = 0; i < 3; ++i) {
        if (!previews[i]) continue;
        QFont f = previews[i]->font();
        f.setPointSize(appliedPt);
        previews[i]->setFont(f);
        previews[i]->updateGeometry();
        previews[i]->update();
    }

    // Exact New-ELF (0x502280) live QApplication update: mutate ONLY pointSize per widget
    if (applyToQApp && qApp) {
        QFont appFont = QApplication::font();
        appFont.setPointSize(appliedPt);
        QApplication::setFont(appFont);

        const QWidgetList widgets = QApplication::allWidgets();
        for (int i = 0; i < widgets.size(); ++i) {
            QWidget *w = widgets.at(i);
            if (!w) continue;
            QFont wf = w->font();
            wf.setPointSize(appliedPt);
            w->setFont(wf);
            w->updateGeometry();
            w->update();
        }
        const QString ss = qApp->styleSheet();
        if (!ss.isEmpty()) {
            qApp->setStyleSheet(ss);
        }
    }

    {
        QSignalBlocker sbSpin(fontSpinBox_);
        QSignalBlocker sbSlider(fontSlider_);
        fontSpinBox_->setValue(appliedPt);
        const int clampedSlider = std::max(
            core::R84FontControlModel::kMinSafePointSize,
            std::min(core::R84FontControlModel::kMaxSafePointSize, appliedPt));
        fontSlider_->setValue(clampedSlider);
    }

    const QString summary = QStringLiteral(
                                "Applied %1 pt%2 | model widgets=%3 | families preserved=%4 | refreshes=%5")
                                .arg(appliedPt)
                                .arg(lastFontResult_.clamped ? QStringLiteral(" (clamped)") : QString())
                                .arg(lastFontResult_.widgetsUpdated)
                                .arg(lastFontResult_.preservedWidgetFamilies ? QStringLiteral("true")
                                                                             : QStringLiteral("false"))
                                .arg(lastFontResult_.stylesheetRefreshes);
    fontResultLabel_->setText(summary);
    setStatus(summary, false);
    return lastFontResult_;
}

void R9D11UiUtilPanel::onFontSliderChanged(int value) {
    QSignalBlocker sb(fontSpinBox_);
    fontSpinBox_->setValue(value);
    // Live preview updates immediately as slider moves without mutating global qApp until Apply
    QLabel *const previews[3] = {fontPreviewSans_, fontPreviewBold_, fontPreviewMono_};
    for (int i = 0; i < 3; ++i) {
        if (!previews[i]) continue;
        QFont f = previews[i]->font();
        f.setPointSize(value);
        previews[i]->setFont(f);
    }
}

void R9D11UiUtilPanel::onFontSpinChanged(int value) {
    if (value >= core::R84FontControlModel::kMinSafePointSize &&
        value <= core::R84FontControlModel::kMaxSafePointSize) {
        QSignalBlocker sb(fontSlider_);
        fontSlider_->setValue(value);
    }
}

void R9D11UiUtilPanel::onApplyFontClicked() {
    (void)applyFontSizeFromUi();
}

void R9D11UiUtilPanel::onResetFontClicked() {
    (void)applyFontSizeValue(core::R84FontControlModel::kDefaultPointSize,
                             false,
                             fontApplyAppCheck_->isChecked());
}

// ============================================================================
// 2. plot-export Implementation
// ============================================================================

void R9D11UiUtilPanel::loadPlotPreset(int presetIndex) {
    QVector<R9SimpleCurveWidget::Series> series;
    QString title;
    QString xLabel;
    QString yLabel;

    if (presetIndex == 0) {
        title = QStringLiteral("PF Monitor Export");
        xLabel = QStringLiteral("Sample");
        yLabel = QStringLiteral("Telemetry");
        for (std::size_t i = 0; i < core::R84ChartModel::kGroupCount; ++i) {
            const core::R84SeriesModel &sm = pfModel_.chart().group(i).s1;
            if (!sm.visible || sm.points.empty()) continue;
            QVector<QPointF> pts;
            pts.reserve(static_cast<int>(sm.points.size()));
            for (std::size_t p = 0; p < sm.points.size(); ++p) {
                pts.push_back(QPointF(sm.points[p].x, sm.points[p].y));
            }
            series.push_back(R9SimpleCurveWidget::Series(
                QString::fromStdString(sm.name), seriesColorAt(static_cast<int>(i)), pts, true));
        }
        if (series.isEmpty()) {
            setStatus(QStringLiteral("PF Monitor has no samples yet; run Sample Once first."), false);
            return;
        }
    } else if (presetIndex == 1) {
        title = QStringLiteral("Dynamic VClamp Export");
        xLabel = QStringLiteral("Temperature (C)");
        yLabel = QStringLiteral("Voltage (mV)");
        if (lastVClampCurves_.vMaxCurve.empty() && lastVClampCurves_.vMinCurve.empty()) {
            setStatus(QStringLiteral("Dynamic VClamp has no curves yet; evaluate live or offline first."), false);
            return;
        }
        QVector<QPointF> vmaxPts;
        for (std::size_t i = 0; i < lastVClampCurves_.vMaxCurve.size(); ++i) {
            vmaxPts.push_back(QPointF(lastVClampCurves_.vMaxCurve[i].x,
                                      lastVClampCurves_.vMaxCurve[i].y));
        }
        QVector<QPointF> vminPts;
        for (std::size_t i = 0; i < lastVClampCurves_.vMinCurve.size(); ++i) {
            vminPts.push_back(QPointF(lastVClampCurves_.vMinCurve[i].x,
                                      lastVClampCurves_.vMinCurve[i].y));
        }
        series.push_back(R9SimpleCurveWidget::Series(QStringLiteral("VMax"), QColor(0xff, 0x70, 0x43), vmaxPts, true));
        series.push_back(R9SimpleCurveWidget::Series(QStringLiteral("VMin"), QColor(0x29, 0xb6, 0xf6), vminPts, true));
        QVector<QPointF> curPt;
        curPt.push_back(QPointF(lastVClampSample_.tempC - 0.2, lastVClampSample_.voltageMv - 1.0));
        curPt.push_back(QPointF(lastVClampSample_.tempC, lastVClampSample_.voltageMv));
        curPt.push_back(QPointF(lastVClampSample_.tempC + 0.2, lastVClampSample_.voltageMv + 1.0));
        series.push_back(R9SimpleCurveWidget::Series(QStringLiteral("Current Position"), QColor(0x66, 0xbb, 0x6a), curPt, true));
    } else if (presetIndex == 2) {
        title = QStringLiteral("Intel Temp/Freq Export");
        xLabel = QStringLiteral("Sample");
        yLabel = QStringLiteral("Value");
        if (intelSamples_.empty()) {
            setStatus(QStringLiteral("Intel Temp/Freq has no samples yet; run a sample first."), false);
            return;
        }
        QVector<QPointF> avgFreqPts;
        QVector<QPointF> maxFreqPts;
        QVector<QPointF> avgTempPts;
        QVector<QPointF> maxTempPts;
        for (std::size_t i = 0; i < intelSamples_.size(); ++i) {
            const IntelSamplePoint &sp = intelSamples_[i];
            avgFreqPts.push_back(QPointF(sp.sampleIndex, sp.avgFreqMhz));
            maxFreqPts.push_back(QPointF(sp.sampleIndex, sp.maxFreqMhz));
            avgTempPts.push_back(QPointF(sp.sampleIndex, static_cast<double>(sp.avgTempC)));
            maxTempPts.push_back(QPointF(sp.sampleIndex, static_cast<double>(sp.maxTempC)));
        }
        series.push_back(R9SimpleCurveWidget::Series(QStringLiteral("Avg Freq (MHz)"), seriesColorAt(0), avgFreqPts, true));
        series.push_back(R9SimpleCurveWidget::Series(QStringLiteral("Max Freq (MHz)"), seriesColorAt(3), maxFreqPts, true));
        series.push_back(R9SimpleCurveWidget::Series(QStringLiteral("Avg Temp (C)"), seriesColorAt(2), avgTempPts, true));
        series.push_back(R9SimpleCurveWidget::Series(QStringLiteral("Max Temp (C)"), seriesColorAt(7), maxTempPts, true));
    } else if (presetIndex == 4) {
        const core::R84MainWindow2Model cs = core::R84MainWindow2Model::createMode1(2, 0u);
        title = QString::fromStdString(cs.chartTitle());
        xLabel = QStringLiteral("Num Cores");
        yLabel = QStringLiteral("Normalized Score");
        const std::vector<std::string> &names = cs.staticSeriesNames();
        for (std::size_t i = 0; i < names.size(); ++i) {
            const std::vector<core::R84Point2D> &srcPts = cs.chart().group(i).s1.points;
            QVector<QPointF> pts;
            pts.reserve(static_cast<int>(srcPts.size()));
            for (std::size_t p = 0; p < srcPts.size(); ++p) {
                pts.push_back(QPointF(srcPts[p].x, srcPts[p].y));
            }
            series.push_back(R9SimpleCurveWidget::Series(
                QString::fromStdString(names[i]), seriesColorAt(static_cast<int>(i)), pts, true));
        }
    } else {
        // Default preset 3: Sample V/F Curve validated through R84MWindow4Model (safe RGB + bounds)
        std::vector<std::vector<core::R84Point2D>> rawCurves(2u);
        rawCurves[0].push_back(core::R84Point2D(950.0, 4200.0));
        rawCurves[0].push_back(core::R84Point2D(1050.0, 4700.0));
        rawCurves[0].push_back(core::R84Point2D(1180.0, 5200.0));
        rawCurves[0].push_back(core::R84Point2D(1300.0, 5600.0));
        rawCurves[1].push_back(core::R84Point2D(950.0, 4100.0));
        rawCurves[1].push_back(core::R84Point2D(1050.0, 4550.0));
        rawCurves[1].push_back(core::R84Point2D(1180.0, 5050.0));
        rawCurves[1].push_back(core::R84Point2D(1300.0, 5450.0));

        std::vector<std::string> labels;
        labels.push_back("Sample V/F Curve");
        labels.push_back("Voltage (mV)");
        labels.push_back("Frequency (MHz)");
        labels.push_back("Curve by Setting");
        labels.push_back("Curve by Vout");

        const core::R84MWindow4Model mw4(rawCurves, labels, core::R84S07Mode::SafeHardwareMode);
        title = QString::fromStdString(mw4.title());
        xLabel = QString::fromStdString(mw4.xLabel());
        yLabel = QString::fromStdString(mw4.yLabel());
        for (std::size_t c = 0; c < rawCurves.size(); ++c) {
            QVector<QPointF> pts;
            for (std::size_t p = 0; p < rawCurves[c].size(); ++p) {
                pts.push_back(QPointF(rawCurves[c][p].x, rawCurves[c][p].y));
            }
            const core::R84ColorRgb rgb = mw4.curveColors()[c];
            series.push_back(R9SimpleCurveWidget::Series(
                QString::fromStdString(mw4.curveNames()[c]),
                QColor(static_cast<int>(rgb.r), static_cast<int>(rgb.g), static_cast<int>(rgb.b)),
                pts,
                true));
        }
    }

    (void)loadPlotCurves(title, xLabel, yLabel, series);
}

bool R9D11UiUtilPanel::loadPlotCurves(const QString &title,
                                      const QString &xLabel,
                                      const QString &yLabel,
                                      const QVector<R9SimpleCurveWidget::Series> &series) {
    exportPlotTitle_ = title;
    exportPlotXLabel_ = xLabel;
    exportPlotYLabel_ = yLabel;
    exportPlotSeries_ = series;

    exportCurvePlot_->setTitle(title);
    exportCurvePlot_->setAxisLabels(xLabel, yLabel);
    exportCurvePlot_->setSeries(series);

    plotDataTable_->setRowCount(0);
    std::vector<std::vector<core::R84Point2D>> coreCurves;
    coreCurves.reserve(static_cast<std::size_t>(series.size()));

    for (int i = 0; i < series.size(); ++i) {
        const R9SimpleCurveWidget::Series &s = series.at(i);
        std::vector<core::R84Point2D> cpts;
        cpts.reserve(static_cast<std::size_t>(s.points.size()));
        for (int j = 0; j < s.points.size(); ++j) {
            const QPointF pt = s.points.at(j);
            cpts.push_back(core::R84Point2D(pt.x(), pt.y()));
            const int row = plotDataTable_->rowCount();
            plotDataTable_->insertRow(row);
            plotDataTable_->setItem(row, 0, new QTableWidgetItem(s.name));
            plotDataTable_->setItem(row, 1, new QTableWidgetItem(QString::number(pt.x(), 'g', 8)));
            plotDataTable_->setItem(row, 2, new QTableWidgetItem(QString::number(pt.y(), 'g', 8)));
        }
        coreCurves.push_back(std::move(cpts));
    }

    const core::R84CurveBounds b = core::computeCurveBounds(coreCurves, 0.001);
    const std::array<double, 5> xt = core::computeFiveTicks(b.minX, b.maxX);
    const std::array<double, 5> yt = core::computeFiveTicks(b.minY, b.maxY);

    plotBoundsLabel_->setText(
        QStringLiteral("Bounds: X=[%1, %2] (span %3, mid %4) | Y=[%5, %6] (span %7, mid %8) | rows=%9")
            .arg(QString::number(b.minX, 'g', 6),
                 QString::number(b.maxX, 'g', 6),
                 QString::number(b.spanX, 'g', 6),
                 QString::number(xt[2], 'g', 6),
                 QString::number(b.minY, 'g', 6),
                 QString::number(b.maxY, 'g', 6),
                 QString::number(b.spanY, 'g', 6),
                 QString::number(yt[2], 'g', 6),
                 QString::number(plotDataTable_->rowCount())));

    setStatus(QStringLiteral("Loaded plot '%1' (%2 series).").arg(title).arg(series.size()), false);
    return true;
}

QString R9D11UiUtilPanel::buildPlotExportCsv() const {
    return r9ExportTableToCsv(plotDataTable_);
}

QString R9D11UiUtilPanel::buildPlotExportJson() const {
    std::vector<std::vector<core::R84Point2D>> coreCurves;
    QJsonArray seriesArr;
    for (int i = 0; i < exportPlotSeries_.size(); ++i) {
        const R9SimpleCurveWidget::Series &s = exportPlotSeries_.at(i);
        QJsonObject sObj;
        sObj.insert(QStringLiteral("name"), s.name);
        sObj.insert(QStringLiteral("visible"), s.visible);
        QJsonArray ptsArr;
        std::vector<core::R84Point2D> cpts;
        for (int j = 0; j < s.points.size(); ++j) {
            QJsonArray pair;
            pair.append(s.points.at(j).x());
            pair.append(s.points.at(j).y());
            ptsArr.append(pair);
            cpts.push_back(core::R84Point2D(s.points.at(j).x(), s.points.at(j).y()));
        }
        sObj.insert(QStringLiteral("points"), ptsArr);
        seriesArr.append(sObj);
        coreCurves.push_back(std::move(cpts));
    }

    const core::R84CurveBounds b = core::computeCurveBounds(coreCurves, 0.001);
    QJsonObject boundsObj;
    boundsObj.insert(QStringLiteral("valid"), b.valid);
    boundsObj.insert(QStringLiteral("min_x"), b.minX);
    boundsObj.insert(QStringLiteral("max_x"), b.maxX);
    boundsObj.insert(QStringLiteral("min_y"), b.minY);
    boundsObj.insert(QStringLiteral("max_y"), b.maxY);
    boundsObj.insert(QStringLiteral("span_x"), b.spanX);
    boundsObj.insert(QStringLiteral("span_y"), b.spanY);

    QJsonObject root;
    root.insert(QStringLiteral("title"), exportPlotTitle_);
    root.insert(QStringLiteral("x_label"), exportPlotXLabel_);
    root.insert(QStringLiteral("y_label"), exportPlotYLabel_);
    root.insert(QStringLiteral("bounds"), boundsObj);
    root.insert(QStringLiteral("series"), seriesArr);

    const QJsonDocument rowsDoc = QJsonDocument::fromJson(r9ExportTableToJson(plotDataTable_).toUtf8());
    root.insert(QStringLiteral("rows"), rowsDoc.isArray() ? rowsDoc.array() : QJsonArray());

    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented));
}

bool R9D11UiUtilPanel::exportPlotCsv(const QString &directPath) {
    QString err;
    const QString csv = buildPlotExportCsv();
    const bool ok = r9SaveTextFileOrPrompt(
        this,
        QStringLiteral("Export Plot CSV"),
        QStringLiteral("CSV Files (*.csv);;All Files (*)"),
        csv,
        directPath,
        suppressDialogs_,
        &err);
    if (!ok) {
        setStatus(QStringLiteral("Plot CSV export failed: %1")
                      .arg(err.isEmpty() ? QStringLiteral("cancelled") : err),
                  true);
        return false;
    }
    setStatus(QStringLiteral("Exported %1 plot row(s) to CSV.").arg(plotDataTable_->rowCount()), false);
    return true;
}

bool R9D11UiUtilPanel::exportPlotJson(const QString &directPath) {
    QString err;
    const QString json = buildPlotExportJson();
    const bool ok = r9SaveTextFileOrPrompt(
        this,
        QStringLiteral("Export Plot JSON"),
        QStringLiteral("JSON Files (*.json);;All Files (*)"),
        json,
        directPath,
        suppressDialogs_,
        &err);
    if (!ok) {
        setStatus(QStringLiteral("Plot JSON export failed: %1")
                      .arg(err.isEmpty() ? QStringLiteral("cancelled") : err),
                  true);
        return false;
    }
    setStatus(QStringLiteral("Exported %1 series to JSON.").arg(exportPlotSeries_.size()), false);
    return true;
}

bool R9D11UiUtilPanel::importPlotJsonText(const QString &jsonText) {
    QJsonParseError parseErr;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonText.toUtf8(), &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        setStatus(QStringLiteral("Invalid plot JSON: %1").arg(parseErr.errorString()), true);
        return false;
    }
    const QJsonObject root = doc.object();
    const QJsonValue seriesVal = root.value(QStringLiteral("series"));
    if (!seriesVal.isArray()) {
        setStatus(QStringLiteral("Plot JSON missing 'series' array"), true);
        return false;
    }
    const QJsonArray arr = seriesVal.toArray();
    QVector<R9SimpleCurveWidget::Series> loaded;
    for (int i = 0; i < arr.size(); ++i) {
        if (!arr.at(i).isObject()) continue;
        const QJsonObject sObj = arr.at(i).toObject();
        const QString name = sObj.value(QStringLiteral("name")).toString(
            QStringLiteral("Series %1").arg(i));
        const bool vis = sObj.value(QStringLiteral("visible")).toBool(true);
        const QJsonArray ptsArr = sObj.value(QStringLiteral("points")).toArray();
        QVector<QPointF> pts;
        for (int j = 0; j < ptsArr.size(); ++j) {
            if (!ptsArr.at(j).isArray()) continue;
            const QJsonArray pair = ptsArr.at(j).toArray();
            if (pair.size() < 2) continue;
            pts.push_back(QPointF(pair.at(0).toDouble(), pair.at(1).toDouble()));
        }
        loaded.push_back(R9SimpleCurveWidget::Series(name, seriesColorAt(i), pts, vis));
    }
    if (loaded.isEmpty()) {
        setStatus(QStringLiteral("Plot JSON contained no valid series"), true);
        return false;
    }
    const QString title = root.value(QStringLiteral("title")).toString(QStringLiteral("Imported Plot"));
    const QString xLbl = root.value(QStringLiteral("x_label")).toString(QStringLiteral("X"));
    const QString yLbl = root.value(QStringLiteral("y_label")).toString(QStringLiteral("Y"));
    (void)loadPlotCurves(title, xLbl, yLbl, loaded);
    setStatus(QStringLiteral("Imported %1 plot series (%2 rows).")
                  .arg(loaded.size())
                  .arg(plotDataTable_->rowCount()),
              false);
    return true;
}

bool R9D11UiUtilPanel::importPlotJsonFile(const QString &filePath) {
    QString text;
    QString err;
    if (!r9ReadBoundedUtf8File(filePath, text, 4u * 1024u * 1024u, &err)) {
        setStatus(QStringLiteral("Failed to read plot JSON file: %1").arg(err), true);
        return false;
    }
    return importPlotJsonText(text);
}

void R9D11UiUtilPanel::onLoadPlotPresetClicked() {
    loadPlotPreset(plotPresetCombo_->currentIndex());
}

void R9D11UiUtilPanel::onImportPlotJsonClicked() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) {
        setStatus(QStringLiteral("Import Plot JSON requires a file path when dialogs are suppressed."), true);
        return;
    }
    const QString path = QFileDialog::getOpenFileName(
        this,
        QStringLiteral("Import Plot JSON"),
        QString(),
        QStringLiteral("JSON Files (*.json);;All Files (*)"));
    if (path.isEmpty()) return;
    (void)importPlotJsonFile(path);
}

void R9D11UiUtilPanel::onExportPlotCsvClicked() {
    (void)exportPlotCsv(QString());
}

void R9D11UiUtilPanel::onExportPlotJsonClicked() {
    (void)exportPlotJson(QString());
}

// ============================================================================
// 3, 4, 5. affinity-list, affinity-apply & affinity-oc Implementation
// ============================================================================

void R9D11UiUtilPanel::ensureAffinitySession(unsigned logicalCpus, bool isTr5Es) {
    if (affinitySession_ && sessionLogicalCpus_ == logicalCpus && sessionTr5Es_ == isTr5Es) {
        return;
    }
    if (affinitySession_) {
        affinitySession_->closeSession();
        affinitySession_.reset();
    }
    std::unique_ptr<core::R84AmdMmioClock> mmioWrapper;
    if (!isTr5Es && amdMmio_) {
        mmioWrapper.reset(new ForwardingAmdMmioClock(amdMmio_));
    }
    affinitySession_.reset(new core::R84AffinitySession(
        logicalCpus, isTr5Es, std::move(mmioWrapper), core::R84S07Mode::SafeHardwareMode));
    sessionLogicalCpus_ = logicalCpus;
    sessionTr5Es_ = isTr5Es;
}

int R9D11UiUtilPanel::refreshProcessList() {
    if (!ctx_.transports.affinityBackend) {
        setStatus(QStringLiteral("Affinity backend unavailable (err=%1)").arg(-ENODEV), true);
        return -ENODEV;
    }
    std::vector<core::R84ProcessEntry> procs;
    const int rc = ctx_.transports.affinityBackend->listProcesses(procs);
    if (rc != 0) {
        setStatus(QStringLiteral("Process enumeration failed (err=%1)").arg(rc), true);
        return rc;
    }
    cachedProcesses_ = std::move(procs);
    updateAffinityProcessTable();
    setStatus(QStringLiteral("Enumerated %1 process(es) via affinity backend.")
                  .arg(static_cast<qulonglong>(cachedProcesses_.size())),
              false);
    return 0;
}

void R9D11UiUtilPanel::updateAffinityProcessTable() {
    if (!affinityProcTable_) return;
    const QString filter = affinityFilterEdit_ ? affinityFilterEdit_->text().trimmed() : QString();
    affinityProcTable_->setRowCount(0);
    for (std::size_t i = 0; i < cachedProcesses_.size(); ++i) {
        const core::R84ProcessEntry &e = cachedProcesses_[i];
        const QString pidStr = QString::number(e.pid);
        const QString nameStr = QString::fromStdString(e.name);
        if (!filter.isEmpty() &&
            !nameStr.contains(filter, Qt::CaseInsensitive) &&
            !pidStr.contains(filter, Qt::CaseInsensitive)) {
            continue;
        }
        const int row = affinityProcTable_->rowCount();
        affinityProcTable_->insertRow(row);
        affinityProcTable_->setItem(row, 0, new QTableWidgetItem(pidStr));
        affinityProcTable_->setItem(row, 1, new QTableWidgetItem(nameStr));
        affinityProcTable_->setItem(row, 2, new QTableWidgetItem(QStringLiteral("Listed")));
    }
}

void R9D11UiUtilPanel::updateAffinityMaskPreview() {
    if (!affinityMaskPreviewLabel_ || !affinityThreadsEdit_ || !affinityLogicalCpusSpin_) return;
    const unsigned logicalCpus = static_cast<unsigned>(affinityLogicalCpusSpin_->value());
    const core::R84ThreadParseResult parsed = core::parseThreadIdList(
        affinityThreadsEdit_->text().toStdString(), logicalCpus);
    if (parsed.error != 0) {
        affinityMaskPreviewLabel_->setText(
            QStringLiteral("Invalid (%1): %2")
                .arg(parsed.error)
                .arg(QString::fromStdString(parsed.detail)));
        return;
    }
    QStringList hexWords;
    for (std::size_t i = 0; i < parsed.mask.maskWords.size(); ++i) {
        hexWords.push_back(QStringLiteral("w%1=0x%2")
                               .arg(static_cast<qulonglong>(i))
                               .arg(QString::number(static_cast<qulonglong>(parsed.mask.maskWords[i]), 16)));
    }
    affinityMaskPreviewLabel_->setText(
        QStringLiteral("%1 CPU(s) [%2] | %3")
            .arg(static_cast<qulonglong>(parsed.mask.cpuIds.size()))
            .arg(formatCpuList(parsed.mask.cpuIds))
            .arg(hexWords.join(QLatin1Char(' '))));
}

core::R84AffinityApplyResult R9D11UiUtilPanel::applyAffinityFromUi() {
    lastAffinityResult_ = core::R84AffinityApplyResult();
    if (!ctx_.transports.affinityBackend) {
        lastAffinityResult_.error = -ENODEV;
        lastAffinityResult_.detail = "Affinity backend unavailable";
        setStatus(QStringLiteral("Affinity apply failed: backend unavailable (err=%1)").arg(-ENODEV), true);
        return lastAffinityResult_;
    }

    const int modeIdx = affinityModeCombo_->currentIndex();
    const unsigned logicalCpus = static_cast<unsigned>(affinityLogicalCpusSpin_->value());
    const QString targetProc = affinityTargetProcEdit_->text().trimmed();
    const QString threadsText = affinityThreadsEdit_->text().trimmed();

    if (modeIdx != 3 && targetProc.isEmpty()) {
        lastAffinityResult_.error = -EINVAL;
        lastAffinityResult_.detail = "Target process name is required for ALT+D/E/F";
        setStatus(QStringLiteral("Affinity apply rejected: target process name is required."), true);
        return lastAffinityResult_;
    }

    if (modeIdx != 0) {
        const core::R84ThreadParseResult checkParse =
            core::parseThreadIdList(threadsText.toStdString(), logicalCpus);
        if (checkParse.error != 0) {
            lastAffinityResult_.error = checkParse.error;
            lastAffinityResult_.detail = checkParse.detail;
            setStatus(QStringLiteral("Affinity thread mask rejected (err=%1): %2")
                          .arg(checkParse.error)
                          .arg(QString::fromStdString(checkParse.detail)),
                      true);
            return lastAffinityResult_;
        }
    }

    const QString details = QStringLiteral(
                                "Apply process CPU affinity?\n"
                                "Mode: %1\n"
                                "Process: %2\n"
                                "Threads: %3 (logical CPUs: %4)")
                                .arg(affinityModeCombo_->currentText(),
                                     targetProc.isEmpty() ? QStringLiteral("(none exempt)") : targetProc,
                                     (modeIdx == 0) ? QStringLiteral("ALL") : threadsText,
                                     QString::number(logicalCpus));

    if (!r9ConfirmHardwareWrite(this,
                                QStringLiteral("Confirm Process Affinity Apply"),
                                details,
                                suppressDialogs_,
                                true,
                                confirmHook_)) {
        lastAffinityResult_.error = -ECANCELED;
        lastAffinityResult_.detail = "Affinity apply cancelled by user";
        setStatus(QStringLiteral("Affinity apply cancelled."), false);
        return lastAffinityResult_;
    }

    ensureAffinitySession(logicalCpus, ocTr5EsCheck_->isChecked());
    if (modeIdx == 3) {
        lastAffinityResult_ = affinitySession_->applyDumpAffinity(
            threadsText.toStdString(),
            targetProc.toStdString(),
            ctx_.transports.affinityBackend.get());
    } else {
        const int wparam = 4 + modeIdx; // 4=ALT+D, 5=ALT+E, 6=ALT+F
        lastAffinityResult_ = affinitySession_->runAltHotkeyAffinity(
            wparam,
            targetProc.toStdString(),
            threadsText.toStdString(),
            threadsText.toStdString(),
            ctx_.transports.affinityBackend.get());
    }

    if (lastAffinityResult_.error != 0) {
        setStatus(QStringLiteral("Affinity apply failed (err=%1): %2")
                      .arg(lastAffinityResult_.error)
                      .arg(QString::fromStdString(lastAffinityResult_.detail)),
                  true);
        return lastAffinityResult_;
    }

    // Annotate updated PIDs in the process table
    for (int row = 0; row < affinityProcTable_->rowCount(); ++row) {
        QTableWidgetItem *pidItem = affinityProcTable_->item(row, 0);
        if (!pidItem) continue;
        const std::uint32_t rowPid = static_cast<std::uint32_t>(pidItem->text().toULong());
        const bool updated = std::find(lastAffinityResult_.updatedPids.begin(),
                                       lastAffinityResult_.updatedPids.end(),
                                       rowPid) != lastAffinityResult_.updatedPids.end();
        if (updated) {
            affinityProcTable_->setItem(row, 2, new QTableWidgetItem(QStringLiteral("Affinity Applied")));
        }
    }

    setStatus(QStringLiteral("Affinity applied to %1 process(es) (skipped %2): %3")
                  .arg(lastAffinityResult_.matchedProcesses)
                  .arg(lastAffinityResult_.skippedProcesses)
                  .arg(QString::fromStdString(lastAffinityResult_.detail)),
              false);
    return lastAffinityResult_;
}

core::R84OcProfileResult R9D11UiUtilPanel::applyOcProfileFromUi() {
    lastOcResult_ = core::R84OcProfileResult();

    core::R84OcProfileRequest req;
    req.wparam = 7 + ocProfileCombo_->currentIndex(); // 7=CTL+D, 8=CTL+E, 9=CTL+F
    req.hasRatio = ocEnableRatioCheck_->isChecked();
    req.ratio = ocTargetRatioSpin_->value();
    req.hasVcore = ocEnableVcoreCheck_->isChecked();
    req.vcoreMv = ocTargetVcoreSpin_->value();
    req.hasBclk = ocEnableBclkCheck_->isChecked();
    req.bclkMhz = ocTargetBclkSpin_->value();

    if (!req.hasRatio && !req.hasVcore && !req.hasBclk) {
        lastOcResult_.error = -EINVAL;
        lastOcResult_.detail = "Enable at least one of Ratio, VCore, or BCLK";
        ocResultLabel_->setText(QString::fromStdString(lastOcResult_.detail));
        setStatus(QStringLiteral("Affinity OC rejected: enable at least one target control."), true);
        return lastOcResult_;
    }

    const QString vcoreNote = (req.hasVcore && req.vcoreMv > core::R84AffinityThread2Model::kMaxSafeVcoreMv)
                                  ? QStringLiteral(" (will clamp to <= 1850 mV)")
                                  : QString();
    const QString details = QStringLiteral(
                                "Apply hardware OC profile?\n"
                                "Profile: %1 | Platform: %2\n"
                                "Ratio: %3 | VCore: %4%5 | BCLK: %6")
                                .arg(ocProfileCombo_->currentText(),
                                     ocPlatformCombo_->currentText(),
                                     req.hasRatio ? QString::number(req.ratio, 'f', 1) : QStringLiteral("unchanged"),
                                     req.hasVcore ? QStringLiteral("%1 mV").arg(req.vcoreMv) : QStringLiteral("unchanged"),
                                     vcoreNote,
                                     req.hasBclk ? QStringLiteral("%1 MHz").arg(req.bclkMhz, 0, 'f', 2) : QStringLiteral("unchanged"));

    if (!r9ConfirmHardwareWrite(this,
                                QStringLiteral("Confirm Affinity OC Hardware Write"),
                                details,
                                suppressDialogs_,
                                true,
                                confirmHook_)) {
        lastOcResult_.error = -ECANCELED;
        lastOcResult_.detail = "OC profile write cancelled by user";
        ocResultLabel_->setText(QStringLiteral("OC trace: cancelled"));
        setStatus(QStringLiteral("Affinity OC write cancelled."), false);
        return lastOcResult_;
    }

    core::R84AffinityThread2Model::HardwareContext hwCtx;
    const int platIdx = ocPlatformCombo_->currentIndex();
    if (platIdx == 1) {
        hwCtx.platform = core::R84AffinityPlatform::IntelSpr;
    } else if (platIdx == 2) {
        hwCtx.platform = core::R84AffinityPlatform::AmdRaphaelTr5;
    } else {
        hwCtx.platform = core::R84AffinityPlatform::IntelAdlRpl;
    }
    if (hwCtx.platform == core::R84AffinityPlatform::IntelAdlRpl ||
        hwCtx.platform == core::R84AffinityPlatform::IntelSpr) {
        std::string cpuVendor;
        const int intelRc = core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor);
        if (intelRc != 0) {
            lastOcResult_.error = intelRc;
            lastOcResult_.detail =
                "Intel-only Affinity OC refused on non-Intel host" +
                (cpuVendor.empty() ? std::string() : (" (" + cpuVendor + ")"));
            const QString msg = QString::fromStdString(lastOcResult_.detail);
            ocResultLabel_->setText(msg);
            setStatus(msg, true);
            return lastOcResult_;
        }
    }
    hwCtx.isTr5Es = ocTr5EsCheck_->isChecked();
    hwCtx.eclkMode = ocEclkModeSpin_->value();
    hwCtx.currentRatio = ocCurrentRatioSpin_->value();
    hwCtx.currentVcoreMv = ocCurrentVcoreSpin_->value();
    hwCtx.hasSprPciBdf = ocHasSprBdfCheck_->isChecked();
    hwCtx.sprPciBus = static_cast<unsigned>(ocSprBusSpin_->value());
    hwCtx.sprPciDevice = static_cast<unsigned>(ocSprDevSpin_->value());
    hwCtx.sprPciFunction = static_cast<unsigned>(ocSprFnSpin_->value());
    hwCtx.bus = ctx_.transports.lowLevel.get();
    hwCtx.vrm = vrmController_;
    hwCtx.sink = ocSink_;

    QString ignoredErr;
    if (!parseUnsignedCpuList(intelCoresEdit_->text(), hwCtx.physicalCoreLogicalIds, ignoredErr)) {
        hwCtx.physicalCoreLogicalIds.clear();
        hwCtx.physicalCoreLogicalIds.push_back(ctx_.initialCpu);
    }

    ensureAffinitySession(static_cast<unsigned>(affinityLogicalCpusSpin_->value()), hwCtx.isTr5Es);
    lastOcResult_ = affinitySession_->runCtlOcProfile(req, hwCtx);

    QStringList traceParts;
    for (std::size_t i = 0; i < lastOcResult_.opTrace.size(); ++i) {
        traceParts.push_back(QString::fromStdString(lastOcResult_.opTrace[i]));
    }
    const QString traceStr = traceParts.isEmpty() ? QStringLiteral("(none)")
                                                  : traceParts.join(QStringLiteral(" -> "));

    if (lastOcResult_.error != 0) {
        const QString msg = QStringLiteral("OC failed (err=%1): %2 | tr5NullGuard=%3 | trace=%4")
                                .arg(lastOcResult_.error)
                                .arg(QString::fromStdString(lastOcResult_.detail),
                                     lastOcResult_.tr5NullGuardTriggered ? QStringLiteral("true") : QStringLiteral("false"),
                                     traceStr);
        ocResultLabel_->setText(msg);
        setStatus(msg, true);
        return lastOcResult_;
    }

    ocCurrentRatioSpin_->setValue(lastOcResult_.appliedRatio);
    ocCurrentVcoreSpin_->setValue(lastOcResult_.appliedVcoreMv);

    const QString msg = QStringLiteral(
                            "Applied Ratio=%1 VCore=%2 mV%3 BCLK=%4 | order=%5 | trace=%6")
                            .arg(lastOcResult_.appliedRatio)
                            .arg(lastOcResult_.appliedVcoreMv)
                            .arg(lastOcResult_.vcoreClamped ? QStringLiteral(" (CLAMPED<=1850)") : QString())
                            .arg(QString::number(lastOcResult_.appliedBclkMhz, 'f', 2),
                                 lastOcResult_.vcoreBeforeRatio ? QStringLiteral("VCore->Ratio")
                                                                : QStringLiteral("Ratio->VCore"),
                                 traceStr);
    ocResultLabel_->setText(msg);
    setStatus(msg, false);
    return lastOcResult_;
}

void R9D11UiUtilPanel::onAffinityRefreshClicked() {
    (void)refreshProcessList();
}

void R9D11UiUtilPanel::onAffinityFilterChanged(const QString &) {
    updateAffinityProcessTable();
}

void R9D11UiUtilPanel::onAffinityProcessCellClicked(int row, int) {
    if (!affinityProcTable_ || row < 0 || row >= affinityProcTable_->rowCount()) return;
    QTableWidgetItem *nameItem = affinityProcTable_->item(row, 1);
    if (nameItem && affinityTargetProcEdit_) {
        affinityTargetProcEdit_->setText(nameItem->text());
    }
}

void R9D11UiUtilPanel::onAffinityThreadsEdited(const QString &) {
    updateAffinityMaskPreview();
}

void R9D11UiUtilPanel::onAffinityApplyClicked() {
    (void)applyAffinityFromUi();
}

void R9D11UiUtilPanel::onOcApplyClicked() {
    (void)applyOcProfileFromUi();
}

// ============================================================================
// 6. pf-monitor Implementation
// ============================================================================

int R9D11UiUtilPanel::samplePfMonitorOnce() {
    const std::uint32_t vrmCode = static_cast<std::uint32_t>(pfVrmCodeSpin_->value());

    // Keep explicit VRM code 0 -> -ENODEV ("VRM not supported!") guard FIRST (zero exit(0)).
    if (vrmCode == 0u) {
        pfModel_ = core::R84MainWindow2Model::createMode1(
            1, 0u, core::R84S07Mode::SafeHardwareMode);
        lastPfVrmCode_ = 0u;
        lastPfCpuOnlyMode_ = false;
        lastPfVrmReading_ = core::evaluatePfVrmReading(
            core::R84PfVrmInputs(), core::R84S07Mode::SafeHardwareMode);
        stopPfPolling();
        const QString warn = QStringLiteral("PF Monitor non-fatal stop (err=%1, exit(0) avoided): %2")
                                 .arg(pfModel_.initError())
                                 .arg(QString::fromStdString(pfModel_.warningMessage()));
        pfTooltipLabel_->setText(warn);
        setStatus(warn, true);
        return pfModel_.initError();
    }

    double avgFreq = 4800.0;
    double minFreq = 4600.0;
    double maxFreq = 5100.0;
    double avgTemp = 58.0;
    double maxTemp = 64.0;
    bool usedLiveTelemetry = false;
    lastPfTelemetryResult_ = core::R84PfLiveCpuTelemetryResult();

    if (pfUseLiveMsrCheck_->isChecked() && ctx_.transports.lowLevel) {
        std::vector<unsigned> cpus;
        QString parseErr;
        if (!parseUnsignedCpuList(pfCoresEdit_->text(), cpus, parseErr)) {
            stopPfPolling();
            setStatus(QStringLiteral("PF Monitor invalid core list: %1").arg(parseErr), true);
            return -EINVAL;
        }
        const std::string sysRoot = dmiSysRoot_;
        core::R84OsTempFallbackFn k10Fallback = [sysRoot](double &avgCOut, double &maxCOut) -> int {
            return platform::readLinuxK10TempC(avgCOut, maxCOut, sysRoot);
        };
        lastPfTelemetryResult_ = core::readPfLiveCpuTelemetry(
            *ctx_.transports.lowLevel,
            cpus,
            pfTjMaxSpin_->value(),
            pfBclkSpin_->value(),
            core::R84S07Mode::SafeHardwareMode,
            k10Fallback);
        if (lastPfTelemetryResult_.error != 0) {
            stopPfPolling();
            const QString errMsg =
                QStringLiteral("PF Monitor live telemetry failed (vendor=%1, err=%2): %3")
                    .arg(QString::fromLatin1(core::pfCpuVendorName(lastPfTelemetryResult_.vendor)))
                    .arg(lastPfTelemetryResult_.error)
                    .arg(QString::fromStdString(lastPfTelemetryResult_.detail));
            pfTooltipLabel_->setText(errMsg);
            setStatus(errMsg, true);
            return lastPfTelemetryResult_.error;
        }
        avgFreq = lastPfTelemetryResult_.avgFreqMhz;
        minFreq = lastPfTelemetryResult_.slowestFreqMhz;
        maxFreq = lastPfTelemetryResult_.fastestFreqMhz;
        avgTemp = lastPfTelemetryResult_.avgTempC;
        maxTemp = lastPfTelemetryResult_.hottestTempC;
        usedLiveTelemetry = true;
    }

    const bool liveNonManualVrm =
        pfUseLiveMsrCheck_->isChecked() &&
        (!pfManualVrmCheck_ || !pfManualVrmCheck_->isChecked());

    core::R84PfVrmReading vrmReading;
    std::uint32_t effectiveVrmCode = vrmCode;
    bool cpuOnlyMode = false;

    if (liveNonManualVrm) {
        if (pfProbeLiveVrmCheck_ && pfProbeLiveVrmCheck_->isChecked()) {
            const std::string boardName = !ctx_.transports.dmiBoardName.empty()
                ? ctx_.transports.dmiBoardName
                : platform::readLinuxDmiBoardName(dmiSysRoot_);
            const core::R8VrmProbeContext probeCtx = core::buildPfVrmProbeContext(
                ctx_.transports.lowLevel.get(), lastPfTelemetryResult_.vendor, boardName);
            const core::R84PfLiveVrmProbeResult probeRes = core::probePfLiveVrm(
                ctx_.transports.makeVrmFactoryDeps(false, core::R8ExecutionMode::SafeHardwareWrite),
                probeCtx,
                core::R84S07Mode::SafeHardwareMode);
            if (probeRes.available) {
                vrmReading = probeRes.reading;
                effectiveVrmCode = probeRes.vrmCode;
                cpuOnlyMode = false;
            } else {
                vrmReading = core::makeUnavailablePfVrmReading("probe_unavailable");
                effectiveVrmCode = 0u;
                cpuOnlyMode = true;
            }
        } else {
            // Do NOT inject hardcoded placeholder 1250 mV / 145 W / 54 C in live mode!
            vrmReading = core::makeUnavailablePfVrmReading("unavailable");
            effectiveVrmCode = 0u;
            cpuOnlyMode = true;
        }
    } else {
        core::R84PfVrmInputs vrmIn;
        vrmIn.vrmCode = vrmCode;
        vrmIn.boardUseSioVcoreFlag23b = pfSioFlag23bCheck_->isChecked();
        vrmIn.boardUseSioVcoreFlag23c = pfSioFlag23cCheck_->isChecked();
        vrmIn.vrmVoltageMv = pfVrmVoltSpin_->value();
        vrmIn.vrmPowerW = pfVrmPowerSpin_->value();
        vrmIn.vrmTempC = pfVrmTempSpin_->value();
        vrmIn.sioVcoreMv = pfSioVcoreSpin_->value();
        vrmReading = core::evaluatePfVrmReading(vrmIn, core::R84S07Mode::SafeHardwareMode);
        if (vrmReading.error == 0) {
            vrmReading.vrmAvailable = true;
            vrmReading.vrmSource = usedLiveTelemetry ? "manual" : "offline_input";
        }
        effectiveVrmCode = vrmCode;
        cpuOnlyMode = false;
    }

    if (cpuOnlyMode != lastPfCpuOnlyMode_ ||
        (!cpuOnlyMode && effectiveVrmCode != lastPfVrmCode_) ||
        !pfModel_.pollingEnabled()) {
        pfModel_ = cpuOnlyMode
            ? core::R84MainWindow2Model::createMode1CpuOnly(core::R84S07Mode::SafeHardwareMode)
            : core::R84MainWindow2Model::createMode1(
                  1, effectiveVrmCode, core::R84S07Mode::SafeHardwareMode);
        lastPfCpuOnlyMode_ = cpuOnlyMode;
        lastPfVrmCode_ = effectiveVrmCode;
        for (std::size_t i = 0; i < 8u; ++i) {
            if (pfChannelChecks_[i]) {
                pfModel_.setCheckboxChecked(i, pfChannelChecks_[i]->isChecked());
            }
        }
    }

    if (pfModel_.initError() != 0 || vrmReading.error != 0) {
        stopPfPolling();
        const int err = (pfModel_.initError() != 0) ? pfModel_.initError() : vrmReading.error;
        const std::string &wmsg =
            !pfModel_.warningMessage().empty() ? pfModel_.warningMessage() : vrmReading.warningMessage;
        const QString warn = QStringLiteral("PF Monitor non-fatal stop (err=%1, exit(0) avoided): %2")
                                 .arg(err)
                                 .arg(QString::fromStdString(wmsg));
        pfTooltipLabel_->setText(warn);
        setStatus(warn, true);
        return err;
    }

    lastPfVrmReading_ = vrmReading;
    const int rc = pfModel_.tickPfMonitorWithReading(
        vrmReading, avgFreq, minFreq, maxFreq, avgTemp, maxTemp);
    if (rc != 0) {
        stopPfPolling();
        setStatus(QStringLiteral("PF Monitor tick failed (err=%1)").arg(rc), true);
        return rc;
    }

    const double sampleX = pfModel_.chart().xCursor();
    const QString naVrmText = (vrmReading.vrmSource == "probe_unavailable")
        ? QStringLiteral("N/A (VRM unavailable)")
        : QStringLiteral("N/A (VRM unprobed)");
    QStringList row;
    row << QString::number(sampleX, 'f', 0)
        << QString::fromStdString(vrmReading.driverTag)
        << (vrmReading.vrmAvailable ? QString::number(vrmReading.voltageMv, 'f', 1) : naVrmText)
        << (vrmReading.vrmAvailable ? QString::number(vrmReading.powerW, 'f', 1) : naVrmText)
        << (vrmReading.vrmAvailable ? QString::number(vrmReading.tempC, 'f', 1) : naVrmText)
        << QString::number(avgFreq, 'f', 1)
        << QString::number(minFreq, 'f', 1)
        << QString::number(maxFreq, 'f', 1)
        << QString::number(avgTemp, 'f', 1)
        << QString::number(maxTemp, 'f', 1);
    appendBoundedRow(pfTable_, row);

    const QString tipV = vrmReading.vrmAvailable
        ? QString::fromStdString(
              core::formatMainWindow2Tooltip(core::R84TooltipKind::Voltage, sampleX, vrmReading.voltageMv))
        : (QStringLiteral("Voltage: ") + naVrmText);
    const QString tipP = vrmReading.vrmAvailable
        ? QString::fromStdString(
              core::formatMainWindow2Tooltip(core::R84TooltipKind::Power, sampleX, vrmReading.powerW))
        : (QStringLiteral("Power: ") + naVrmText);
    const std::string tipF = core::formatMainWindow2Tooltip(core::R84TooltipKind::AvgFreq, sampleX, avgFreq);
    const std::string tipT = core::formatMainWindow2Tooltip(core::R84TooltipKind::HottestCoreTemp, sampleX, maxTemp);
    pfTooltipLabel_->setText(
        QStringLiteral("[%1] %2 | %3 | %4 | %5")
            .arg(QString::fromStdString(vrmReading.driverTag),
                 tipV,
                 tipP,
                 QString::fromStdString(tipF),
                 QString::fromStdString(tipT)));

    rebuildPfPlot();
    if (usedLiveTelemetry) {
        setStatus(QStringLiteral("PF Monitor sample #%1 captured (%2 | vrm=%3 | cpu=%4 | freq=%5 | temp=%6).")
                      .arg(QString::number(sampleX, 'f', 0),
                           QString::fromStdString(vrmReading.driverTag),
                           QString::fromStdString(vrmReading.vrmSource),
                           QString::fromLatin1(core::pfCpuVendorName(lastPfTelemetryResult_.vendor)),
                           QString::fromStdString(lastPfTelemetryResult_.freqSource),
                           QString::fromStdString(lastPfTelemetryResult_.tempSource)),
                  false);
    } else {
        setStatus(QStringLiteral("PF Monitor sample #%1 captured (%2 | vrm=%3).")
                      .arg(QString::number(sampleX, 'f', 0),
                           QString::fromStdString(vrmReading.driverTag),
                           QString::fromStdString(vrmReading.vrmSource)),
                  false);
    }
    return 0;
}

void R9D11UiUtilPanel::rebuildPfPlot() {
    QVector<R9SimpleCurveWidget::Series> allSeries;
    for (std::size_t i = 0; i < 8u; ++i) {
        const bool vis = pfChannelChecks_[i] ? pfChannelChecks_[i]->isChecked() : true;
        pfModel_.setCheckboxChecked(i, vis);
        const core::R84SeriesModel &sm = pfModel_.chart().group(i).s1;
        QVector<QPointF> pts;
        pts.reserve(static_cast<int>(sm.points.size()));
        for (std::size_t p = 0; p < sm.points.size(); ++p) {
            pts.push_back(QPointF(sm.points[p].x, sm.points[p].y));
        }
        allSeries.push_back(R9SimpleCurveWidget::Series(
            QString::fromStdString(sm.name),
            seriesColorAt(static_cast<int>(i)),
            pts,
            vis));
    }
    pfCurveWidget_->setSeries(allSeries);
}

void R9D11UiUtilPanel::startPfPolling() {
    if (!pfTimer_) return;
    pfTimer_->start(pfPollMsSpin_ ? pfPollMsSpin_->value() : core::R84MainWindow2Model::kPfMonitorTimerMs);
    if (pfToggleTimerBtn_) {
        QSignalBlocker sb(pfToggleTimerBtn_);
        pfToggleTimerBtn_->setChecked(true);
        pfToggleTimerBtn_->setText(QStringLiteral("Stop Live Poll"));
    }
}

void R9D11UiUtilPanel::stopPfPolling() {
    if (pfTimer_ && pfTimer_->isActive()) {
        pfTimer_->stop();
    }
    if (pfToggleTimerBtn_) {
        QSignalBlocker sb(pfToggleTimerBtn_);
        pfToggleTimerBtn_->setChecked(false);
        pfToggleTimerBtn_->setText(QStringLiteral("Start Live Poll"));
    }
}

void R9D11UiUtilPanel::clearPfMonitor() {
    stopPfPolling();
    const std::uint32_t vrmCode = static_cast<std::uint32_t>(pfVrmCodeSpin_->value());
    const bool cpuOnly =
        pfUseLiveMsrCheck_->isChecked() &&
        (!pfManualVrmCheck_ || !pfManualVrmCheck_->isChecked()) &&
        (!pfProbeLiveVrmCheck_ || !pfProbeLiveVrmCheck_->isChecked());
    if (cpuOnly) {
        pfModel_ = core::R84MainWindow2Model::createMode1CpuOnly(
            core::R84S07Mode::SafeHardwareMode);
        lastPfCpuOnlyMode_ = true;
        lastPfVrmCode_ = 0u;
        lastPfVrmReading_ = core::makeUnavailablePfVrmReading("unavailable");
    } else {
        pfModel_ = core::R84MainWindow2Model::createMode1(
            1, vrmCode, core::R84S07Mode::SafeHardwareMode);
        lastPfCpuOnlyMode_ = false;
        lastPfVrmCode_ = vrmCode;
        lastPfVrmReading_ = core::R84PfVrmReading();
    }
    pfTable_->setRowCount(0);
    pfCurveWidget_->clearSeries();
    pfTooltipLabel_->setText(QStringLiteral("Latest tooltip: (cleared)"));
}

void R9D11UiUtilPanel::onPfSampleOnceClicked() {
    (void)samplePfMonitorOnce();
}

void R9D11UiUtilPanel::onPfToggleTimerToggled(bool checked) {
    if (checked) {
        startPfPolling();
    } else {
        stopPfPolling();
    }
}

void R9D11UiUtilPanel::onPfClearClicked() {
    clearPfMonitor();
    setStatus(QStringLiteral("PF Monitor history cleared."), false);
}

void R9D11UiUtilPanel::onPfSendToExportClicked() {
    plotPresetCombo_->setCurrentIndex(0);
    loadPlotPreset(0);
    tabs_->setCurrentIndex(1);
}

void R9D11UiUtilPanel::onPfChannelToggled() {
    rebuildPfPlot();
}

void R9D11UiUtilPanel::onPfTimerTick() {
    (void)samplePfMonitorOnce();
}

// ============================================================================
// 7. vclamp-monitor Implementation
// ============================================================================

void R9D11UiUtilPanel::autoDetectVClampHostIfUnset() {
    if (!vclampAmdUserSet_ && ctx_.transports.lowLevel) {
        const VClampHostDetectResult det = detectVClampHostFromBus(ctx_.transports.lowLevel.get());
        if (det.detected && vclampIsAmdCheck_) {
            QSignalBlocker sb(vclampIsAmdCheck_);
            vclampIsAmdCheck_->setChecked(det.isAmd);
        }
    }
    if (!vclampBoardUserSet_ && vclampBoardProductEdit_) {
        const std::string dmiBoard = platform::readLinuxDmiBoardName(dmiSysRoot_);
        if (!dmiBoard.empty()) {
            QSignalBlocker sb(vclampBoardProductEdit_);
            vclampBoardProductEdit_->setText(QString::fromStdString(dmiBoard));
        }
    }
}

bool R9D11UiUtilPanel::detectVClampHost() {
    const VClampHostDetectResult det = detectVClampHostFromBus(ctx_.transports.lowLevel.get());
    const std::string dmiBoard = platform::readLinuxDmiBoardName(dmiSysRoot_);
    bool anyDetected = false;
    if (det.detected && vclampIsAmdCheck_) {
        QSignalBlocker sb(vclampIsAmdCheck_);
        vclampIsAmdCheck_->setChecked(det.isAmd);
        vclampAmdUserSet_ = false;
        anyDetected = true;
    }
    if (!dmiBoard.empty() && vclampBoardProductEdit_) {
        QSignalBlocker sb(vclampBoardProductEdit_);
        vclampBoardProductEdit_->setText(QString::fromStdString(dmiBoard));
        vclampBoardUserSet_ = false;
        anyDetected = true;
    }
    const QString cpuStr = det.detected
        ? (det.isAmd ? QStringLiteral("AMD") : QStringLiteral("Intel"))
        : QStringLiteral("unknown");
    const QString boardStr = dmiBoard.empty()
        ? QStringLiteral("(unavailable)")
        : QString::fromStdString(dmiBoard);
    const QString msg = QStringLiteral("VClamp host detect: platform=%1 | DMI board=%2")
                            .arg(cpuStr, boardStr);
    if (vclampSummaryLabel_) {
        vclampSummaryLabel_->setText(msg);
    }
    setStatus(msg, !anyDetected);
    return anyDetected;
}

int R9D11UiUtilPanel::evaluateVClampLive() {
    if (!ctx_.transports.ec) {
        stopVClampPolling();
        setStatus(QStringLiteral("Dynamic VClamp live EC read unavailable (err=%1)").arg(-ENODEV), true);
        return -ENODEV;
    }
    autoDetectVClampHostIfUnset();
    return evaluateVClampWithEc(*ctx_.transports.ec, true);
}

int R9D11UiUtilPanel::evaluateVClampOffline() {
    std::array<std::uint8_t, 6> bytes{{0u, 0u, 0u, 0u, 0u, 0u}};
    for (std::size_t i = 0; i < 6u; ++i) {
        bytes[i] = static_cast<std::uint8_t>(vclampEcByteSpins_[i]->value() & 0xff);
    }
    OfflineEcBank3 ec(bytes);
    return evaluateVClampWithEc(ec, false);
}

int R9D11UiUtilPanel::evaluateVClampWithEc(core::R8EcTransport &ec, bool isLive) {
    const bool isAmd = vclampIsAmdCheck_->isChecked();
    const double coldT = vclampColdTempSpin_->value();
    const double hotT = vclampHotTempSpin_->value();
    const std::vector<std::string> labels(1u, std::string("Dynamic VClamp"));

    core::R84MainWindow2Model model = core::R84MainWindow2Model::createDynamicVClamp(
        labels, isAmd, ec, coldT, hotT);
    if (model.initError() != 0) {
        stopVClampPolling();
        lastVClampCurves_ = model.vclampCurves();
        setStatus(QStringLiteral("Dynamic VClamp EC bank 3 read failed (err=%1)").arg(model.initError()), true);
        return model.initError();
    }

    vclampModel_.reset(new core::R84MainWindow2Model(model));
    lastVClampCurves_ = vclampModel_->vclampCurves();

    if (isLive) {
        const std::uint8_t decoded[6] = {
            static_cast<std::uint8_t>((lastVClampCurves_.rawPair36_37 >> 8u) & 0xffu),
            static_cast<std::uint8_t>(lastVClampCurves_.rawPair36_37 & 0xffu),
            static_cast<std::uint8_t>((lastVClampCurves_.rawPair38_39 >> 8u) & 0xffu),
            static_cast<std::uint8_t>(lastVClampCurves_.rawPair38_39 & 0xffu),
            static_cast<std::uint8_t>((lastVClampCurves_.rawPair3a_3b >> 8u) & 0xffu),
            static_cast<std::uint8_t>(lastVClampCurves_.rawPair3a_3b & 0xffu)
        };
        for (std::size_t i = 0; i < 6u; ++i) {
            QSignalBlocker sb(vclampEcByteSpins_[i]);
            vclampEcByteSpins_[i]->setValue(static_cast<int>(decoded[i]));
        }
    }

    const double sampleTemp = vclampSampleTempSpin_->value();
    const double sioMv = vclampSioVcoreMvSpin_->value();
    const std::string product = vclampBoardProductEdit_->text().trimmed().toStdString();
    lastVClampSample_ = vclampModel_->tickDynamicVClamp(product, sampleTemp, sampleTemp, sioMv);

    QVector<QPointF> vmaxPts;
    vmaxPts.reserve(static_cast<int>(lastVClampCurves_.vMaxCurve.size()));
    for (std::size_t i = 0; i < lastVClampCurves_.vMaxCurve.size(); ++i) {
        vmaxPts.push_back(QPointF(lastVClampCurves_.vMaxCurve[i].x,
                                  lastVClampCurves_.vMaxCurve[i].y));
    }
    QVector<QPointF> vminPts;
    vminPts.reserve(static_cast<int>(lastVClampCurves_.vMinCurve.size()));
    for (std::size_t i = 0; i < lastVClampCurves_.vMinCurve.size(); ++i) {
        vminPts.push_back(QPointF(lastVClampCurves_.vMinCurve[i].x,
                                  lastVClampCurves_.vMinCurve[i].y));
    }
    QVector<QPointF> curPts;
    const std::vector<core::R84Point2D> &crosshair = vclampModel_->chart().group(2).s1.points;
    for (std::size_t i = 0; i < crosshair.size(); ++i) {
        curPts.push_back(QPointF(crosshair[i].x, crosshair[i].y));
    }

    QVector<R9SimpleCurveWidget::Series> series;
    series.push_back(R9SimpleCurveWidget::Series(QStringLiteral("VMax"), QColor(0xff, 0x70, 0x43), vmaxPts, true));
    series.push_back(R9SimpleCurveWidget::Series(QStringLiteral("VMin"), QColor(0x29, 0xb6, 0xf6), vminPts, true));
    series.push_back(R9SimpleCurveWidget::Series(QStringLiteral("Current Position"), QColor(0x66, 0xbb, 0x6a), curPts, true));
    vclampCurveWidget_->setSeries(series);

    const QString zoneStr = formatVClampZone(lastVClampSample_.zone);
    const int stepNum = vclampTable_->rowCount() + 1;
    QStringList row;
    row << QString::number(stepNum)
        << QString::number(lastVClampSample_.tempC, 'f', 1)
        << QString::number(sioMv, 'f', 1)
        << QString::number(lastVClampSample_.voltageMv, 'f', 2)
        << (lastVClampSample_.applied111Multiplier ? QStringLiteral("true") : QStringLiteral("false"))
        << zoneStr;
    appendBoundedRow(vclampTable_, row);

    const QString platTag = isAmd ? QStringLiteral("AMD") : QStringLiteral("Intel");
    const QString boardTag = product.empty() ? QStringLiteral("(no board)") : QString::fromStdString(product);
    const QString summary = QStringLiteral(
                                "[%1 | %2 | %3] VMax=%4 mV | VMin=%5 mV | Sample=%6 mV @ %7 C | 1.11x=%8 | Zone=%9")
                                .arg(isLive ? QStringLiteral("Live EC") : QStringLiteral("Offline EC"),
                                     platTag,
                                     boardTag,
                                     QString::number(lastVClampCurves_.vMaxBaselineMv, 'f', 2),
                                     QString::number(lastVClampCurves_.vMinBaselineMv, 'f', 2),
                                     QString::number(lastVClampSample_.voltageMv, 'f', 2),
                                     QString::number(lastVClampSample_.tempC, 'f', 1),
                                     lastVClampSample_.applied111Multiplier ? QStringLiteral("true")
                                                                            : QStringLiteral("false"),
                                     zoneStr);
    vclampSummaryLabel_->setText(summary);
    setStatus(summary, lastVClampSample_.zone != core::R84VClampZone::WithinRange);
    return 0;
}

void R9D11UiUtilPanel::startVClampPolling() {
    if (!vclampTimer_) return;
    vclampTimer_->start(vclampPollMsSpin_ ? vclampPollMsSpin_->value()
                                          : core::R84MainWindow2Model::kDynamicVClampTimerMs);
    if (vclampToggleTimerBtn_) {
        QSignalBlocker sb(vclampToggleTimerBtn_);
        vclampToggleTimerBtn_->setChecked(true);
        vclampToggleTimerBtn_->setText(QStringLiteral("Stop Live Poll"));
    }
}

void R9D11UiUtilPanel::stopVClampPolling() {
    if (vclampTimer_ && vclampTimer_->isActive()) {
        vclampTimer_->stop();
    }
    if (vclampToggleTimerBtn_) {
        QSignalBlocker sb(vclampToggleTimerBtn_);
        vclampToggleTimerBtn_->setChecked(false);
        vclampToggleTimerBtn_->setText(QStringLiteral("Start Live Poll"));
    }
}

void R9D11UiUtilPanel::clearVClampMonitor() {
    stopVClampPolling();
    vclampModel_.reset();
    lastVClampCurves_ = core::R84DynamicVClampCurves();
    lastVClampSample_ = core::R84DynamicVClampSample();
    vclampTable_->setRowCount(0);
    vclampCurveWidget_->clearSeries();
    vclampSummaryLabel_->setText(QStringLiteral("VClamp summary: (cleared)"));
}

void R9D11UiUtilPanel::onVClampDetectHostClicked() {
    (void)detectVClampHost();
}

void R9D11UiUtilPanel::onVClampLiveClicked() {
    (void)evaluateVClampLive();
}

void R9D11UiUtilPanel::onVClampOfflineClicked() {
    (void)evaluateVClampOffline();
}

void R9D11UiUtilPanel::onVClampToggleTimerToggled(bool checked) {
    if (checked) {
        startVClampPolling();
    } else {
        stopVClampPolling();
    }
}

void R9D11UiUtilPanel::onVClampClearClicked() {
    clearVClampMonitor();
    setStatus(QStringLiteral("Dynamic VClamp monitor cleared."), false);
}

void R9D11UiUtilPanel::onVClampSendToExportClicked() {
    plotPresetCombo_->setCurrentIndex(1);
    loadPlotPreset(1);
    tabs_->setCurrentIndex(1);
}

void R9D11UiUtilPanel::onVClampTimerTick() {
    if (ctx_.hasEc()) {
        (void)evaluateVClampLive();
    } else {
        (void)evaluateVClampOffline();
    }
}

// ============================================================================
// 8. intel-temp-freq Implementation
// ============================================================================

int R9D11UiUtilPanel::sampleIntelTempFreqOnce() {
    std::vector<unsigned> cpus;
    QString parseErr;
    if (!parseUnsignedCpuList(intelCoresEdit_->text(), cpus, parseErr)) {
        stopIntelPolling();
        lastIntelTempResult_ = core::R84IntelTjTempResult();
        lastIntelTempResult_.error = -EINVAL;
        setStatus(QStringLiteral("Intel Temp/Freq rejected: %1").arg(parseErr), true);
        return -EINVAL;
    }

    std::vector<double> granular;
    if (!parseOptionalDoubleList(intelGranularEdit_->text(), granular, parseErr)) {
        stopIntelPolling();
        setStatus(QStringLiteral("Intel Temp/Freq invalid granular offset: %1").arg(parseErr), true);
        return -EINVAL;
    }

    if (!ctx_.transports.lowLevel) {
        stopIntelPolling();
        setStatus(QStringLiteral("Intel Temp/Freq requires live lowLevel MSR bus (err=%1)").arg(-ENODEV), true);
        return -ENODEV;
    }

    std::string cpuVendor;
    const int intelRc = core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor);
    if (intelRc != 0) {
        stopIntelPolling();
        lastIntelTempResult_ = core::R84IntelTjTempResult();
        lastIntelTempResult_.error = intelRc;
        const QString msg =
            QStringLiteral("Intel Temp/Freq refused on non-Intel host (%1, err=%2)")
                .arg(cpuVendor.empty() ? QStringLiteral("unknown")
                                       : QString::fromStdString(cpuVendor))
                .arg(intelRc);
        intelSummaryLabel_->setText(msg);
        setStatus(msg, true);
        return intelRc;
    }

    const int tjMax = intelTjMaxSpin_->value();
    const double bclk = intelBclkSpin_->value();
    const bool isArlNvl = intelArlNvlCheck_->isChecked();

    lastIntelTempResult_ = core::readIntelTjTemp(
        *ctx_.transports.lowLevel, cpus, tjMax, core::R84S07Mode::SafeHardwareMode);
    if (lastIntelTempResult_.error != 0) {
        stopIntelPolling();
        setStatus(QStringLiteral("Intel Tj Temp (MSR 0x19C) failed (err=%1)")
                      .arg(lastIntelTempResult_.error),
                  true);
        return lastIntelTempResult_.error;
    }

    lastIntelMinMaxFreqResult_ = core::readIntelAvgMinMaxFreq(
        *ctx_.transports.lowLevel, cpus, bclk, core::R84S07Mode::SafeHardwareMode);
    if (lastIntelMinMaxFreqResult_.error != 0) {
        stopIntelPolling();
        setStatus(QStringLiteral("Intel Avg/Min/Max Freq (MSR 0x198) failed (err=%1)")
                      .arg(lastIntelMinMaxFreqResult_.error),
                  true);
        return lastIntelMinMaxFreqResult_.error;
    }

    lastIntelAvgFreqResult_ = core::readIntelAvgFreq(
        *ctx_.transports.lowLevel, cpus, bclk, isArlNvl, granular, core::R84S07Mode::SafeHardwareMode);
    if (lastIntelAvgFreqResult_.error != 0) {
        stopIntelPolling();
        setStatus(QStringLiteral("Intel Avg Freq (MSR 0x198) failed (err=%1)")
                      .arg(lastIntelAvgFreqResult_.error),
                  true);
        return lastIntelAvgFreqResult_.error;
    }

    IntelSamplePoint sp;
    sp.sampleIndex = static_cast<double>(intelSamples_.size() + 1u);
    sp.avgTempC = lastIntelTempResult_.avgTempC;
    sp.maxTempC = lastIntelTempResult_.maxTempC;
    sp.avgFreqMhz = lastIntelMinMaxFreqResult_.avgMhz;
    sp.minFreqMhz = lastIntelMinMaxFreqResult_.minMhz;
    sp.maxFreqMhz = lastIntelMinMaxFreqResult_.maxMhz;
    sp.exactAvgFreqMhz = lastIntelAvgFreqResult_.exactAvgMhz;
    sp.bclkMhz = lastIntelAvgFreqResult_.bclkAppliedMhz;

    if (intelSamples_.size() >= static_cast<std::size_t>(kMaxMonitorRows)) {
        intelSamples_.erase(intelSamples_.begin());
    }
    intelSamples_.push_back(sp);

    QStringList row;
    row << QString::number(sp.sampleIndex, 'f', 0)
        << formatCpuList(lastIntelTempResult_.cpusQueried)
        << QStringLiteral("0x%1 & 0x%2")
               .arg(QString::number(lastIntelTempResult_.msrUsed, 16).toUpper(),
                    QString::number(lastIntelTempResult_.maskUsed, 16).toUpper())
        << QString::number(sp.avgTempC)
        << QString::number(sp.maxTempC)
        << QString::number(sp.avgFreqMhz, 'f', 2)
        << QString::number(sp.minFreqMhz, 'f', 2)
        << QString::number(sp.maxFreqMhz, 'f', 2)
        << QString::number(sp.exactAvgFreqMhz, 'f', 2)
        << QString::number(sp.bclkMhz, 'f', 2);
    appendBoundedRow(intelTable_, row);

    const QString summary = QStringLiteral(
                                "MSR 0x%1 (&0x%2) | Temp avg=%3 C max=%4 C | "
                                "Freq avg=%5 min=%6 max=%7 exactAvg=%8 MHz @ BCLK %9 MHz")
                                .arg(QString::number(lastIntelTempResult_.msrUsed, 16).toUpper(),
                                     QString::number(lastIntelTempResult_.maskUsed, 16).toUpper(),
                                     QString::number(sp.avgTempC),
                                     QString::number(sp.maxTempC),
                                     QString::number(sp.avgFreqMhz, 'f', 1),
                                     QString::number(sp.minFreqMhz, 'f', 1),
                                     QString::number(sp.maxFreqMhz, 'f', 1),
                                     QString::number(sp.exactAvgFreqMhz, 'f', 1),
                                     QString::number(sp.bclkMhz, 'f', 2));
    intelSummaryLabel_->setText(summary);
    rebuildIntelPlot();
    setStatus(summary, false);
    return 0;
}

void R9D11UiUtilPanel::rebuildIntelPlot() {
    const int metricMode = intelPlotMetricCombo_ ? intelPlotMetricCombo_->currentIndex() : 0;
    QVector<R9SimpleCurveWidget::Series> series;

    if (metricMode == 0 || metricMode == 2) {
        QVector<QPointF> avgF;
        QVector<QPointF> minF;
        QVector<QPointF> maxF;
        for (std::size_t i = 0; i < intelSamples_.size(); ++i) {
            avgF.push_back(QPointF(intelSamples_[i].sampleIndex, intelSamples_[i].avgFreqMhz));
            minF.push_back(QPointF(intelSamples_[i].sampleIndex, intelSamples_[i].minFreqMhz));
            maxF.push_back(QPointF(intelSamples_[i].sampleIndex, intelSamples_[i].maxFreqMhz));
        }
        series.push_back(R9SimpleCurveWidget::Series(QStringLiteral("Avg Freq (MHz)"), seriesColorAt(0), avgF, true));
        series.push_back(R9SimpleCurveWidget::Series(QStringLiteral("Min Freq (MHz)"), seriesColorAt(4), minF, true));
        series.push_back(R9SimpleCurveWidget::Series(QStringLiteral("Max Freq (MHz)"), seriesColorAt(3), maxF, true));
    }

    if (metricMode == 1 || metricMode == 2) {
        const double scale = (metricMode == 2) ? 50.0 : 1.0;
        const QString suffix = (metricMode == 2) ? QStringLiteral(" (x50)") : QStringLiteral(" (C)");
        QVector<QPointF> avgT;
        QVector<QPointF> maxT;
        for (std::size_t i = 0; i < intelSamples_.size(); ++i) {
            avgT.push_back(QPointF(intelSamples_[i].sampleIndex,
                                   static_cast<double>(intelSamples_[i].avgTempC) * scale));
            maxT.push_back(QPointF(intelSamples_[i].sampleIndex,
                                   static_cast<double>(intelSamples_[i].maxTempC) * scale));
        }
        series.push_back(R9SimpleCurveWidget::Series(QStringLiteral("Avg Temp") + suffix, seriesColorAt(2), avgT, true));
        series.push_back(R9SimpleCurveWidget::Series(QStringLiteral("Max Temp") + suffix, seriesColorAt(7), maxT, true));
    }

    if (metricMode == 1) {
        intelCurveWidget_->setAxisLabels(QStringLiteral("Sample"), QStringLiteral("Temperature (C)"));
    } else if (metricMode == 2) {
        intelCurveWidget_->setAxisLabels(QStringLiteral("Sample"), QStringLiteral("Freq (MHz) / Temp x50"));
    } else {
        intelCurveWidget_->setAxisLabels(QStringLiteral("Sample"), QStringLiteral("Frequency (MHz)"));
    }
    intelCurveWidget_->setSeries(series);
}

void R9D11UiUtilPanel::startIntelPolling() {
    if (!intelTimer_) return;
    intelTimer_->start(intelPollMsSpin_ ? intelPollMsSpin_->value() : 1000);
    if (intelToggleTimerBtn_) {
        QSignalBlocker sb(intelToggleTimerBtn_);
        intelToggleTimerBtn_->setChecked(true);
        intelToggleTimerBtn_->setText(QStringLiteral("Stop Live Poll"));
    }
}

void R9D11UiUtilPanel::stopIntelPolling() {
    if (intelTimer_ && intelTimer_->isActive()) {
        intelTimer_->stop();
    }
    if (intelToggleTimerBtn_) {
        QSignalBlocker sb(intelToggleTimerBtn_);
        intelToggleTimerBtn_->setChecked(false);
        intelToggleTimerBtn_->setText(QStringLiteral("Start Live Poll"));
    }
}

void R9D11UiUtilPanel::clearIntelMonitor() {
    stopIntelPolling();
    intelSamples_.clear();
    intelTable_->setRowCount(0);
    intelCurveWidget_->clearSeries();
    intelSummaryLabel_->setText(QStringLiteral("Intel Temp/Freq: (cleared)"));
}

void R9D11UiUtilPanel::onIntelSampleOnceClicked() {
    (void)sampleIntelTempFreqOnce();
}

void R9D11UiUtilPanel::onIntelToggleTimerToggled(bool checked) {
    if (checked) {
        startIntelPolling();
    } else {
        stopIntelPolling();
    }
}

void R9D11UiUtilPanel::onIntelClearClicked() {
    clearIntelMonitor();
    setStatus(QStringLiteral("Intel Temp/Freq history cleared."), false);
}

void R9D11UiUtilPanel::onIntelPlotMetricChanged(int) {
    rebuildIntelPlot();
}

void R9D11UiUtilPanel::onIntelSendToExportClicked() {
    plotPresetCombo_->setCurrentIndex(2);
    loadPlotPreset(2);
    tabs_->setCurrentIndex(1);
}

void R9D11UiUtilPanel::onIntelTimerTick() {
    (void)sampleIntelTempFreqOnce();
}

// ============================================================================
// Offline Capture JSON Decode (S07 global actions)
// ============================================================================

bool R9D11UiUtilPanel::loadOfflineCaptureJson(const QString &jsonText) {
    lastCaptureResult_ = core::decodeBoardPanelCapture(jsonText.toStdString());
    if (lastCaptureResult_.error != 0) {
        setStatus(QStringLiteral("Offline capture decode error (%1): %2")
                      .arg(lastCaptureResult_.error)
                      .arg(QString::fromStdString(lastCaptureResult_.detail)),
                  true);
        return false;
    }

    QStringList pairs;
    for (std::size_t i = 0; i < lastCaptureResult_.fields.size(); ++i) {
        const core::BoardPanelField &f = lastCaptureResult_.fields[i];
        pairs.push_back(QStringLiteral("%1=%2")
                            .arg(QString::fromStdString(f.control),
                                 QString::fromStdString(f.display)));
    }

    const QString summary = QStringLiteral("Capture decoded [%1 / %2]: %3")
                                .arg(QString::fromStdString(lastCaptureResult_.panel),
                                     QString::fromStdString(lastCaptureResult_.action),
                                     pairs.join(QStringLiteral(", ")));
    if (lastCaptureResult_.action == "r84-s07-font-control") {
        fontResultLabel_->setText(summary);
    } else if (lastCaptureResult_.action == "r84-s07-affinity-oc") {
        ocResultLabel_->setText(summary);
    } else if (lastCaptureResult_.action == "r84-s07-pf-monitor") {
        pfTooltipLabel_->setText(summary);
    } else if (lastCaptureResult_.action == "r84-s07-dynamic-vclamp") {
        vclampSummaryLabel_->setText(summary);
    }
    setStatus(summary, false);
    return true;
}

bool R9D11UiUtilPanel::loadOfflineCaptureFile(const QString &filePath) {
    QString text;
    QString err;
    if (!r9ReadBoundedUtf8File(filePath, text, 4u * 1024u * 1024u, &err)) {
        setStatus(QStringLiteral("Failed to read capture file: %1").arg(err), true);
        return false;
    }
    if (capturePathEdit_) {
        capturePathEdit_->setText(filePath);
    }
    return loadOfflineCaptureJson(text);
}

void R9D11UiUtilPanel::onLoadCaptureClicked() {
    QString path = capturePathEdit_ ? capturePathEdit_->text().trimmed() : QString();
    if (path.isEmpty()) {
        if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) {
            setStatus(QStringLiteral("No capture path provided while dialogs are suppressed."), true);
            return;
        }
        path = QFileDialog::getOpenFileName(
            this,
            QStringLiteral("Load S07 Offline Capture JSON"),
            QString(),
            QStringLiteral("JSON Files (*.json);;All Files (*)"));
        if (path.isEmpty()) return;
    }
    (void)loadOfflineCaptureFile(path);
}

} } // namespace octool::gui
