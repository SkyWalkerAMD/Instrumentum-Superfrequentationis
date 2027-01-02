// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d09_octvb_vf_widget.h"
#include "core/bounded_json.h"

#include <QAbstractItemView>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFileDialog>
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
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QTabWidget>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

namespace octool { namespace gui {

namespace {

constexpr std::size_t kMaxTraceHistorySamples = 512u;
constexpr std::uint32_t kMsrTurboRatioLimit = 0x1ADu;

std::uint64_t packOctetRatios(const std::vector<int> &ratios) {
    std::uint64_t out = 0u;
    const std::size_t n = std::min<std::size_t>(ratios.size(), 8u);
    for (std::size_t i = 0; i < n; ++i) {
        out |= (static_cast<std::uint64_t>(ratios[i] & 0xff) << (i * 8u));
    }
    return out;
}

QString formatHex32(std::uint32_t value) {
    return QStringLiteral("0x") +
           QString::number(static_cast<unsigned long long>(value), 16)
               .rightJustified(8, QLatin1Char('0'));
}

QString errnoSummary(int err) {
    const int code = err < 0 ? -err : err;
    switch (code) {
    case 0: return QStringLiteral("OK");
    case EINVAL: return QStringLiteral("EINVAL (invalid parameter)");
    case EACCES: return QStringLiteral("EACCES (permission or OC gate blocked)");
    case EPERM: return QStringLiteral("EPERM (operation not permitted)");
    case ENODEV: return QStringLiteral("ENODEV (Intel-only operation unsupported on non-Intel host)");
    case ENOTSUP: return QStringLiteral("ENOTSUP (unsupported on generation)");
    case ETIMEDOUT: return QStringLiteral("ETIMEDOUT (mailbox timeout)");
    case ECANCELED: return QStringLiteral("ECANCELED (cancelled)");
    case EAGAIN: return QStringLiteral("EAGAIN (not ready)");
    case EALREADY: return QStringLiteral("EALREADY (no adjustment needed)");
    case ERANGE: return QStringLiteral("ERANGE (value or row count out of range)");
    case EIO: return QStringLiteral("EIO (hardware mailbox I/O error)");
    default: return QStringLiteral("errno=%1").arg(err);
    }
}

QString genToString(core::S05IntelGen gen) {
    switch (gen) {
    case core::S05IntelGen::LegacyCml: return QStringLiteral("cml");
    case core::S05IntelGen::AdlRplRkl: return QStringLiteral("adl");
    case core::S05IntelGen::ArrowLake: return QStringLiteral("arl");
    case core::S05IntelGen::NovaLake: return QStringLiteral("nvl");
    case core::S05IntelGen::SprHedt: return QStringLiteral("spr");
    }
    return QStringLiteral("adl");
}

bool stringToGen(const QString &text, core::S05IntelGen &out) {
    const QString lower = text.trimmed().toLower();
    if (lower == QStringLiteral("cml") || lower == QStringLiteral("legacy")) {
        out = core::S05IntelGen::LegacyCml;
        return true;
    }
    if (lower == QStringLiteral("adl") || lower == QStringLiteral("rpl") ||
        lower == QStringLiteral("rkl") || lower == QStringLiteral("z790")) {
        out = core::S05IntelGen::AdlRplRkl;
        return true;
    }
    if (lower == QStringLiteral("arl")) {
        out = core::S05IntelGen::ArrowLake;
        return true;
    }
    if (lower == QStringLiteral("nvl")) {
        out = core::S05IntelGen::NovaLake;
        return true;
    }
    if (lower == QStringLiteral("spr") || lower == QStringLiteral("spr-ws") ||
        lower == QStringLiteral("hedt")) {
        out = core::S05IntelGen::SprHedt;
        return true;
    }
    return false;
}

QString modeToString(core::S05ExecutionMode mode) {
    return (mode == core::S05ExecutionMode::SafeHardwareWrite)
               ? QStringLiteral("safe")
               : QStringLiteral("faithful");
}

bool stringToMode(const QString &text, core::S05ExecutionMode &out) {
    const QString lower = text.trimmed().toLower();
    if (lower == QStringLiteral("safe") || lower == QStringLiteral("safehardwarewrite")) {
        out = core::S05ExecutionMode::SafeHardwareWrite;
        return true;
    }
    if (lower == QStringLiteral("faithful") || lower == QStringLiteral("faithfulelfreplay")) {
        out = core::S05ExecutionMode::FaithfulElfReplay;
        return true;
    }
    return false;
}

bool parseUInt32Token(const QString &rawToken, std::uint32_t &out) {
    const QString tok = rawToken.trimmed();
    if (tok.isEmpty()) return false;
    bool ok = false;
    unsigned long long parsed = 0;
    if (tok.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)) {
        const QString hexPart = tok.mid(2);
        if (hexPart.isEmpty()) return false;
        parsed = hexPart.toULongLong(&ok, 16);
    } else {
        parsed = tok.toULongLong(&ok, 10);
    }
    if (!ok || parsed > 0xffffffffULL) return false;
    out = static_cast<std::uint32_t>(parsed);
    return true;
}

QTableWidgetItem *makeReadOnlyItem(const QString &text) {
    auto *item = new QTableWidgetItem(text);
    item->setFlags(item->flags() & ~Qt::ItemIsEditable);
    return item;
}

QTableWidgetItem *makeEditableItem(const QString &text) {
    auto *item = new QTableWidgetItem(text);
    item->setFlags(item->flags() | Qt::ItemIsEditable);
    return item;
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

void setComboByIntData(QComboBox *combo, int value) {
    if (!combo) return;
    for (int i = 0; i < combo->count(); ++i) {
        if (combo->itemData(i).toInt() == value) {
            combo->setCurrentIndex(i);
            return;
        }
    }
}

QString joinIntVector(const std::vector<int> &vals) {
    QStringList parts;
    parts.reserve(static_cast<int>(vals.size()));
    for (std::size_t i = 0; i < vals.size(); ++i) {
        parts.push_back(QString::number(vals[i]));
    }
    return parts.join(QStringLiteral(", "));
}

} // namespace

// ============================================================================
// R9D09OctvbVfPanel Implementation
// ============================================================================

R9D09OctvbVfPanel::R9D09OctvbVfPanel(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      confirmHook_(),
      suppressDialogs_(ctx.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")),
      defaultConfirmWhenSuppressed_(true),
      lastError_(false),
      lastErrorCode_(0),
      octvbEntries_(),
      lastBoostPlan_(),
      vfPoints_(),
      dieSenseProposal_(),
      lastSweepResult_(),
      traceSamples_(),
      lastOcGate_(),
      lastCaptureResult_(),
      sweepCancelled_(false),
      traceSession_(),
      traceSessionGen_(core::S05IntelGen::AdlRplRkl),
      traceSessionMode_(core::S05ExecutionMode::SafeHardwareWrite),
      traceSessionCpu_(ctx.initialCpu),
      traceSessionBclk_(100.0),
      traceTimer_(nullptr),
      genCombo_(nullptr),
      modeCombo_(nullptr),
      cpuSpin_(nullptr),
      cuCombo_(nullptr),
      coreIdsEdit_(nullptr),
      loadCaptureBtn_(nullptr),
      exportJsonBtn_(nullptr),
      exportCsvBtn_(nullptr),
      statusBanner_(nullptr),
      subTabs_(nullptr),
      octvbSelectorSpin_(nullptr),
      octvbReadBtn_(nullptr),
      octvbAddRowBtn_(nullptr),
      octvbRemoveRowBtn_(nullptr),
      octvbWriteBtn_(nullptr),
      octvbAuditLabel_(nullptr),
      octvbTable_(nullptr),
      boostKindCombo_(nullptr),
      boostBclkSpin_(nullptr),
      readBclkBtn_(nullptr),
      boostTargetMhzSpin_(nullptr),
      boostRplCheck_(nullptr),
      boostTrlEdit_(nullptr),
      boostPerCoreEdit_(nullptr),
      boostGranularEdit_(nullptr),
      boostPreviewBtn_(nullptr),
      boostApplyBtn_(nullptr),
      boostSummaryLabel_(nullptr),
      vfDomainCombo_(nullptr),
      vfPerCoreCheck_(nullptr),
      vfCoreOrTileSpin_(nullptr),
      vfRowSpin_(nullptr),
      vfOffsetSpin_(nullptr),
      vfReadBtn_(nullptr),
      vfWriteBtn_(nullptr),
      vfTelemetryBtn_(nullptr),
      vfCodecPreviewLabel_(nullptr),
      vfTelemetryLabel_(nullptr),
      vfTable_(nullptr),
      dieSenseLlcSpin_(nullptr),
      dieSenseVrmLlLabel_(nullptr),
      dieSenseAcLlSpin_(nullptr),
      dieSenseDcLlSpin_(nullptr),
      readAcDcLlBtn_(nullptr),
      dieSenseRowSpin_(nullptr),
      dieSenseTargetMvSpin_(nullptr),
      dieSenseComputeBtn_(nullptr),
      dieSenseTable_(nullptr),
      dieSenseText_(nullptr),
      vfCurvePlot_(nullptr),
      curveRatiosEdit_(nullptr),
      curveBclkSpin_(nullptr),
      curvePerCoreCheck_(nullptr),
      curveCoresEdit_(nullptr),
      curveRingCheck_(nullptr),
      curveAtomCheck_(nullptr),
      curveRunBtn_(nullptr),
      curveCancelBtn_(nullptr),
      curveExportCsvBtn_(nullptr),
      curveMetaLabel_(nullptr),
      curveTable_(nullptr),
      traceIntervalSpin_(nullptr),
      tracePollOnceBtn_(nullptr),
      traceToggleBtn_(nullptr),
      traceClearBtn_(nullptr),
      traceTable_(nullptr),
      readCapidPciCheck_(nullptr),
      capidEdit_(nullptr),
      ocGateReadBtn_(nullptr),
      ocGateStatusLabel_(nullptr),
      ocLockLabel_(nullptr),
      ocEnableLabel_(nullptr),
      ocOptInLabel_(nullptr),
      octvbSupportLabel_(nullptr),
      ocGateTable_(nullptr),
      captureTable_(nullptr) {
    setObjectName(QStringLiteral("r9D09OctvbVfPanel"));
    setWindowTitle(QStringLiteral("Intel OCTVB, V/F Points, DieSense & VF Curve (D09)"));

    // Timer created OFF; never started in constructor (ZERO hardware/timer I/O in ctor).
    traceTimer_ = new QTimer(this);
    traceTimer_->setObjectName(QStringLiteral("r9D09TraceTimer"));
    connect(traceTimer_, &QTimer::timeout, this, &R9D09OctvbVfPanel::onTraceTimerTick);

    buildUi();
    onUpdateVfCodecPreview();
    onDieSenseLlcChanged(dieSenseLlcSpin_->value());

    const QString busState = ctx_.transports.hasLowLevel()
                                 ? QStringLiteral("Live low-level bus bound (ready; no hardware I/O executed yet).")
                                 : QStringLiteral("Detached/offline mode (no live low-level bus; offline capture JSON & DieSense/boost simulation available).");
    setStatus(busState, false);
}

R9D09OctvbVfPanel::~R9D09OctvbVfPanel() {
    sweepCancelled_.store(true);
    stopLiveTrace();
}

void R9D09OctvbVfPanel::setLiveContext(const R9PanelLiveContext &ctx) {
    stopLiveTrace();
    ctx_ = ctx;
    if (ctx.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) {
        suppressDialogs_ = true;
    }
    if (cpuSpin_) {
        cpuSpin_->setValue(static_cast<int>(std::min<unsigned>(ctx.initialCpu, 255u)));
    }
    const QString busState = ctx_.transports.hasLowLevel()
                                 ? QStringLiteral("Live low-level bus updated.")
                                 : QStringLiteral("Live bus detached (offline mode).");
    setStatus(busState, false);
}

void R9D09OctvbVfPanel::setConfirmHook(R9ConfirmHook hook) {
    confirmHook_ = std::move(hook);
}

void R9D09OctvbVfPanel::setSuppressDialogs(bool suppress) {
    suppressDialogs_ = suppress || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS");
}

void R9D09OctvbVfPanel::setDefaultConfirmWhenSuppressed(bool allow) {
    defaultConfirmWhenSuppressed_ = allow;
}

core::S05IntelGen R9D09OctvbVfPanel::currentGen() const {
    if (!genCombo_) return core::S05IntelGen::AdlRplRkl;
    return static_cast<core::S05IntelGen>(genCombo_->currentData().toInt());
}

core::S05ExecutionMode R9D09OctvbVfPanel::currentMode() const {
    if (!modeCombo_) return core::S05ExecutionMode::SafeHardwareWrite;
    return static_cast<core::S05ExecutionMode>(modeCombo_->currentData().toInt());
}

unsigned R9D09OctvbVfPanel::currentCpu() const {
    return cpuSpin_ ? static_cast<unsigned>(std::max(0, cpuSpin_->value())) : 0u;
}

int R9D09OctvbVfPanel::currentComputeUnit() const {
    return cuCombo_ ? cuCombo_->currentData().toInt() : 0;
}

QString R9D09OctvbVfPanel::statusText() const {
    return statusBanner_ ? statusBanner_->text() : QString();
}

bool R9D09OctvbVfPanel::isLiveTraceActive() const {
    return traceTimer_ != nullptr && traceTimer_->isActive();
}

void R9D09OctvbVfPanel::closeEvent(QCloseEvent *event) {
    sweepCancelled_.store(true);
    stopLiveTrace();
    QWidget::closeEvent(event);
}

// ============================================================================
// UI Construction (ZERO hardware/file/timer I/O)
// ============================================================================

void R9D09OctvbVfPanel::buildUi() {
    auto *rootLayout = new QVBoxLayout(this);
    rootLayout->setContentsMargins(8, 8, 8, 8);
    rootLayout->setSpacing(6);

    // Top Target Context & Offline Capture Toolbar
    auto *topBox = new QGroupBox(QStringLiteral("D09 Target Context & Offline Capture (r9-octvb-vf)"), this);
    auto *topGrid = new QGridLayout(topBox);

    topGrid->addWidget(new QLabel(QStringLiteral("Intel Gen:"), topBox), 0, 0);
    genCombo_ = new QComboBox(topBox);
    genCombo_->setObjectName(QStringLiteral("r9D09GenCombo"));
    genCombo_->addItem(QStringLiteral("Legacy CML (octvb / vfpoints)"),
                       static_cast<int>(core::S05IntelGen::LegacyCml));
    genCombo_->addItem(QStringLiteral("ADL / RPL / RKL (octvb3 / vfpoints)"),
                       static_cast<int>(core::S05IntelGen::AdlRplRkl));
    genCombo_->addItem(QStringLiteral("Arrow Lake (octvb4 / vf_points_arl)"),
                       static_cast<int>(core::S05IntelGen::ArrowLake));
    genCombo_->addItem(QStringLiteral("Nova Lake (octvb5 / vf_points_nvl)"),
                       static_cast<int>(core::S05IntelGen::NovaLake));
    genCombo_->addItem(QStringLiteral("SPR-WS / Xeon HEDT (OCMB 0x01 / Domain 0x10)"),
                       static_cast<int>(core::S05IntelGen::SprHedt));
    genCombo_->setCurrentIndex(1); // ADL/RPL/RKL default
    topGrid->addWidget(genCombo_, 0, 1);

    topGrid->addWidget(new QLabel(QStringLiteral("Mode:"), topBox), 0, 2);
    modeCombo_ = new QComboBox(topBox);
    modeCombo_->setObjectName(QStringLiteral("r9D09ModeCombo"));
    modeCombo_->addItem(QStringLiteral("SafeHardwareWrite (Default)"),
                        static_cast<int>(core::S05ExecutionMode::SafeHardwareWrite));
    modeCombo_->addItem(QStringLiteral("FaithfulElfReplay (Forensic)"),
                        static_cast<int>(core::S05ExecutionMode::FaithfulElfReplay));
    topGrid->addWidget(modeCombo_, 0, 3);

    topGrid->addWidget(new QLabel(QStringLiteral("CPU:"), topBox), 0, 4);
    cpuSpin_ = new QSpinBox(topBox);
    cpuSpin_->setObjectName(QStringLiteral("r9D09CpuSpin"));
    cpuSpin_->setRange(0, 255);
    cpuSpin_->setValue(static_cast<int>(std::min<unsigned>(ctx_.initialCpu, 255u)));
    topGrid->addWidget(cpuSpin_, 0, 5);

    topGrid->addWidget(new QLabel(QStringLiteral("NVL CU:"), topBox), 1, 0);
    cuCombo_ = new QComboBox(topBox);
    cuCombo_->setObjectName(QStringLiteral("r9D09CuCombo"));
    cuCombo_->addItem(QStringLiteral("CU0"), 0);
    cuCombo_->addItem(QStringLiteral("CU1"), 1);
    topGrid->addWidget(cuCombo_, 1, 1);

    topGrid->addWidget(new QLabel(QStringLiteral("Core/Tile IDs:"), topBox), 1, 2);
    coreIdsEdit_ = new QLineEdit(QStringLiteral("0x00, 0x01"), topBox);
    coreIdsEdit_->setObjectName(QStringLiteral("r9D09CoreIdsEdit"));
    coreIdsEdit_->setPlaceholderText(QStringLiteral("Comma-separated hex or decimal CIDs (e.g. 0x04, 0x08)"));
    topGrid->addWidget(coreIdsEdit_, 1, 3, 1, 3);

    auto *ioRow = new QHBoxLayout();
    loadCaptureBtn_ = new QPushButton(QStringLiteral("Load Capture JSON..."), topBox);
    loadCaptureBtn_->setObjectName(QStringLiteral("r9D09LoadCaptureBtn"));
    exportJsonBtn_ = new QPushButton(QStringLiteral("Export Snapshot JSON..."), topBox);
    exportJsonBtn_->setObjectName(QStringLiteral("r9D09ExportJsonBtn"));
    exportCsvBtn_ = new QPushButton(QStringLiteral("Export Table CSV..."), topBox);
    exportCsvBtn_->setObjectName(QStringLiteral("r9D09ExportCsvBtn"));
    ioRow->addWidget(loadCaptureBtn_);
    ioRow->addWidget(exportJsonBtn_);
    ioRow->addWidget(exportCsvBtn_);
    ioRow->addStretch(1);
    topGrid->addLayout(ioRow, 2, 0, 1, 6);

    rootLayout->addWidget(topBox);

    statusBanner_ = r9MakeStatusBanner(this, QStringLiteral("r9D09StatusBanner"), QString());
    rootLayout->addWidget(statusBanner_);

    subTabs_ = new QTabWidget(this);
    subTabs_->setObjectName(QStringLiteral("r9D09SubTabs"));
    subTabs_->addTab(buildOctvbTab(), QStringLiteral("OCTVB & Boost"));
    subTabs_->addTab(buildVfPointsTab(), QStringLiteral("V/F Points"));
    subTabs_->addTab(buildDieSenseTab(), QStringLiteral("DieSense Propose"));
    subTabs_->addTab(buildCurveTraceTab(), QStringLiteral("V/F Curve & Trace"));
    subTabs_->addTab(buildOcGateTab(), QStringLiteral("OC Gate & Capture"));
    rootLayout->addWidget(subTabs_, 1);

    connect(genCombo_, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D09OctvbVfPanel::onGenOrModeChanged);
    connect(modeCombo_, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D09OctvbVfPanel::onGenOrModeChanged);
    connect(cpuSpin_, static_cast<void (QSpinBox::*)(int)>(&QSpinBox::valueChanged),
            this, &R9D09OctvbVfPanel::onTraceConfigChanged);
    connect(loadCaptureBtn_, &QPushButton::clicked, this, &R9D09OctvbVfPanel::onLoadCaptureClicked);
    connect(exportJsonBtn_, &QPushButton::clicked, this, &R9D09OctvbVfPanel::onExportJsonClicked);
    connect(exportCsvBtn_, &QPushButton::clicked, this, &R9D09OctvbVfPanel::onExportCsvClicked);
}

QWidget *R9D09OctvbVfPanel::buildOctvbTab() {
    auto *tab = new QWidget(this);
    tab->setObjectName(QStringLiteral("r9D09OctvbTab"));
    auto *layout = new QVBoxLayout(tab);

    // Live OCTVB Read/Write controls
    auto *rwRow = new QHBoxLayout();
    rwRow->addWidget(new QLabel(QStringLiteral("Selector (0=TRL/Usage, 1+=PerCore):"), tab));
    octvbSelectorSpin_ = new QSpinBox(tab);
    octvbSelectorSpin_->setObjectName(QStringLiteral("r9D09OctvbSelectorSpin"));
    octvbSelectorSpin_->setRange(0, 64);
    octvbSelectorSpin_->setValue(0);
    rwRow->addWidget(octvbSelectorSpin_);

    octvbReadBtn_ = new QPushButton(QStringLiteral("Read OCTVB"), tab);
    octvbReadBtn_->setObjectName(QStringLiteral("r9D09OctvbReadBtn"));
    octvbAddRowBtn_ = new QPushButton(QStringLiteral("Add Row"), tab);
    octvbAddRowBtn_->setObjectName(QStringLiteral("r9D09OctvbAddRowBtn"));
    octvbRemoveRowBtn_ = new QPushButton(QStringLiteral("Remove Row"), tab);
    octvbRemoveRowBtn_->setObjectName(QStringLiteral("r9D09OctvbRemoveRowBtn"));
    octvbWriteBtn_ = new QPushButton(QStringLiteral("Write OCTVB (Confirmed)"), tab);
    octvbWriteBtn_->setObjectName(QStringLiteral("r9D09OctvbWriteBtn"));
    rwRow->addWidget(octvbReadBtn_);
    rwRow->addWidget(octvbAddRowBtn_);
    rwRow->addWidget(octvbRemoveRowBtn_);
    rwRow->addWidget(octvbWriteBtn_);
    rwRow->addStretch(1);
    layout->addLayout(rwRow);

    octvbAuditLabel_ = new QLabel(QStringLiteral("OCTVB launch & scroll safety: SafeScrollArea active."), tab);
    octvbAuditLabel_->setObjectName(QStringLiteral("r9D09OctvbAuditLabel"));
    octvbAuditLabel_->setWordWrap(true);
    layout->addWidget(octvbAuditLabel_);

    octvbTable_ = new QTableWidget(tab);
    octvbTable_->setObjectName(QStringLiteral("r9D09OctvbTable"));
    octvbTable_->setColumnCount(7);
    octvbTable_->setHorizontalHeaderLabels(QStringList()
                                           << QStringLiteral("Index")
                                           << QStringLiteral("Ref Ratio")
                                           << QStringLiteral("Temp A (C)")
                                           << QStringLiteral("Bins A")
                                           << QStringLiteral("Temp B (C)")
                                           << QStringLiteral("Bins B")
                                           << QStringLiteral("CU"));
    octvbTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    octvbTable_->setAlternatingRowColors(true);
    octvbTable_->verticalHeader()->setVisible(false);
    octvbTable_->horizontalHeader()->setStretchLastSection(true);
    layout->addWidget(octvbTable_, 1);

    // OCTVB Auto-Boost Group
    auto *boostBox = new QGroupBox(QStringLiteral("OCTVB Auto-Boost Planner & Apply (octvb-boost)"), tab);
    auto *boostGrid = new QGridLayout(boostBox);

    boostGrid->addWidget(new QLabel(QStringLiteral("Boost Action:"), boostBox), 0, 0);
    boostKindCombo_ = new QComboBox(boostBox);
    boostKindCombo_->setObjectName(QStringLiteral("r9D09BoostKindCombo"));
    boostKindCombo_->addItem(QStringLiteral("+1 Boost"),
                             static_cast<int>(core::OctvbBoostRequest::Kind::Plus1));
    boostKindCombo_->addItem(QStringLiteral("+2 Boost"),
                             static_cast<int>(core::OctvbBoostRequest::Kind::Plus2));
    boostKindCombo_->addItem(QStringLiteral("Boost Until MHz"),
                             static_cast<int>(core::OctvbBoostRequest::Kind::UntilMhz));
    boostGrid->addWidget(boostKindCombo_, 0, 1);

    boostGrid->addWidget(new QLabel(QStringLiteral("BCLK (MHz):"), boostBox), 0, 2);
    boostBclkSpin_ = new QDoubleSpinBox(boostBox);
    boostBclkSpin_->setObjectName(QStringLiteral("r9D09BoostBclkSpin"));
    boostBclkSpin_->setRange(20.0, 700.0);
    boostBclkSpin_->setDecimals(3);
    boostBclkSpin_->setValue(100.0);
    boostGrid->addWidget(boostBclkSpin_, 0, 3);

    readBclkBtn_ = new QPushButton(QStringLiteral("Read BCLK (OCMB)"), boostBox);
    readBclkBtn_->setObjectName(QStringLiteral("r9D09ReadBclkBtn"));
    boostGrid->addWidget(readBclkBtn_, 0, 4);

    boostGrid->addWidget(new QLabel(QStringLiteral("Target MHz:"), boostBox), 1, 0);
    boostTargetMhzSpin_ = new QDoubleSpinBox(boostBox);
    boostTargetMhzSpin_->setObjectName(QStringLiteral("r9D09BoostTargetMhzSpin"));
    boostTargetMhzSpin_->setRange(0.0, 20000.0);
    boostTargetMhzSpin_->setDecimals(1);
    boostTargetMhzSpin_->setValue(5800.0);
    boostGrid->addWidget(boostTargetMhzSpin_, 1, 1);

    boostRplCheck_ = new QCheckBox(QStringLiteral("RPL (+30C offset)"), boostBox);
    boostRplCheck_->setObjectName(QStringLiteral("r9D09BoostRplCheck"));
    boostGrid->addWidget(boostRplCheck_, 1, 2, 1, 3);

    boostGrid->addWidget(new QLabel(QStringLiteral("TRL Ratios (CSV):"), boostBox), 2, 0);
    boostTrlEdit_ = new QLineEdit(QStringLiteral("55,55,53,53,52,52,51,51"), boostBox);
    boostTrlEdit_->setObjectName(QStringLiteral("r9D09BoostTrlEdit"));
    boostGrid->addWidget(boostTrlEdit_, 2, 1, 1, 4);

    boostGrid->addWidget(new QLabel(QStringLiteral("Per-Core Ratios (CSV):"), boostBox), 3, 0);
    boostPerCoreEdit_ = new QLineEdit(QStringLiteral("55,55,53,53,52,52,51,51"), boostBox);
    boostPerCoreEdit_->setObjectName(QStringLiteral("r9D09BoostPerCoreEdit"));
    boostGrid->addWidget(boostPerCoreEdit_, 3, 1, 1, 4);

    boostGrid->addWidget(new QLabel(QStringLiteral("NVL Granular Minus (CSV):"), boostBox), 4, 0);
    boostGranularEdit_ = new QLineEdit(boostBox);
    boostGranularEdit_->setObjectName(QStringLiteral("r9D09BoostGranularEdit"));
    boostGranularEdit_->setPlaceholderText(QStringLiteral("Optional cents subtracted per core (NVL Until MHz)"));
    boostGrid->addWidget(boostGranularEdit_, 4, 1, 1, 4);

    auto *boostBtns = new QHBoxLayout();
    boostPreviewBtn_ = new QPushButton(QStringLiteral("Preview Boost Plan"), boostBox);
    boostPreviewBtn_->setObjectName(QStringLiteral("r9D09BoostPreviewBtn"));
    boostApplyBtn_ = new QPushButton(QStringLiteral("Apply Boost to Hardware (Confirmed)"), boostBox);
    boostApplyBtn_->setObjectName(QStringLiteral("r9D09BoostApplyBtn"));
    boostBtns->addWidget(boostPreviewBtn_);
    boostBtns->addWidget(boostApplyBtn_);
    boostBtns->addStretch(1);
    boostGrid->addLayout(boostBtns, 5, 0, 1, 5);

    boostSummaryLabel_ = new QLabel(QStringLiteral("No boost plan computed yet."), boostBox);
    boostSummaryLabel_->setObjectName(QStringLiteral("r9D09BoostSummaryLabel"));
    boostSummaryLabel_->setWordWrap(true);
    boostGrid->addWidget(boostSummaryLabel_, 6, 0, 1, 5);

    layout->addWidget(boostBox);

    connect(octvbReadBtn_, &QPushButton::clicked, this, &R9D09OctvbVfPanel::readOctvb);
    connect(octvbAddRowBtn_, &QPushButton::clicked, this, &R9D09OctvbVfPanel::onAddOctvbRow);
    connect(octvbRemoveRowBtn_, &QPushButton::clicked, this, &R9D09OctvbVfPanel::onRemoveOctvbRow);
    connect(octvbWriteBtn_, &QPushButton::clicked, this, &R9D09OctvbVfPanel::writeOctvb);
    connect(readBclkBtn_, &QPushButton::clicked, this, &R9D09OctvbVfPanel::readBclkFromOcmb);
    connect(boostPreviewBtn_, &QPushButton::clicked, this, &R9D09OctvbVfPanel::previewOctvbBoost);
    connect(boostApplyBtn_, &QPushButton::clicked, this, &R9D09OctvbVfPanel::applyOctvbBoost);
    return tab;
}

QWidget *R9D09OctvbVfPanel::buildVfPointsTab() {
    auto *tab = new QWidget(this);
    tab->setObjectName(QStringLiteral("r9D09VfPointsTab"));
    auto *layout = new QVBoxLayout(tab);

    auto *ctrlGrid = new QGridLayout();
    ctrlGrid->addWidget(new QLabel(QStringLiteral("OC Domain:"), tab), 0, 0);
    vfDomainCombo_ = new QComboBox(tab);
    vfDomainCombo_->setObjectName(QStringLiteral("r9D09VfDomainCombo"));
    vfDomainCombo_->addItem(QStringLiteral("0 - IA Core"), 0);
    vfDomainCombo_->addItem(QStringLiteral("1 - GT Graphics"), 1);
    vfDomainCombo_->addItem(QStringLiteral("2 - Ring / Uncore"), 2);
    vfDomainCombo_->addItem(QStringLiteral("3 - System Agent"), 3);
    vfDomainCombo_->addItem(QStringLiteral("4 - Atom / E-Core"), 4);
    vfDomainCombo_->addItem(QStringLiteral("5 - NGU / Fabric"), 5);
    ctrlGrid->addWidget(vfDomainCombo_, 0, 1);

    vfPerCoreCheck_ = new QCheckBox(QStringLiteral("Per-Core Mode"), tab);
    vfPerCoreCheck_->setObjectName(QStringLiteral("r9D09VfPerCoreCheck"));
    ctrlGrid->addWidget(vfPerCoreCheck_, 0, 2);

    ctrlGrid->addWidget(new QLabel(QStringLiteral("Core / Tile Index:"), tab), 0, 3);
    vfCoreOrTileSpin_ = new QSpinBox(tab);
    vfCoreOrTileSpin_->setObjectName(QStringLiteral("r9D09VfCoreOrTileSpin"));
    vfCoreOrTileSpin_->setRange(0, 127);
    vfCoreOrTileSpin_->setValue(0);
    ctrlGrid->addWidget(vfCoreOrTileSpin_, 0, 4);

    ctrlGrid->addWidget(new QLabel(QStringLiteral("UI Row Index:"), tab), 1, 0);
    vfRowSpin_ = new QSpinBox(tab);
    vfRowSpin_->setObjectName(QStringLiteral("r9D09VfRowSpin"));
    vfRowSpin_->setRange(0, 15);
    vfRowSpin_->setValue(0);
    ctrlGrid->addWidget(vfRowSpin_, 1, 1);

    ctrlGrid->addWidget(new QLabel(QStringLiteral("Offset (mV):"), tab), 1, 2);
    vfOffsetSpin_ = new QSpinBox(tab);
    vfOffsetSpin_->setObjectName(QStringLiteral("r9D09VfOffsetSpin"));
    vfOffsetSpin_->setRange(-1000, 999);
    vfOffsetSpin_->setValue(0);
    ctrlGrid->addWidget(vfOffsetSpin_, 1, 3);

    auto *btnRow = new QHBoxLayout();
    vfReadBtn_ = new QPushButton(QStringLiteral("Read V/F Points"), tab);
    vfReadBtn_->setObjectName(QStringLiteral("r9D09VfReadBtn"));
    vfWriteBtn_ = new QPushButton(QStringLiteral("Write V/F Offset (Confirmed)"), tab);
    vfWriteBtn_->setObjectName(QStringLiteral("r9D09VfWriteBtn"));
    vfTelemetryBtn_ = new QPushButton(QStringLiteral("Read Live Telemetry"), tab);
    vfTelemetryBtn_->setObjectName(QStringLiteral("r9D09VfTelemetryBtn"));
    btnRow->addWidget(vfReadBtn_);
    btnRow->addWidget(vfWriteBtn_);
    btnRow->addWidget(vfTelemetryBtn_);
    btnRow->addStretch(1);
    ctrlGrid->addLayout(btnRow, 2, 0, 1, 5);
    layout->addLayout(ctrlGrid);

    vfCodecPreviewLabel_ = new QLabel(tab);
    vfCodecPreviewLabel_->setObjectName(QStringLiteral("r9D09VfCodecPreviewLabel"));
    vfCodecPreviewLabel_->setWordWrap(true);
    layout->addWidget(vfCodecPreviewLabel_);

    vfTelemetryLabel_ = new QLabel(QStringLiteral("Live V/F telemetry: idle (R8 NVL uses MSR 0x196)."), tab);
    vfTelemetryLabel_->setObjectName(QStringLiteral("r9D09VfTelemetryLabel"));
    vfTelemetryLabel_->setWordWrap(true);
    layout->addWidget(vfTelemetryLabel_);

    vfTable_ = new QTableWidget(tab);
    vfTable_->setObjectName(QStringLiteral("r9D09VfTable"));
    configureReadOnlyTable(vfTable_, QStringList()
                                         << QStringLiteral("Row")
                                         << QStringLiteral("Point Index")
                                         << QStringLiteral("Ratio")
                                         << QStringLiteral("Offset (mV)")
                                         << QStringLiteral("Raw lo32"));
    layout->addWidget(vfTable_, 1);

    connect(vfDomainCombo_, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D09OctvbVfPanel::onUpdateVfCodecPreview);
    connect(vfPerCoreCheck_, &QCheckBox::toggled,
            this, &R9D09OctvbVfPanel::onUpdateVfCodecPreview);
    connect(vfOffsetSpin_, static_cast<void (QSpinBox::*)(int)>(&QSpinBox::valueChanged),
            this, &R9D09OctvbVfPanel::onUpdateVfCodecPreview);
    connect(vfReadBtn_, &QPushButton::clicked, this, &R9D09OctvbVfPanel::readVfPoints);
    connect(vfWriteBtn_, &QPushButton::clicked, this, &R9D09OctvbVfPanel::writeVfPoint);
    connect(vfTelemetryBtn_, &QPushButton::clicked, this, &R9D09OctvbVfPanel::readVfTelemetry);
    connect(vfTable_, &QTableWidget::itemSelectionChanged, this, &R9D09OctvbVfPanel::onVfRowSelected);
    return tab;
}

QWidget *R9D09OctvbVfPanel::buildDieSenseTab() {
    auto *tab = new QWidget(this);
    tab->setObjectName(QStringLiteral("r9D09DieSenseTab"));
    auto *layout = new QVBoxLayout(tab);

    auto *grid = new QGridLayout();
    grid->addWidget(new QLabel(QStringLiteral("LLC Level (1..8):"), tab), 0, 0);
    dieSenseLlcSpin_ = new QSpinBox(tab);
    dieSenseLlcSpin_->setObjectName(QStringLiteral("r9D09DieSenseLlcSpin"));
    dieSenseLlcSpin_->setRange(1, 8);
    dieSenseLlcSpin_->setValue(4);
    grid->addWidget(dieSenseLlcSpin_, 0, 1);

    dieSenseVrmLlLabel_ = new QLabel(QStringLiteral("VRM LLC: 0.98 mOhm"), tab);
    dieSenseVrmLlLabel_->setObjectName(QStringLiteral("r9D09DieSenseVrmLlLabel"));
    grid->addWidget(dieSenseVrmLlLabel_, 0, 2, 1, 2);

    grid->addWidget(new QLabel(QStringLiteral("AC Loadline (mOhm):"), tab), 1, 0);
    dieSenseAcLlSpin_ = new QDoubleSpinBox(tab);
    dieSenseAcLlSpin_->setObjectName(QStringLiteral("r9D09DieSenseAcLlSpin"));
    dieSenseAcLlSpin_->setRange(0.0, 100.0);
    dieSenseAcLlSpin_->setDecimals(4);
    dieSenseAcLlSpin_->setValue(0.5);
    grid->addWidget(dieSenseAcLlSpin_, 1, 1);

    grid->addWidget(new QLabel(QStringLiteral("DC Loadline (mOhm):"), tab), 1, 2);
    dieSenseDcLlSpin_ = new QDoubleSpinBox(tab);
    dieSenseDcLlSpin_->setObjectName(QStringLiteral("r9D09DieSenseDcLlSpin"));
    dieSenseDcLlSpin_->setRange(0.0, 100.0);
    dieSenseDcLlSpin_->setDecimals(4);
    dieSenseDcLlSpin_->setValue(0.98);
    grid->addWidget(dieSenseDcLlSpin_, 1, 3);

    readAcDcLlBtn_ = new QPushButton(QStringLiteral("Read AC/DC LL (PCode)"), tab);
    readAcDcLlBtn_->setObjectName(QStringLiteral("r9D09ReadAcDcLlBtn"));
    grid->addWidget(readAcDcLlBtn_, 1, 4);

    grid->addWidget(new QLabel(QStringLiteral("Anchor Row:"), tab), 2, 0);
    dieSenseRowSpin_ = new QSpinBox(tab);
    dieSenseRowSpin_->setObjectName(QStringLiteral("r9D09DieSenseRowSpin"));
    dieSenseRowSpin_->setRange(0, 15);
    dieSenseRowSpin_->setValue(0);
    grid->addWidget(dieSenseRowSpin_, 2, 1);

    grid->addWidget(new QLabel(QStringLiteral("Target DieSense (mV):"), tab), 2, 2);
    dieSenseTargetMvSpin_ = new QSpinBox(tab);
    dieSenseTargetMvSpin_->setObjectName(QStringLiteral("r9D09DieSenseTargetMvSpin"));
    dieSenseTargetMvSpin_->setRange(400, 2000);
    dieSenseTargetMvSpin_->setValue(1280);
    grid->addWidget(dieSenseTargetMvSpin_, 2, 3);

    dieSenseComputeBtn_ = new QPushButton(QStringLiteral("Compute DieSense Proposal"), tab);
    dieSenseComputeBtn_->setObjectName(QStringLiteral("r9D09DieSenseComputeBtn"));
    grid->addWidget(dieSenseComputeBtn_, 2, 4);

    layout->addLayout(grid);

    dieSenseTable_ = new QTableWidget(tab);
    dieSenseTable_->setObjectName(QStringLiteral("r9D09DieSenseTable"));
    configureReadOnlyTable(dieSenseTable_, QStringList()
                                               << QStringLiteral("Point Index")
                                               << QStringLiteral("Ratio")
                                               << QStringLiteral("Load Current (A)")
                                               << QStringLiteral("Target DieSense (mV)")
                                               << QStringLiteral("Proposed Offset (mV)"));
    layout->addWidget(dieSenseTable_, 1);

    dieSenseText_ = new QPlainTextEdit(tab);
    dieSenseText_->setObjectName(QStringLiteral("r9D09DieSenseText"));
    dieSenseText_->setReadOnly(true);
    dieSenseText_->setMaximumHeight(140);
    dieSenseText_->setPlaceholderText(QStringLiteral("Formatted proposed_vfpt output will appear here."));
    layout->addWidget(dieSenseText_);

    connect(dieSenseLlcSpin_, static_cast<void (QSpinBox::*)(int)>(&QSpinBox::valueChanged),
            this, &R9D09OctvbVfPanel::onDieSenseLlcChanged);
    connect(readAcDcLlBtn_, &QPushButton::clicked, this, &R9D09OctvbVfPanel::readAcDcLoadline);
    connect(dieSenseComputeBtn_, &QPushButton::clicked, this, &R9D09OctvbVfPanel::computeDieSenseProposal);
    return tab;
}

QWidget *R9D09OctvbVfPanel::buildCurveTraceTab() {
    auto *tab = new QWidget(this);
    tab->setObjectName(QStringLiteral("r9D09CurveTraceTab"));
    auto *layout = new QVBoxLayout(tab);

    // Pure QPainter R9SimpleCurveWidget (pure QtWidgets 2D plot)
    vfCurvePlot_ = new R9SimpleCurveWidget(tab);
    vfCurvePlot_->setObjectName(QStringLiteral("r9D09VfCurvePlot"));
    vfCurvePlot_->setTitle(QStringLiteral("Intel V/F Curve & Live Trace"));
    vfCurvePlot_->setAxisLabels(QStringLiteral("Frequency (MHz)"), QStringLiteral("Voltage (mV)"));
    vfCurvePlot_->setMinimumHeight(200);
    layout->addWidget(vfCurvePlot_);

    // V/F Curve Sweep controls
    auto *sweepBox = new QGroupBox(QStringLiteral("V/F Curve Sweep (vf-curve)"), tab);
    auto *sweepGrid = new QGridLayout(sweepBox);

    sweepGrid->addWidget(new QLabel(QStringLiteral("Sweep Ratios (CSV):"), sweepBox), 0, 0);
    curveRatiosEdit_ = new QLineEdit(QStringLiteral("48,50,52"), sweepBox);
    curveRatiosEdit_->setObjectName(QStringLiteral("r9D09CurveRatiosEdit"));
    sweepGrid->addWidget(curveRatiosEdit_, 0, 1);

    sweepGrid->addWidget(new QLabel(QStringLiteral("BCLK (MHz):"), sweepBox), 0, 2);
    curveBclkSpin_ = new QDoubleSpinBox(sweepBox);
    curveBclkSpin_->setObjectName(QStringLiteral("r9D09CurveBclkSpin"));
    curveBclkSpin_->setRange(20.0, 700.0);
    curveBclkSpin_->setDecimals(2);
    curveBclkSpin_->setValue(100.0);
    sweepGrid->addWidget(curveBclkSpin_, 0, 3);

    curvePerCoreCheck_ = new QCheckBox(QStringLiteral("Per-Core Sweep"), sweepBox);
    curvePerCoreCheck_->setObjectName(QStringLiteral("r9D09CurvePerCoreCheck"));
    sweepGrid->addWidget(curvePerCoreCheck_, 1, 0);

    sweepGrid->addWidget(new QLabel(QStringLiteral("Core IDs (CSV):"), sweepBox), 1, 1);
    curveCoresEdit_ = new QLineEdit(QStringLiteral("0,1"), sweepBox);
    curveCoresEdit_->setObjectName(QStringLiteral("r9D09CurveCoresEdit"));
    sweepGrid->addWidget(curveCoresEdit_, 1, 2);

    auto *domChecks = new QHBoxLayout();
    curveRingCheck_ = new QCheckBox(QStringLiteral("Include Ring"), sweepBox);
    curveRingCheck_->setObjectName(QStringLiteral("r9D09CurveRingCheck"));
    curveRingCheck_->setChecked(true);
    curveAtomCheck_ = new QCheckBox(QStringLiteral("Include Atom"), sweepBox);
    curveAtomCheck_->setObjectName(QStringLiteral("r9D09CurveAtomCheck"));
    domChecks->addWidget(curveRingCheck_);
    domChecks->addWidget(curveAtomCheck_);
    sweepGrid->addLayout(domChecks, 1, 3);

    auto *sweepBtns = new QHBoxLayout();
    curveRunBtn_ = new QPushButton(QStringLiteral("Run V/F Curve Sweep (Confirmed)"), sweepBox);
    curveRunBtn_->setObjectName(QStringLiteral("r9D09CurveRunBtn"));
    curveCancelBtn_ = new QPushButton(QStringLiteral("Cancel Sweep"), sweepBox);
    curveCancelBtn_->setObjectName(QStringLiteral("r9D09CurveCancelBtn"));
    curveExportCsvBtn_ = new QPushButton(QStringLiteral("Export Curve CSV..."), sweepBox);
    curveExportCsvBtn_->setObjectName(QStringLiteral("r9D09CurveExportCsvBtn"));
    sweepBtns->addWidget(curveRunBtn_);
    sweepBtns->addWidget(curveCancelBtn_);
    sweepBtns->addWidget(curveExportCsvBtn_);
    sweepBtns->addStretch(1);
    sweepGrid->addLayout(sweepBtns, 2, 0, 1, 4);

    curveMetaLabel_ = new QLabel(QStringLiteral("Sweep idle (turbo limits auto-restored on exit/cancel in Safe mode)."), sweepBox);
    curveMetaLabel_->setObjectName(QStringLiteral("r9D09CurveMetaLabel"));
    curveMetaLabel_->setWordWrap(true);
    sweepGrid->addWidget(curveMetaLabel_, 3, 0, 1, 4);

    curveTable_ = new QTableWidget(sweepBox);
    curveTable_->setObjectName(QStringLiteral("r9D09CurveTable"));
    configureReadOnlyTable(curveTable_, QStringList()
                                            << QStringLiteral("Domain / Core")
                                            << QStringLiteral("Ratio")
                                            << QStringLiteral("Freq (MHz)")
                                            << QStringLiteral("Voltage (mV)"));
    curveTable_->setMaximumHeight(150);
    sweepGrid->addWidget(curveTable_, 4, 0, 1, 4);
    layout->addWidget(sweepBox);

    // Live V/F Trace controls (OFF by default)
    auto *traceBox = new QGroupBox(QStringLiteral("Live V/F Trace (vf-trace, non-blocking)"), tab);
    auto *traceLayout = new QVBoxLayout(traceBox);

    auto *traceBtns = new QHBoxLayout();
    traceBtns->addWidget(new QLabel(QStringLiteral("Interval (ms):"), traceBox));
    traceIntervalSpin_ = new QSpinBox(traceBox);
    traceIntervalSpin_->setObjectName(QStringLiteral("r9D09TraceIntervalSpin"));
    traceIntervalSpin_->setRange(50, 5000);
    traceIntervalSpin_->setValue(250);
    traceBtns->addWidget(traceIntervalSpin_);

    tracePollOnceBtn_ = new QPushButton(QStringLiteral("Poll Trace Once"), traceBox);
    tracePollOnceBtn_->setObjectName(QStringLiteral("r9D09TracePollOnceBtn"));
    traceToggleBtn_ = new QPushButton(QStringLiteral("Start Live Trace"), traceBox);
    traceToggleBtn_->setObjectName(QStringLiteral("r9D09TraceToggleBtn"));
    traceClearBtn_ = new QPushButton(QStringLiteral("Clear Trace"), traceBox);
    traceClearBtn_->setObjectName(QStringLiteral("r9D09TraceClearBtn"));
    traceBtns->addWidget(tracePollOnceBtn_);
    traceBtns->addWidget(traceToggleBtn_);
    traceBtns->addWidget(traceClearBtn_);
    traceBtns->addStretch(1);
    traceLayout->addLayout(traceBtns);

    traceTable_ = new QTableWidget(traceBox);
    traceTable_->setObjectName(QStringLiteral("r9D09TraceTable"));
    configureReadOnlyTable(traceTable_, QStringList()
                                            << QStringLiteral("Sample #")
                                            << QStringLiteral("CPU")
                                            << QStringLiteral("Ratio")
                                            << QStringLiteral("Freq (MHz)")
                                            << QStringLiteral("Voltage (mV)"));
    traceTable_->setMaximumHeight(130);
    traceLayout->addWidget(traceTable_);
    layout->addWidget(traceBox);

    connect(curveBclkSpin_, static_cast<void (QDoubleSpinBox::*)(double)>(&QDoubleSpinBox::valueChanged),
            this, &R9D09OctvbVfPanel::onTraceConfigChanged);
    connect(curveRunBtn_, &QPushButton::clicked, this, &R9D09OctvbVfPanel::runVfCurveSweep);
    connect(curveCancelBtn_, &QPushButton::clicked, this, &R9D09OctvbVfPanel::cancelVfCurveSweep);
    connect(curveExportCsvBtn_, &QPushButton::clicked, this, &R9D09OctvbVfPanel::onExportCurveCsvClicked);
    connect(tracePollOnceBtn_, &QPushButton::clicked, this, &R9D09OctvbVfPanel::pollVfTraceOnce);
    connect(traceToggleBtn_, &QPushButton::clicked, this, &R9D09OctvbVfPanel::onToggleLiveTrace);
    connect(traceClearBtn_, &QPushButton::clicked, this, &R9D09OctvbVfPanel::clearTrace);
    return tab;
}

QWidget *R9D09OctvbVfPanel::buildOcGateTab() {
    auto *tab = new QWidget(this);
    tab->setObjectName(QStringLiteral("r9D09OcGateTab"));
    auto *layout = new QVBoxLayout(tab);

    auto *gateBox = new QGroupBox(QStringLiteral("OC Gate & Launch Routing Probe (oc-gate)"), tab);
    auto *gateGrid = new QGridLayout(gateBox);

    readCapidPciCheck_ = new QCheckBox(QStringLiteral("Read CAPID0_B from PCI 0:0.0+0xE8"), gateBox);
    readCapidPciCheck_->setObjectName(QStringLiteral("r9D09ReadCapidPciCheck"));
    readCapidPciCheck_->setChecked(true);
    gateGrid->addWidget(readCapidPciCheck_, 0, 0, 1, 2);

    gateGrid->addWidget(new QLabel(QStringLiteral("Manual CAPID0_B:"), gateBox), 0, 2);
    capidEdit_ = new QLineEdit(QStringLiteral("0x20000000"), gateBox);
    capidEdit_->setObjectName(QStringLiteral("r9D09CapidEdit"));
    gateGrid->addWidget(capidEdit_, 0, 3);

    ocGateReadBtn_ = new QPushButton(QStringLiteral("Read OC Gate & Launch Status"), gateBox);
    ocGateReadBtn_->setObjectName(QStringLiteral("r9D09OcGateReadBtn"));
    gateGrid->addWidget(ocGateReadBtn_, 0, 4);

    ocGateStatusLabel_ = new QLabel(QStringLiteral("Gate: (not queried)"), gateBox);
    ocGateStatusLabel_->setObjectName(QStringLiteral("r9D09OcGateStatusLabel"));
    ocLockLabel_ = new QLabel(QStringLiteral("OC Lock: --"), gateBox);
    ocLockLabel_->setObjectName(QStringLiteral("r9D09OcLockLabel"));
    ocEnableLabel_ = new QLabel(QStringLiteral("OC Enable: --"), gateBox);
    ocEnableLabel_->setObjectName(QStringLiteral("r9D09OcEnableLabel"));
    ocOptInLabel_ = new QLabel(QStringLiteral("OC OptIn: --"), gateBox);
    ocOptInLabel_->setObjectName(QStringLiteral("r9D09OcOptInLabel"));
    octvbSupportLabel_ = new QLabel(QStringLiteral("OCTVB Support: --"), gateBox);
    octvbSupportLabel_->setObjectName(QStringLiteral("r9D09OctvbSupportLabel"));

    gateGrid->addWidget(ocGateStatusLabel_, 1, 0, 1, 2);
    gateGrid->addWidget(ocLockLabel_, 1, 2);
    gateGrid->addWidget(ocEnableLabel_, 1, 3);
    gateGrid->addWidget(ocOptInLabel_, 1, 4);
    gateGrid->addWidget(octvbSupportLabel_, 2, 0, 1, 5);

    ocGateTable_ = new QTableWidget(gateBox);
    ocGateTable_->setObjectName(QStringLiteral("r9D09OcGateTable"));
    configureReadOnlyTable(ocGateTable_, QStringList()
                                             << QStringLiteral("Metric")
                                             << QStringLiteral("Value")
                                             << QStringLiteral("Detail"));
    gateGrid->addWidget(ocGateTable_, 3, 0, 1, 5);
    layout->addWidget(gateBox, 1);

    auto *capBox = new QGroupBox(QStringLiteral("Decoded Offline S05 Capture Fields"), tab);
    auto *capLayout = new QVBoxLayout(capBox);
    captureTable_ = new QTableWidget(capBox);
    captureTable_->setObjectName(QStringLiteral("r9D09CaptureTable"));
    configureReadOnlyTable(captureTable_, QStringList()
                                              << QStringLiteral("Control")
                                              << QStringLiteral("Label")
                                              << QStringLiteral("Raw")
                                              << QStringLiteral("Display"));
    capLayout->addWidget(captureTable_);
    layout->addWidget(capBox, 1);

    connect(ocGateReadBtn_, &QPushButton::clicked, this, &R9D09OctvbVfPanel::readOcGate);
    return tab;
}

// ============================================================================
// Validation & Parsing Helpers
// ============================================================================

void R9D09OctvbVfPanel::setStatus(const QString &text, bool isError, int errorCode) {
    lastError_ = isError;
    lastErrorCode_ = isError ? errorCode : 0;
    r9SetStatusBanner(statusBanner_, text, isError);
}

bool R9D09OctvbVfPanel::requireLiveBus(const QString &operationName, bool checkIntelHost) {
    if (!ctx_.transports.hasLowLevel()) {
        setStatus(QStringLiteral("%1 requires a live low-level bus (currently detached/offline).")
                      .arg(operationName),
                  true,
                  -ENODEV);
        return false;
    }
    if (checkIntelHost) {
        std::string vendor;
        const int cpuRc = core::r9RequireIntelLiveHost(ctx_.transports, &vendor);
        if (cpuRc != 0) {
            stopLiveTrace();
            const QString hostTag = vendor.empty()
                                        ? QStringLiteral("non-Intel")
                                        : QString::fromStdString(vendor);
            setStatus(QStringLiteral("%1 refused: Intel-only operation unsupported on %2 host (-ENODEV).")
                          .arg(operationName, hostTag),
                      true,
                      cpuRc);
            return false;
        }
    }
    return true;
}

bool R9D09OctvbVfPanel::parseCoreIds(std::vector<std::uint32_t> &out, QString &errorOut) const {
    out.clear();
    errorOut.clear();
    const QString text = coreIdsEdit_ ? coreIdsEdit_->text().trimmed() : QString();
    if (text.isEmpty()) return true;
    const QStringList parts = text.split(QLatin1Char(','));
    for (int i = 0; i < parts.size(); ++i) {
        const QString tok = parts.at(i).trimmed();
        if (tok.isEmpty()) continue;
        std::uint32_t val = 0;
        if (!parseUInt32Token(tok, val)) {
            errorOut = QStringLiteral("Invalid Core/Tile ID token: '%1'").arg(tok);
            return false;
        }
        out.push_back(val);
    }
    return true;
}

bool R9D09OctvbVfPanel::parseIntCsv(const QString &text, int minVal, int maxVal,
                                    std::vector<int> &out, QString &errorOut) const {
    out.clear();
    errorOut.clear();
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty()) return true;
    const QStringList parts = trimmed.split(QLatin1Char(','));
    for (int i = 0; i < parts.size(); ++i) {
        const QString tok = parts.at(i).trimmed();
        if (tok.isEmpty()) continue;
        bool ok = false;
        const int val = tok.toInt(&ok, 10);
        if (!ok || val < minVal || val > maxVal) {
            errorOut = QStringLiteral("Integer '%1' out of range [%2..%3]")
                           .arg(tok)
                           .arg(minVal)
                           .arg(maxVal);
            return false;
        }
        out.push_back(val);
    }
    return true;
}

bool R9D09OctvbVfPanel::parseDoubleCsv(const QString &text, double minVal, double maxVal,
                                       std::vector<double> &out, QString &errorOut) const {
    out.clear();
    errorOut.clear();
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty()) return true;
    const QStringList parts = trimmed.split(QLatin1Char(','));
    for (int i = 0; i < parts.size(); ++i) {
        const QString tok = parts.at(i).trimmed();
        if (tok.isEmpty()) continue;
        bool ok = false;
        const double val = tok.toDouble(&ok);
        if (!ok || !std::isfinite(val) || val < minVal || val > maxVal) {
            errorOut = QStringLiteral("Floating value '%1' out of range [%2..%3]")
                           .arg(tok)
                           .arg(minVal)
                           .arg(maxVal);
            return false;
        }
        out.push_back(val);
    }
    return true;
}

bool R9D09OctvbVfPanel::parseOctvbTableRows(std::vector<core::OctvbEntry> &out,
                                            QString &errorOut) const {
    out.clear();
    errorOut.clear();
    if (!octvbTable_ || octvbTable_->rowCount() <= 0) {
        errorOut = QStringLiteral("OCTVB table has no rows to write.");
        return false;
    }

    const int rows = octvbTable_->rowCount();
    out.reserve(static_cast<std::size_t>(rows));
    for (int r = 0; r < rows; ++r) {
        auto readCellInt = [&](int col, const char *colName, int minV, int maxV, int &dst) -> bool {
            const QTableWidgetItem *item = octvbTable_->item(r, col);
            const QString txt = item ? item->text().trimmed() : QString();
            bool ok = false;
            const int v = txt.toInt(&ok, 10);
            if (!ok || v < minV || v > maxV) {
                errorOut = QStringLiteral("Row %1 %2 invalid ('%3', expected %4..%5).")
                               .arg(r)
                               .arg(QString::fromLatin1(colName))
                               .arg(txt)
                               .arg(minV)
                               .arg(maxV);
                return false;
            }
            dst = v;
            return true;
        };

        core::OctvbEntry e;
        if (!readCellInt(0, "Index", 0, 255, e.index)) return false;
        if (!readCellInt(1, "Ref Ratio", 0, 255, e.ratio)) return false;
        if (!readCellInt(2, "Temp A", 0, 255, e.tempA)) return false;
        if (!readCellInt(3, "Bins A", 0, 255, e.binsA)) return false;
        if (!readCellInt(4, "Temp B", 0, 255, e.tempB)) return false;
        if (!readCellInt(5, "Bins B", 0, 255, e.binsB)) return false;
        if (!readCellInt(6, "CU", 0, 1, e.computeUnit)) return false;
        out.push_back(e);
    }
    return true;
}

core::VfCodecVariant R9D09OctvbVfPanel::activeVfCodecVariant() const {
    if (currentMode() == core::S05ExecutionMode::SafeHardwareWrite) {
        return core::VfCodecVariant::SafeExact;
    }
    const core::S05IntelGen gen = currentGen();
    const int domain = vfDomainCombo_ ? vfDomainCombo_->currentData().toInt() : 0;
    const bool perCore = vfPerCoreCheck_ && vfPerCoreCheck_->isChecked();
    if (gen == core::S05IntelGen::NovaLake) {
        return (!perCore && domain == 2)
                   ? core::VfCodecVariant::ElfRoundingWithSub1
                   : core::VfCodecVariant::ElfRoundingWithCallerP1;
    }
    if (!perCore && domain == 0 && gen != core::S05IntelGen::ArrowLake) {
        return core::VfCodecVariant::ElfLegacyCoreTrunc;
    }
    if (!perCore && domain == 2) {
        return core::VfCodecVariant::ElfRoundingWithSub1;
    }
    return core::VfCodecVariant::ElfRoundingWithCallerP1;
}

// ============================================================================
// 1. OCTVB (octvb-read, octvb-write, octvb-boost)
// ============================================================================

bool R9D09OctvbVfPanel::readOctvb() {
    if (!requireLiveBus(QStringLiteral("octvb-read"))) return false;

    std::vector<std::uint32_t> coreIds;
    QString parseErr;
    if (!parseCoreIds(coreIds, parseErr)) {
        setStatus(QStringLiteral("octvb-read error: %1").arg(parseErr), true);
        return false;
    }

    core::R8LowLevelBus &bus = *ctx_.transports.lowLevel;
    const core::S05IntelGen gen = currentGen();
    const core::S05ExecutionMode mode = currentMode();
    const int selectorIdx = octvbSelectorSpin_->value();
    const int cu = currentComputeUnit();

    bool octvbSupported = true;
    int supRc = 0;
    const bool probeSupport = (gen != core::S05IntelGen::NovaLake);
    if (probeSupport) {
        // R8 Deltas #1/#2: skip 0x80000124 octvb_support() probe on NVL by default.
        supRc = core::s05ReadOctvbSupport(bus, octvbSupported);
    }
    const core::S05LaunchDecision launch = core::s05EvaluateOctvbLaunch(gen, octvbSupported, true);
    const core::S05ScrollBarAudit scrollAudit = core::s05AuditOctvbScrollSafety(mode);

    octvbAuditLabel_->setText(
        QStringLiteral("Launch window: %1 (support probe=%2, checked=%3, scrollSafe=%4)")
            .arg(QString::fromStdString(launch.primaryWindow.empty() ? "blocked" : launch.primaryWindow))
            .arg(!probeSupport ? QStringLiteral("skipped(R8 NVL bypass)")
                               : (supRc == 0 ? (octvbSupported ? QStringLiteral("true") : QStringLiteral("false"))
                                             : errnoSummary(supRc)))
            .arg(launch.octvbSupportChecked ? QStringLiteral("yes") : QStringLiteral("no(R8 NVL bypass)"))
            .arg(scrollAudit.usesSafeScrollArea ? QStringLiteral("true") : QStringLiteral("false")));

    std::vector<core::OctvbEntry> entries;
    const int rc = core::s05ReadOctvb(bus, gen, selectorIdx, cu, coreIds, entries);
    if (rc != 0) {
        setStatus(QStringLiteral("octvb-read failed: %1").arg(errnoSummary(rc)), true);
        return false;
    }

    octvbEntries_ = entries;
    populateOctvbTable(octvbEntries_);
    setStatus(QStringLiteral("octvb-read succeeded (%1 row(s), gen=%2, selector=%3, CU%4).")
                  .arg(static_cast<int>(entries.size()))
                  .arg(genToString(gen))
                  .arg(selectorIdx)
                  .arg(cu),
              false);
    return true;
}

bool R9D09OctvbVfPanel::writeOctvb() {
    std::vector<core::OctvbEntry> rows;
    QString err;
    if (!parseOctvbTableRows(rows, err)) {
        setStatus(QStringLiteral("octvb-write validation error: %1").arg(err), true);
        return false;
    }
    std::vector<std::uint32_t> coreIds;
    if (!parseCoreIds(coreIds, err)) {
        setStatus(QStringLiteral("octvb-write validation error: %1").arg(err), true);
        return false;
    }
    if (!requireLiveBus(QStringLiteral("octvb-write"), false)) return false;

    const core::S05IntelGen gen = currentGen();
    const core::S05ExecutionMode mode = currentMode();
    const int selectorIdx = octvbSelectorSpin_->value();
    const int cu = currentComputeUnit();

    const QString details = QStringLiteral(
        "Write %1 OCTVB row(s) to OC Mailbox (MSR 0x150)?\n"
        "Generation: %2 | Mode: %3 | Selector: %4 | CU%5")
                                .arg(static_cast<int>(rows.size()))
                                .arg(genToString(gen))
                                .arg(modeToString(mode))
                                .arg(selectorIdx)
                                .arg(cu);
    if (!r9ConfirmHardwareWrite(this,
                                QStringLiteral("Confirm OCTVB Hardware Write"),
                                details,
                                suppressDialogs_,
                                defaultConfirmWhenSuppressed_,
                                confirmHook_)) {
        setStatus(QStringLiteral("octvb-write cancelled by user (0 hardware writes issued)."), false);
        return false;
    }
    if (!requireLiveBus(QStringLiteral("octvb-write"))) return false;

    const int rc = core::s05WriteOctvb(*ctx_.transports.lowLevel, gen, selectorIdx, cu, coreIds, rows, mode);
    if (rc != 0) {
        setStatus(QStringLiteral("octvb-write failed: %1").arg(errnoSummary(rc)), true, rc);
        return false;
    }

    octvbEntries_ = rows;
    setStatus(QStringLiteral("octvb-write applied (%1 row(s), gen=%2, mode=%3).")
                  .arg(static_cast<int>(rows.size()))
                  .arg(genToString(gen))
                  .arg(modeToString(mode)),
              false);
    return true;
}

bool R9D09OctvbVfPanel::readBclkFromOcmb() {
    if (!requireLiveBus(QStringLiteral("Read BCLK (OCMB)"))) return false;
    double bclkMhz = 0.0;
    const int rc = core::s05ReadIntelBclkOcmb(*ctx_.transports.lowLevel, bclkMhz, currentMode());
    if (rc != 0) {
        setStatus(QStringLiteral("OCMB BCLK read failed: %1").arg(errnoSummary(rc)), true);
        return false;
    }
    if (bclkMhz >= 20.0 && bclkMhz <= 700.0) {
        boostBclkSpin_->setValue(bclkMhz);
        curveBclkSpin_->setValue(bclkMhz);
    }
    setStatus(QStringLiteral("OCMB BCLK read: %1 MHz.").arg(QString::number(bclkMhz, 'f', 3)), false);
    return true;
}

bool R9D09OctvbVfPanel::computeBoostPlanInternal(core::OctvbBoostPlan &planOut, QString &errorOut) {
    planOut = core::OctvbBoostPlan();
    errorOut.clear();

    std::vector<int> trlRatios;
    std::vector<int> perCoreRatios;
    std::vector<double> granular;
    if (!parseIntCsv(boostTrlEdit_->text(), 0, 255, trlRatios, errorOut)) return false;
    if (!parseIntCsv(boostPerCoreEdit_->text(), 0, 255, perCoreRatios, errorOut)) return false;
    if (!parseDoubleCsv(boostGranularEdit_->text(), -10000.0, 10000.0, granular, errorOut)) return false;

    core::OctvbBoostRequest req;
    req.kind = static_cast<core::OctvbBoostRequest::Kind>(boostKindCombo_->currentData().toInt());
    req.bclkMhz = boostBclkSpin_->value();
    req.targetMhz = boostTargetMhzSpin_->value();
    req.isRpl = boostRplCheck_->isChecked();
    req.computeUnit = currentComputeUnit();
    req.mode = currentMode();

    planOut = core::s05ComputeOctvbBoost(currentGen(), trlRatios, perCoreRatios, granular, req);
    lastBoostPlan_ = planOut;

    const QString msg = QString::fromStdString(planOut.dialogMessage);
    if (planOut.error != 0) {
        errorOut = msg.isEmpty()
                       ? errnoSummary(planOut.error)
                       : QStringLiteral("%1 (%2)").arg(msg, errnoSummary(planOut.error));
        boostSummaryLabel_->setText(QStringLiteral("Boost plan blocked: %1").arg(errorOut));
        return false;
    }

    octvbEntries_ = planOut.entries;
    populateOctvbTable(planOut.entries);
    boostSummaryLabel_->setText(
        QStringLiteral("Boost OK | BCLK=%1 MHz | New TRL=[%2] | New PerCore=[%3] | Rows=%4 | Dialog='%5'")
            .arg(QString::number(planOut.normalizedBclkMhz, 'f', 2))
            .arg(joinIntVector(planOut.newTrlRatios))
            .arg(joinIntVector(planOut.newPerCoreRatios))
            .arg(static_cast<int>(planOut.entries.size()))
            .arg(msg.isEmpty() ? QStringLiteral("(silent)") : msg));
    return true;
}

bool R9D09OctvbVfPanel::previewOctvbBoost() {
    core::OctvbBoostPlan plan;
    QString err;
    if (!computeBoostPlanInternal(plan, err)) {
        setStatus(QStringLiteral("octvb-boost preview: %1").arg(err), true);
        return false;
    }
    setStatus(QStringLiteral("octvb-boost preview computed (%1 row(s), read-only; no hardware written).")
                  .arg(static_cast<int>(plan.entries.size())),
              false);
    return true;
}

bool R9D09OctvbVfPanel::applyOctvbBoost() {
    core::OctvbBoostPlan plan;
    QString err;
    if (!computeBoostPlanInternal(plan, err)) {
        setStatus(QStringLiteral("octvb-boost apply aborted: %1").arg(err), true);
        return false;
    }
    if (plan.entries.empty()) {
        setStatus(QStringLiteral("octvb-boost produced 0 OCTVB rows; nothing to write."), true);
        return false;
    }
    std::vector<std::uint32_t> coreIds;
    if (!parseCoreIds(coreIds, err)) {
        setStatus(QStringLiteral("octvb-boost validation error: %1").arg(err), true);
        return false;
    }
    if (!requireLiveBus(QStringLiteral("octvb-boost"), false)) return false;

    const core::S05IntelGen gen = currentGen();
    const core::S05ExecutionMode mode = currentMode();
    const int selectorIdx = octvbSelectorSpin_->value();
    const int cu = currentComputeUnit();

    const QString details = QStringLiteral(
        "Apply OCTVB Boost plan (%1 row(s)) to live hardware?\n"
        "Generation: %2 | Mode: %3 | CU%4\n"
        "New TRL Ratios: [%5]")
                                .arg(static_cast<int>(plan.entries.size()))
                                .arg(genToString(gen))
                                .arg(modeToString(mode))
                                .arg(cu)
                                .arg(joinIntVector(plan.newTrlRatios));
    if (!r9ConfirmHardwareWrite(this,
                                QStringLiteral("Confirm OCTVB Boost Hardware Apply"),
                                details,
                                suppressDialogs_,
                                defaultConfirmWhenSuppressed_,
                                confirmHook_)) {
        setStatus(QStringLiteral("octvb-boost cancelled by user (0 hardware writes issued)."), false);
        return false;
    }
    if (!requireLiveBus(QStringLiteral("octvb-boost"))) return false;

    // Apply boosted turbo ratio limits to hardware (matching cli/r9_d09_cmd.cpp).
    core::R8LowLevelBus &bus = *ctx_.transports.lowLevel;
    if (gen == core::S05IntelGen::NovaLake) {
        std::vector<int> curRatios;
        std::vector<int> curCounts;
        const int getTrlRc = core::s05GetNvlOcTurboRatioLimits(bus, false, cu, curRatios, curCounts);
        if (getTrlRc != 0) {
            setStatus(QStringLiteral("octvb-boost NVL TRL read failed: %1").arg(errnoSummary(getTrlRc)), true);
            return false;
        }
        std::vector<int> paddedRatios = plan.newTrlRatios;
        while (paddedRatios.size() < 8u) {
            paddedRatios.push_back(paddedRatios.empty() ? 0 : paddedRatios.back());
        }
        bool hasLiveCounts = false;
        for (std::size_t i = 0; i < curCounts.size(); ++i) {
            if (curCounts[i] > 0) {
                hasLiveCounts = true;
                break;
            }
        }
        std::vector<int> paddedCounts = hasLiveCounts ? curCounts : std::vector<int>();
        paddedCounts.reserve(8u);
        for (std::size_t i = paddedCounts.size(); i < 8u; ++i) {
            paddedCounts.push_back(static_cast<int>(i + 1u));
        }
        const int setTrlRc = core::s05SetNvlOcTurboRatioLimits(bus, false, cu, paddedRatios, paddedCounts);
        if (setTrlRc != 0) {
            setStatus(QStringLiteral("octvb-boost NVL TRL write failed: %1").arg(errnoSummary(setTrlRc)), true);
            return false;
        }
    } else if (!plan.newTrlRatios.empty()) {
        const int w1adRc = bus.msrWrite(0u, kMsrTurboRatioLimit, packOctetRatios(plan.newTrlRatios));
        if (w1adRc != 0) {
            setStatus(QStringLiteral("octvb-boost MSR 0x1AD write failed: %1").arg(errnoSummary(w1adRc)), true);
            return false;
        }
    }

    if (!plan.newPerCoreRatios.empty()) {
        const int pcRc = core::s05WritePerCoreRatioLimits(
            bus, gen, cu, coreIds, plan.newPerCoreRatios, mode);
        if (pcRc != 0) {
            setStatus(QStringLiteral("octvb-boost per-core ratio write failed: %1").arg(errnoSummary(pcRc)), true);
            return false;
        }
    }

    const int rc = core::s05WriteOctvb(bus, gen, selectorIdx, cu, coreIds, plan.entries, mode);
    if (rc != 0) {
        setStatus(QStringLiteral("octvb-boost write failed: %1").arg(errnoSummary(rc)), true);
        return false;
    }

    setStatus(QStringLiteral("octvb-boost applied (TRL + %1 OCTVB row(s), gen=%2, mode=%3).")
                  .arg(static_cast<int>(plan.entries.size()))
                  .arg(genToString(gen))
                  .arg(modeToString(mode)),
              false);
    return true;
}

// ============================================================================
// 2. V/F Points (vf-read, vf-write)
// ============================================================================

bool R9D09OctvbVfPanel::readVfPoints() {
    if (!requireLiveBus(QStringLiteral("vf-read"))) return false;

    std::vector<std::uint32_t> coreIds;
    QString err;
    if (!parseCoreIds(coreIds, err)) {
        setStatus(QStringLiteral("vf-read error: %1").arg(err), true);
        return false;
    }

    core::R8LowLevelBus &bus = *ctx_.transports.lowLevel;
    core::S05HostInfo host;
    (void)core::s05DetectIntelHost(bus, host);

    const core::S05IntelGen selectedGen = currentGen();
    const core::S05IntelGen gen =
        (host.detected && host.isServerHedt && selectedGen == core::S05IntelGen::AdlRplRkl)
            ? host.detectedGen
            : selectedGen;
    const core::S05ExecutionMode mode = currentMode();
    const int domain = vfDomainCombo_->currentData().toInt();
    const int coreOrTile = vfCoreOrTileSpin_->value();
    const bool perCore = vfPerCoreCheck_->isChecked();

    std::vector<core::VfPointEntry> pts;
    core::VfPointsReadDiag diag;
    const int rc = core::s05ReadVfPoints(bus, gen, domain, coreOrTile,
                                         perCore, coreIds, pts, mode,
                                         core::OcmbLimits(), &diag);
    if (rc != 0) {
        setStatus(QStringLiteral("vf-read failed: %1").arg(errnoSummary(rc)), true, rc);
        return false;
    }

    vfPoints_ = pts;
    populateVfTable(vfPoints_);

    if (!diag.vfCurveSupported) {
        const QString stHex = QStringLiteral("0x") +
                              QString::number(static_cast<unsigned>(diag.stopOcmbStatus), 16)
                                  .rightJustified(2, QLatin1Char('0'));
        const QString stName = QString::fromLatin1(core::s05OcmbStatusName(diag.stopOcmbStatus));
        QString msg = QStringLiteral("vf-read unsupported on %1 (OCMB %2 %3, -ENOTSUP)")
                          .arg(host.detected ? QString::fromStdString(host.platformTag)
                                             : genToString(gen))
                          .arg(stHex, stName);
        if (diag.hasDomainTargetFallback) {
            msg += QStringLiteral(" | domain_target (OCMB 0x10): %1x @ %2 mV (%3, raw=%4)")
                       .arg(diag.domainTargetRatio)
                       .arg(diag.domainTargetVoltMv)
                       .arg(diag.domainTargetOverrideMode ? QStringLiteral("Override")
                                                          : QStringLiteral("Adaptive"))
                       .arg(formatHex32(diag.domainTargetRawLo32));
        }
        setStatus(msg, true, -ENOTSUP);
        return false;
    }

    setStatus(QStringLiteral("vf-read succeeded (%1 point(s), gen=%2, domain=%3, %4=%5).")
                  .arg(static_cast<int>(pts.size()))
                  .arg(genToString(gen))
                  .arg(domain)
                  .arg(perCore ? QStringLiteral("core") : QStringLiteral("tile"))
                  .arg(coreOrTile),
              false);
    return true;
}

bool R9D09OctvbVfPanel::writeVfPoint() {
    const core::S05IntelGen gen = currentGen();
    const core::S05ExecutionMode mode = currentMode();
    const int domain = vfDomainCombo_->currentData().toInt();
    const int coreOrTile = vfCoreOrTileSpin_->value();
    const bool perCore = vfPerCoreCheck_->isChecked();
    const int uiRowIndex = vfRowSpin_->value();
    const int offsetMv = vfOffsetSpin_->value();

    const int maxRow = (gen == core::S05IntelGen::NovaLake) ? 15 : 14;
    if (uiRowIndex < 0 || uiRowIndex > maxRow) {
        setStatus(QStringLiteral("vf-write validation error: UI row %1 out of range [0..%2] for %3.")
                      .arg(uiRowIndex)
                      .arg(maxRow)
                      .arg(genToString(gen)),
                  true);
        return false;
    }

    std::vector<std::uint32_t> coreIds;
    QString err;
    if (!parseCoreIds(coreIds, err)) {
        setStatus(QStringLiteral("vf-write validation error: %1").arg(err), true);
        return false;
    }

    std::uint32_t previewLo32 = 0;
    const int encRc = core::s05EncodeVfOffsetLo32(offsetMv, activeVfCodecVariant(), previewLo32);
    if (encRc != 0) {
        setStatus(QStringLiteral("vf-write offset validation error: %1").arg(errnoSummary(encRc)), true);
        return false;
    }

    if (!requireLiveBus(QStringLiteral("vf-write"), false)) return false;

    const int targetPt = (gen == core::S05IntelGen::NovaLake) ? uiRowIndex : (uiRowIndex + 1);
    const QString details = QStringLiteral(
        "Write V/F Point offset to OC Mailbox (MSR 0x150)?\n"
        "Generation: %1 | Mode: %2 | Domain: %3 | PerCore: %4 | Core/Tile: %5\n"
        "UI Row: %6 (Point %7) | Offset: %8 mV | Encoded lo32: %9")
                                .arg(genToString(gen))
                                .arg(modeToString(mode))
                                .arg(domain)
                                .arg(perCore ? QStringLiteral("true") : QStringLiteral("false"))
                                .arg(coreOrTile)
                                .arg(uiRowIndex)
                                .arg(targetPt)
                                .arg(offsetMv)
                                .arg(formatHex32(previewLo32));

    if (!r9ConfirmHardwareWrite(this,
                                QStringLiteral("Confirm V/F Point Hardware Write"),
                                details,
                                suppressDialogs_,
                                defaultConfirmWhenSuppressed_,
                                confirmHook_)) {
        setStatus(QStringLiteral("vf-write cancelled by user (0 hardware writes issued)."), false);
        return false;
    }
    if (!requireLiveBus(QStringLiteral("vf-write"))) return false;

    const int rc = core::s05WriteVfPointOffset(*ctx_.transports.lowLevel, gen, domain, coreOrTile,
                                               perCore, uiRowIndex, offsetMv, coreIds, mode);
    if (rc != 0) {
        setStatus(QStringLiteral("vf-write failed: %1").arg(errnoSummary(rc)), true, rc);
        return false;
    }

    // Refresh table readback if available
    std::vector<core::VfPointEntry> rb;
    if (core::s05ReadVfPoints(*ctx_.transports.lowLevel, gen, domain, coreOrTile,
                              perCore, coreIds, rb, mode) == 0 && !rb.empty()) {
        vfPoints_ = rb;
        populateVfTable(vfPoints_);
    }

    setStatus(QStringLiteral("vf-write applied (row=%1, pt=%2, offset=%3 mV, lo32=%4).")
                  .arg(uiRowIndex)
                  .arg(targetPt)
                  .arg(offsetMv)
                  .arg(formatHex32(previewLo32)),
              false);
    return true;
}

bool R9D09OctvbVfPanel::readVfTelemetry() {
    if (!requireLiveBus(QStringLiteral("vf-telemetry"))) return false;
    double freqMhz = 0.0;
    int voltMv = 0;
    bool usedMsr196 = false;
    // R8 Delta #3: vf_points_nvl always uses MSR 0x196 (nvlAdcEnabled = false).
    const int rc = core::s05ReadVfUpdateTelemetry(*ctx_.transports.lowLevel, currentGen(),
                                                  currentCpu(), false, 0,
                                                  freqMhz, voltMv, usedMsr196);
    if (rc != 0) {
        setStatus(QStringLiteral("Live V/F telemetry read failed: %1").arg(errnoSummary(rc)), true);
        return false;
    }
    vfTelemetryLabel_->setText(
        QStringLiteral("Live V/F telemetry (CPU %1): %2 MHz / %3 mV (source=%4)")
            .arg(currentCpu())
            .arg(QString::number(freqMhz, 'f', 2))
            .arg(voltMv)
            .arg(usedMsr196 ? QStringLiteral("MSR 0x196") : QStringLiteral("MSR 0x198")));
    setStatus(QStringLiteral("Live V/F telemetry updated."), false);
    return true;
}

// ============================================================================
// 3. Target DieSense (diesense-propose)
// ============================================================================

bool R9D09OctvbVfPanel::readAcDcLoadline() {
    if (!requireLiveBus(QStringLiteral("Read AC/DC LL"))) return false;
    double acMohm = 0.0;
    double dcMohm = 0.0;
    const int rc = core::s05ReadAcDcLoadlineMohm(*ctx_.transports.lowLevel, acMohm, dcMohm);
    if (rc != 0) {
        setStatus(QStringLiteral("PCode AC/DC loadline read failed: %1").arg(errnoSummary(rc)), true);
        return false;
    }
    dieSenseAcLlSpin_->setValue(acMohm);
    dieSenseDcLlSpin_->setValue(dcMohm);
    setStatus(QStringLiteral("PCode AC/DC LL read: AC=%1 mOhm, DC=%2 mOhm.")
                  .arg(QString::number(acMohm, 'f', 4))
                  .arg(QString::number(dcMohm, 'f', 4)),
              false);
    return true;
}

bool R9D09OctvbVfPanel::computeDieSenseProposal() {
    if (ctx_.transports.hasLowLevel() && !requireLiveBus(QStringLiteral("diesense-propose"))) {
        return false;
    }
    if (vfPoints_.empty()) {
        setStatus(QStringLiteral("diesense-propose requires V/F points (run Read V/F Points or Load Capture JSON first)."),
                  true);
        return false;
    }

    const int llcLevel = dieSenseLlcSpin_->value();
    const double acLl = dieSenseAcLlSpin_->value();
    const double dcLl = dieSenseDcLlSpin_->value();
    const int selectedRow = dieSenseRowSpin_->value();
    const int targetMv = dieSenseTargetMvSpin_->value();

    std::vector<core::DieSenseProposalRow> proposal;
    core::DieSenseModelParams model;
    if (ctx_.transports.hasLowLevel()) {
        core::R8LowLevelBus &bus = *ctx_.transports.lowLevel;
        if (currentGen() == core::S05IntelGen::NovaLake) {
            std::vector<int> liveRatios;
            std::vector<int> liveCounts;
            if (core::s05GetNvlOcTurboRatioLimits(bus, false, currentComputeUnit(),
                                                  liveRatios, liveCounts) == 0) {
                for (std::size_t i = 0; i < liveRatios.size(); ++i) {
                    if (liveRatios[i] > 0) {
                        model.trlRatios = liveRatios;
                        break;
                    }
                }
            }
        } else {
            std::uint64_t raw1ad = 0u;
            if (bus.msrRead(0u, kMsrTurboRatioLimit, raw1ad) == 0 && raw1ad != 0u) {
                model.trlRatios.reserve(8u);
                for (std::size_t i = 0; i < 8u; ++i) {
                    model.trlRatios.push_back(static_cast<int>((raw1ad >> (i * 8u)) & 0xffu));
                }
            }
        }
    }
    const int rc = core::s05ComputeDieSenseProposal(vfPoints_, llcLevel, acLl, dcLl,
                                                    selectedRow, targetMv, proposal, &model);
    if (rc != 0) {
        setStatus(QStringLiteral("diesense-propose failed: %1").arg(errnoSummary(rc)), true);
        return false;
    }

    dieSenseProposal_ = proposal;
    populateDieSenseUi(dieSenseProposal_);
    setStatus(QStringLiteral("diesense-propose computed (%1 point(s), LLC=%2, anchor row=%3, target=%4 mV).")
                  .arg(static_cast<int>(proposal.size()))
                  .arg(llcLevel)
                  .arg(selectedRow)
                  .arg(targetMv),
              false);
    return true;
}

// ============================================================================
// 4. V/F Curve Sweep & Live Trace (vf-curve, vf-trace)
// ============================================================================

bool R9D09OctvbVfPanel::runVfCurveSweep() {
    std::vector<int> ratios;
    std::vector<int> cores;
    QString err;
    if (!parseIntCsv(curveRatiosEdit_->text(), 1, 120, ratios, err) || ratios.empty()) {
        setStatus(QStringLiteral("vf-curve ratio validation error: %1")
                      .arg(err.isEmpty() ? QStringLiteral("At least one sweep ratio is required") : err),
                  true);
        return false;
    }
    const bool perCore = curvePerCoreCheck_->isChecked();
    if (perCore) {
        if (!parseIntCsv(curveCoresEdit_->text(), 0, 255, cores, err) || cores.empty()) {
            setStatus(QStringLiteral("vf-curve core ID validation error: %1")
                          .arg(err.isEmpty() ? QStringLiteral("At least one core ID is required") : err),
                      true);
            return false;
        }
    }

    if (!requireLiveBus(QStringLiteral("vf-curve"), false)) return false;

    const core::S05IntelGen gen = currentGen();
    const core::S05ExecutionMode mode = currentMode();
    const QString details = QStringLiteral(
        "Run live V/F Curve Sweep (writes MSR 0x199/0x620/OCMB and restores turbo limits)?\n"
        "Generation: %1 | Mode: %2 | PerCore: %3 | Ratios: [%4]")
                                .arg(genToString(gen))
                                .arg(modeToString(mode))
                                .arg(perCore ? QStringLiteral("true") : QStringLiteral("false"))
                                .arg(joinIntVector(ratios));
    if (!r9ConfirmHardwareWrite(this,
                                QStringLiteral("Confirm V/F Curve Sweep"),
                                details,
                                suppressDialogs_,
                                defaultConfirmWhenSuppressed_,
                                confirmHook_)) {
        setStatus(QStringLiteral("vf-curve sweep cancelled by user (0 hardware writes issued)."), false);
        return false;
    }
    if (!requireLiveBus(QStringLiteral("vf-curve"))) {
        lastSweepResult_ = core::VfCurveSweepResult();
        lastSweepResult_.error = lastErrorCode_;
        return false;
    }

    core::VfCurveSweepConfig cfg;
    cfg.gen = gen;
    cfg.perCoreMode = perCore;
    cfg.includeRing = curveRingCheck_->isChecked();
    cfg.includeAtom = curveAtomCheck_->isChecked();
    cfg.bclkMhz = curveBclkSpin_->value();
    cfg.sweepRatios = ratios;
    cfg.coreIds = cores;
    cfg.mode = mode;

    sweepCancelled_.store(false);
    lastSweepResult_ = core::s05RunVfCurveSweep(*ctx_.transports.lowLevel, cfg, &sweepCancelled_);
    populateCurveTableAndPlot();

    if (lastSweepResult_.error != 0) {
        setStatus(QStringLiteral("vf-curve sweep ended with %1 (turboRestored=%2).")
                      .arg(errnoSummary(lastSweepResult_.error))
                      .arg(lastSweepResult_.turboLimitsRestored ? QStringLiteral("true") : QStringLiteral("false")),
                  true,
                  lastSweepResult_.error);
        return false;
    }

    const int totalSamples = static_cast<int>(lastSweepResult_.bigSamples.size() +
                                              lastSweepResult_.ringSamples.size() +
                                              lastSweepResult_.atomSamples.size() +
                                              lastSweepResult_.perCoreSamples.size());
    setStatus(QStringLiteral("vf-curve sweep complete (%1 sample(s), turboRestored=%2, csv=%3).")
                  .arg(totalSamples)
                  .arg(lastSweepResult_.turboLimitsRestored ? QStringLiteral("true") : QStringLiteral("false"))
                  .arg(lastSweepResult_.csvFilename.empty()
                           ? QStringLiteral("(discarded)")
                           : QString::fromStdString(lastSweepResult_.csvFilename)),
              false);
    return true;
}

void R9D09OctvbVfPanel::cancelVfCurveSweep() {
    sweepCancelled_.store(true);
    setStatus(QStringLiteral("vf-curve cancellation requested."), false);
}

bool R9D09OctvbVfPanel::pollVfTraceOnce() {
    if (!requireLiveBus(QStringLiteral("vf-trace"))) return false;

    const core::S05IntelGen gen = currentGen();
    const core::S05ExecutionMode mode = currentMode();
    const unsigned cpu = currentCpu();
    const double bclk = curveBclkSpin_->value();
    const bool configChanged = !traceSession_ || !traceSession_->isRunning() ||
                               traceSessionGen_ != gen ||
                               traceSessionMode_ != mode ||
                               traceSessionCpu_ != cpu ||
                               std::fabs(traceSessionBclk_ - bclk) > 1e-6;
    if (configChanged) {
        if (traceSession_) {
            traceSession_->shutdown();
        }
        traceSession_.reset(new core::S05VfTraceSession(gen, cpu, bclk, mode));
        traceSession_->setCanStart(true);
        traceSessionGen_ = gen;
        traceSessionMode_ = mode;
        traceSessionCpu_ = cpu;
        traceSessionBclk_ = bclk;
    }

    core::VfCurveSample sample;
    const int rc = traceSession_->step(*ctx_.transports.lowLevel, sample);
    if (rc != 0) {
        if (rc == -ENODEV) {
            stopLiveTrace();
        }
        setStatus(QStringLiteral("vf-trace poll failed: %1").arg(errnoSummary(rc)), true, rc);
        return false;
    }

    if (traceSamples_.size() >= kMaxTraceHistorySamples) {
        traceSamples_.erase(traceSamples_.begin());
    }
    traceSamples_.push_back(sample);
    populateTraceTableAndPlot();
    setStatus(QStringLiteral("vf-trace sample #%1: CPU %2 -> %3 MHz / %4 mV.")
                  .arg(static_cast<int>(traceSamples_.size()))
                  .arg(sample.coreIndex)
                  .arg(sample.freqMhz)
                  .arg(sample.voltMv),
              false);
    return true;
}

void R9D09OctvbVfPanel::startLiveTrace() {
    if (!requireLiveBus(QStringLiteral("vf-trace live start"))) return;

    const core::S05IntelGen gen = currentGen();
    const core::S05ExecutionMode mode = currentMode();
    const unsigned cpu = currentCpu();
    const double bclk = curveBclkSpin_->value();
    if (traceSession_) {
        traceSession_->shutdown();
    }
    traceSession_.reset(new core::S05VfTraceSession(gen, cpu, bclk, mode));
    traceSession_->setCanStart(true);
    traceSessionGen_ = gen;
    traceSessionMode_ = mode;
    traceSessionCpu_ = cpu;
    traceSessionBclk_ = bclk;
    traceTimer_->start(traceIntervalSpin_->value());
    if (traceToggleBtn_) {
        traceToggleBtn_->setText(QStringLiteral("Stop Live Trace"));
    }
    setStatus(QStringLiteral("Live V/F trace started (interval=%1 ms).").arg(traceIntervalSpin_->value()),
              false);
}

void R9D09OctvbVfPanel::stopLiveTrace() {
    if (traceTimer_ && traceTimer_->isActive()) {
        traceTimer_->stop();
    }
    if (traceSession_) {
        traceSession_->shutdown();
        traceSession_.reset();
    }
    if (traceToggleBtn_) {
        traceToggleBtn_->setText(QStringLiteral("Start Live Trace"));
    }
}

void R9D09OctvbVfPanel::clearTrace() {
    traceSamples_.clear();
    populateTraceTableAndPlot();
    setStatus(QStringLiteral("V/F trace history cleared."), false);
}

// ============================================================================
// 5. OC Gate & Launch/Telemetry Probe (oc-gate)
// ============================================================================

bool R9D09OctvbVfPanel::readOcGate() {
    if (!requireLiveBus(QStringLiteral("oc-gate"))) {
        if (lastErrorCode_ == -ENODEV) {
            lastOcGate_ = core::OcGateStatus();
        }
        return false;
    }

    core::R8LowLevelBus &bus = *ctx_.transports.lowLevel;
    core::S05HostInfo host;
    (void)core::s05DetectIntelHost(bus, host);

    const core::S05ExecutionMode mode = currentMode();
    const bool hasExplicitCapid = !readCapidPciCheck_->isChecked();
    std::uint32_t capid0B = 0u;
    if (hasExplicitCapid) {
        if (!parseUInt32Token(capidEdit_->text(), capid0B)) {
            setStatus(QStringLiteral("oc-gate invalid manual CAPID0_B value: '%1'")
                          .arg(capidEdit_->text()),
                      true);
            return false;
        }
    }

    int pciErr = 0;
    lastOcGate_ = core::s05ReadOcGateAuto(bus, hasExplicitCapid, capid0B, mode,
                                          core::OcmbLimits(), &capid0B, &pciErr);
    if (pciErr != 0) {
        setStatus(QStringLiteral("oc-gate PCI 0:0.0+0xE8 read failed: %1").arg(errnoSummary(pciErr)),
                  true, pciErr);
        return false;
    }
    if (!hasExplicitCapid && lastOcGate_.capid0bValid) {
        capidEdit_->setText(formatHex32(capid0B));
    }

    bool octvbSupported = false;
    const bool haveOctvbSupport = (core::s05ReadOctvbSupport(bus, octvbSupported) == 0);
    populateOcGateUi(lastOcGate_, haveOctvbSupport, octvbSupported, capid0B,
                     lastOcGate_.capid0bValid);

    if (lastOcGate_.ok) {
        if (lastOcGate_.ocEnableSource == "ocmb_0x01") {
            setStatus(QStringLiteral("oc-gate OK (platform=%1, source=OCMB 0x01 (%2), OC_BINS=%3, OC Lock=false, OC Enable=true, OptIn=%4).")
                          .arg(QString::fromStdString(host.platformTag))
                          .arg(formatHex32(lastOcGate_.ocmbCapsRaw))
                          .arg(static_cast<int>(lastOcGate_.ocBins))
                          .arg(lastOcGate_.ocOptIn ? QStringLiteral("true") : QStringLiteral("false")),
                      false);
        } else if (lastOcGate_.ocEnableSource == "msr_194_bins") {
            setStatus(QStringLiteral("oc-gate OK (platform=%1, source=MSR 0x194 OC_BINS=%2, OC Lock=false, OC Enable=true, OptIn=%3).")
                          .arg(QString::fromStdString(host.platformTag))
                          .arg(static_cast<int>(lastOcGate_.ocBins))
                          .arg(lastOcGate_.ocOptIn ? QStringLiteral("true") : QStringLiteral("false")),
                      false);
        } else {
            setStatus(QStringLiteral("oc-gate OK (CAPID0_B=%1, OC Lock=false, OC Enable=true, OptIn=%2).")
                          .arg(formatHex32(capid0B))
                          .arg(lastOcGate_.ocOptIn ? QStringLiteral("true") : QStringLiteral("false")),
                      false);
        }
    } else {
        setStatus(QStringLiteral("oc-gate BLOCKED: %1")
                      .arg(QString::fromStdString(lastOcGate_.warningText).trimmed()),
                  true);
    }
    return true;
}

// ============================================================================
// UI Population & Plotting Helpers
// ============================================================================

void R9D09OctvbVfPanel::populateOctvbTable(const std::vector<core::OctvbEntry> &entries) {
    if (!octvbTable_) return;
    octvbTable_->setRowCount(static_cast<int>(entries.size()));
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const int r = static_cast<int>(i);
        const core::OctvbEntry &e = entries[i];
        octvbTable_->setItem(r, 0, makeEditableItem(QString::number(e.index)));
        octvbTable_->setItem(r, 1, makeEditableItem(QString::number(e.ratio)));
        octvbTable_->setItem(r, 2, makeEditableItem(QString::number(e.tempA)));
        octvbTable_->setItem(r, 3, makeEditableItem(QString::number(e.binsA)));
        octvbTable_->setItem(r, 4, makeEditableItem(QString::number(e.tempB)));
        octvbTable_->setItem(r, 5, makeEditableItem(QString::number(e.binsB)));
        octvbTable_->setItem(r, 6, makeEditableItem(QString::number(e.computeUnit)));
    }
}

void R9D09OctvbVfPanel::populateVfTable(const std::vector<core::VfPointEntry> &points) {
    if (!vfTable_) return;
    vfTable_->setRowCount(static_cast<int>(points.size()));
    for (std::size_t i = 0; i < points.size(); ++i) {
        const int r = static_cast<int>(i);
        const core::VfPointEntry &p = points[i];
        vfTable_->setItem(r, 0, makeReadOnlyItem(QString::number(r)));
        vfTable_->setItem(r, 1, makeReadOnlyItem(QString::number(p.pointIndex)));
        vfTable_->setItem(r, 2, makeReadOnlyItem(QString::number(p.ratio)));
        vfTable_->setItem(r, 3, makeReadOnlyItem(QString::number(p.offsetMv)));
        vfTable_->setItem(r, 4, makeReadOnlyItem(formatHex32(p.rawLo32)));
    }
    if (!points.empty() && dieSenseRowSpin_) {
        const int maxIdx = static_cast<int>(points.size()) - 1;
        if (dieSenseRowSpin_->value() > maxIdx) {
            dieSenseRowSpin_->setValue(maxIdx);
        }
    }
}

void R9D09OctvbVfPanel::populateDieSenseUi(const std::vector<core::DieSenseProposalRow> &rows) {
    if (dieSenseTable_) {
        dieSenseTable_->setRowCount(static_cast<int>(rows.size()));
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const int r = static_cast<int>(i);
            const core::DieSenseProposalRow &row = rows[i];
            dieSenseTable_->setItem(r, 0, makeReadOnlyItem(QString::number(row.pointIndex)));
            dieSenseTable_->setItem(r, 1, makeReadOnlyItem(QString::number(row.ratio)));
            dieSenseTable_->setItem(r, 2, makeReadOnlyItem(QString::number(row.loadCurrentA, 'f', 2)));
            dieSenseTable_->setItem(r, 3, makeReadOnlyItem(QString::number(row.targetDieSenseMv)));
            dieSenseTable_->setItem(r, 4, makeReadOnlyItem(QString::number(row.proposedOffsetMv)));
        }
    }
    if (dieSenseText_) {
        dieSenseText_->setPlainText(QString::fromStdString(core::s05FormatProposedVfTable(rows)));
    }
}

void R9D09OctvbVfPanel::populateCurveTableAndPlot() {
    if (curveTable_) {
        const int total = static_cast<int>(lastSweepResult_.bigSamples.size() +
                                           lastSweepResult_.ringSamples.size() +
                                           lastSweepResult_.atomSamples.size() +
                                           lastSweepResult_.perCoreSamples.size());
        curveTable_->setRowCount(total);
        int row = 0;
        auto appendBatch = [&](const QString &label,
                               const std::vector<core::VfCurveSample> &batch,
                               bool useCoreLabel) {
            for (std::size_t i = 0; i < batch.size(); ++i) {
                const core::VfCurveSample &s = batch[i];
                const QString tag = useCoreLabel
                                        ? QStringLiteral("Core %1").arg(s.coreIndex)
                                        : label;
                curveTable_->setItem(row, 0, makeReadOnlyItem(tag));
                curveTable_->setItem(row, 1, makeReadOnlyItem(QString::number(s.ratio)));
                curveTable_->setItem(row, 2, makeReadOnlyItem(QString::number(s.freqMhz)));
                curveTable_->setItem(row, 3, makeReadOnlyItem(QString::number(s.voltMv)));
                ++row;
            }
        };
        appendBatch(QStringLiteral("Big"), lastSweepResult_.bigSamples, false);
        appendBatch(QStringLiteral("Ring"), lastSweepResult_.ringSamples, false);
        appendBatch(QStringLiteral("Atom"), lastSweepResult_.atomSamples, false);
        appendBatch(QStringLiteral("Core"), lastSweepResult_.perCoreSamples, true);
    }

    if (curveMetaLabel_) {
        curveMetaLabel_->setText(
            QStringLiteral("Big=%1, Ring=%2, Atom=%3, PerCore=%4 | turboRestored=%5 | CSV=%6")
                .arg(static_cast<int>(lastSweepResult_.bigSamples.size()))
                .arg(static_cast<int>(lastSweepResult_.ringSamples.size()))
                .arg(static_cast<int>(lastSweepResult_.atomSamples.size()))
                .arg(static_cast<int>(lastSweepResult_.perCoreSamples.size()))
                .arg(lastSweepResult_.turboLimitsRestored ? QStringLiteral("true") : QStringLiteral("false"))
                .arg(lastSweepResult_.csvFilename.empty()
                         ? QStringLiteral("(none)")
                         : QString::fromStdString(lastSweepResult_.csvFilename)));
    }
    updateCurvePlot();
}

void R9D09OctvbVfPanel::populateTraceTableAndPlot() {
    if (traceTable_) {
        traceTable_->setRowCount(static_cast<int>(traceSamples_.size()));
        for (std::size_t i = 0; i < traceSamples_.size(); ++i) {
            const int r = static_cast<int>(i);
            const core::VfCurveSample &s = traceSamples_[i];
            traceTable_->setItem(r, 0, makeReadOnlyItem(QString::number(r + 1)));
            traceTable_->setItem(r, 1, makeReadOnlyItem(QString::number(s.coreIndex)));
            traceTable_->setItem(r, 2, makeReadOnlyItem(QString::number(s.ratio)));
            traceTable_->setItem(r, 3, makeReadOnlyItem(QString::number(s.freqMhz)));
            traceTable_->setItem(r, 4, makeReadOnlyItem(QString::number(s.voltMv)));
        }
    }
    updateCurvePlot();
}

void R9D09OctvbVfPanel::updateCurvePlot() {
    if (!vfCurvePlot_) return;
    QVector<R9SimpleCurveWidget::Series> allSeries;

    auto pushSeries = [&](const QString &name,
                          const QColor &color,
                          const std::vector<core::VfCurveSample> &samples) {
        if (samples.empty()) return;
        QVector<QPointF> pts;
        pts.reserve(static_cast<int>(samples.size()));
        for (std::size_t i = 0; i < samples.size(); ++i) {
            pts.push_back(QPointF(static_cast<double>(samples[i].freqMhz),
                                  static_cast<double>(samples[i].voltMv)));
        }
        allSeries.push_back(R9SimpleCurveWidget::Series(name, color, pts, true));
    };

    pushSeries(QStringLiteral("Big / P-Core"), QColor(0x4f, 0xc3, 0xf7), lastSweepResult_.bigSamples);
    pushSeries(QStringLiteral("Ring / Uncore"), QColor(0xff, 0xb7, 0x4d), lastSweepResult_.ringSamples);
    pushSeries(QStringLiteral("Atom / E-Core"), QColor(0x81, 0xc7, 0x84), lastSweepResult_.atomSamples);
    pushSeries(QStringLiteral("Per-Core"), QColor(0xba, 0x68, 0xc8), lastSweepResult_.perCoreSamples);
    pushSeries(QStringLiteral("Live Trace"), QColor(0xef, 0x53, 0x50), traceSamples_);

    vfCurvePlot_->setSeries(allSeries);
}

void R9D09OctvbVfPanel::populateOcGateUi(const core::OcGateStatus &gate,
                                         bool haveOctvbSupport,
                                         bool octvbSupported,
                                         std::uint32_t capid0B,
                                         bool haveCapid) {
    ocGateStatusLabel_->setText(
        gate.ok ? QStringLiteral("Gate: OK")
                : QStringLiteral("Gate: BLOCKED (%1)")
                      .arg(QString::fromStdString(gate.warningText).trimmed()));
    ocLockLabel_->setText(QStringLiteral("OC Lock: %1")
                              .arg(gate.ocLock ? QStringLiteral("true") : QStringLiteral("false")));
    ocEnableLabel_->setText(QStringLiteral("OC Enable: %1")
                                .arg(gate.ocEnable ? QStringLiteral("true") : QStringLiteral("false")));
    ocOptInLabel_->setText(QStringLiteral("OC OptIn: %1")
                               .arg(gate.ocOptIn ? QStringLiteral("true") : QStringLiteral("false")));
    octvbSupportLabel_->setText(
        QStringLiteral("OCTVB Support: %1")
            .arg(haveOctvbSupport
                     ? (octvbSupported ? QStringLiteral("supported") : QStringLiteral("unsupported"))
                     : QStringLiteral("unavailable")));

    const core::S05IntelGen gen = currentGen();
    const core::S05ExecutionMode mode = currentMode();
    const core::S05LaunchDecision octvbLaunch =
        core::s05EvaluateOctvbLaunch(gen, octvbSupported, true);
    const core::S05LaunchDecision vfLaunch =
        core::s05EvaluateVfPointsLaunch(gen, gate, true, true, 0u, false, false, true, mode);
    const core::S05LaunchDecision curveLaunch =
        core::s05EvaluateVfCurveLaunch(false, gen, gate, 0u, false, false, mode);

    struct MetricRow {
        QString metric;
        QString value;
        QString detail;
    };
    QVector<MetricRow> rows;
    rows.push_back(MetricRow{QStringLiteral("CAPID0_B"),
                             (haveCapid && gate.capid0bValid) ? formatHex32(capid0B)
                                                              : QStringLiteral("N/A (non-client host)"),
                             gate.capid0bValid
                                 ? QStringLiteral("PCI 0:0.0+0xE8 bit 29 = OC Enable")
                                 : QStringLiteral("Skipped on server/HEDT host without client host bridge")});
    rows.push_back(MetricRow{QStringLiteral("OC Gate OK"),
                             gate.ok ? QStringLiteral("true") : QStringLiteral("false"),
                             QString::fromStdString(gate.warningText).trimmed()});
    rows.push_back(MetricRow{QStringLiteral("OC Lock (MSR 0x194[20])"),
                             gate.ocLock ? QStringLiteral("true") : QStringLiteral("false"),
                             QStringLiteral("Must be false for live OC writes (OC_BINS=%1)")
                                 .arg(static_cast<int>(gate.ocBins))});
    const QString enableDetail =
        (gate.ocEnableSource == "ocmb_0x01")
            ? QStringLiteral("source=OCMB 0x01 (%1), OC_BINS=%2")
                  .arg(formatHex32(gate.ocmbCapsRaw))
                  .arg(static_cast<int>(gate.ocBins))
            : ((gate.ocEnableSource == "msr_194_bins")
                   ? QStringLiteral("source=MSR 0x194 OC_BINS=%1").arg(static_cast<int>(gate.ocBins))
                   : QStringLiteral("source=CAPID0_B[29], OC_BINS=%1").arg(static_cast<int>(gate.ocBins)));
    rows.push_back(MetricRow{QStringLiteral("OC Enable"),
                             gate.ocEnable ? QStringLiteral("true") : QStringLiteral("false"),
                             enableDetail});
    rows.push_back(MetricRow{QStringLiteral("OCMB 0x01 Caps"),
                             formatHex32(gate.ocmbCapsRaw),
                             QStringLiteral("source=%1, OC_BINS=%2")
                                 .arg(QString::fromStdString(gate.ocEnableSource))
                                 .arg(static_cast<int>(gate.ocBins))});
    rows.push_back(MetricRow{QStringLiteral("OC OptIn (MSR 0x195)"),
                             gate.ocOptIn ? QStringLiteral("true") : QStringLiteral("false"),
                             mode == core::S05ExecutionMode::SafeHardwareWrite
                                 ? QStringLiteral("Checked in SafeHardwareWrite")
                                 : QStringLiteral("Hardcoded true in FaithfulElfReplay")});
    rows.push_back(MetricRow{QStringLiteral("OCTVB Launch Window"),
                             QString::fromStdString(octvbLaunch.opened ? octvbLaunch.primaryWindow : "blocked"),
                             octvbLaunch.octvbSupportChecked
                                 ? QStringLiteral("Checked octvb_support()")
                                 : QStringLiteral("R8 NVL unconditional launch bypass")});
    rows.push_back(MetricRow{QStringLiteral("V/F Points Launch Window"),
                             QString::fromStdString(vfLaunch.opened ? vfLaunch.primaryWindow : "blocked"),
                             QStringLiteral("usesNvlAdc=%1, slotDispatch=%2")
                                 .arg(vfLaunch.usesNvlAdc ? QStringLiteral("true") : QStringLiteral("false"))
                                 .arg(vfLaunch.slotDispatchCount)});
    rows.push_back(MetricRow{QStringLiteral("V/F Curve Launch Window"),
                             QString::fromStdString(curveLaunch.opened ? curveLaunch.primaryWindow : "blocked"),
                             QString::fromStdString(curveLaunch.dialogMessage)});

    ocGateTable_->setRowCount(rows.size());
    for (int i = 0; i < rows.size(); ++i) {
        ocGateTable_->setItem(i, 0, makeReadOnlyItem(rows[i].metric));
        ocGateTable_->setItem(i, 1, makeReadOnlyItem(rows[i].value));
        ocGateTable_->setItem(i, 2, makeReadOnlyItem(rows[i].detail));
    }
}

void R9D09OctvbVfPanel::populateCaptureTable(const core::BoardPanelResult &res) {
    if (!captureTable_) return;
    captureTable_->setRowCount(static_cast<int>(res.fields.size()));
    for (std::size_t i = 0; i < res.fields.size(); ++i) {
        const int r = static_cast<int>(i);
        const core::BoardPanelField &f = res.fields[i];
        captureTable_->setItem(r, 0, makeReadOnlyItem(QString::fromStdString(f.control)));
        captureTable_->setItem(r, 1, makeReadOnlyItem(QString::fromStdString(f.label)));
        captureTable_->setItem(r, 2, makeReadOnlyItem(QString::fromStdString(f.raw)));
        captureTable_->setItem(r, 3, makeReadOnlyItem(QString::fromStdString(f.display)));
    }
}

// ============================================================================
// Offline Capture JSON Load & Export (All 11 S05 Actions + Workbench Snapshot)
// ============================================================================

bool R9D09OctvbVfPanel::loadCaptureJson(const QString &jsonText) {
    const QByteArray utf8 = jsonText.toUtf8();
    if (utf8.isEmpty() || static_cast<std::size_t>(utf8.size()) > 4u * 1024u * 1024u) {
        setStatus(QStringLiteral("Offline capture JSON is empty or exceeds 4 MiB limit."), true);
        return false;
    }

    QJsonParseError parseErr;
    const QJsonDocument doc = QJsonDocument::fromJson(utf8, &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        setStatus(QStringLiteral("Invalid capture JSON: %1").arg(parseErr.errorString()), true);
        return false;
    }
    const QJsonObject rootObj = doc.object();

    // Format 1: D09 Workbench Snapshot JSON round-trip
    if (rootObj.value(QStringLiteral("format")).toString() ==
        QStringLiteral("octool.r9.d09.octvb_vf.v1")) {
        return loadWorkbenchSnapshotObject(rootObj);
    }

    // Format 2: Standard S05 BoardPanelCapture envelope (all 11 r84S05Actions)
    if (rootObj.contains(QStringLiteral("action")) && rootObj.contains(QStringLiteral("inputs"))) {
        const std::string stdJson(utf8.constData(), static_cast<std::size_t>(utf8.size()));
        core::BoardPanelResult res;
        try {
            const core::capture_json::Json parsed =
                core::capture_json::Parser(stdJson, core::BoardPanelCaptureMaxBytes).parse();
            if (parsed.has("schema")) {
                core::capture_json::check(core::capture_json::uint(parsed.at("schema"), 1u) == 1u,
                                          "Unsupported capture schema version");
            }
            const core::capture_json::Json &boardNode = parsed.at("board");
            const core::capture_json::Json &actionNode = parsed.at("action");
            const core::capture_json::Json &inputsNode = parsed.at("inputs");
            core::capture_json::check(boardNode.kind == core::capture_json::Json::String &&
                                          actionNode.kind == core::capture_json::Json::String &&
                                          inputsNode.kind == core::capture_json::Json::Object,
                                      "Capture requires string board/action and object inputs");

            res.board = boardNode.text;
            res.action = actionNode.text;
            if (parsed.has("pci_vendor")) {
                const core::capture_json::Json &pv = parsed.at("pci_vendor");
                if (pv.kind == core::capture_json::Json::String) {
                    const std::uint64_t w = core::capture_json::word(pv);
                    core::capture_json::check(w <= 0xffffu, "pci_vendor out of 16-bit range");
                    res.pciVendor = static_cast<std::uint16_t>(w);
                } else {
                    res.pciVendor = static_cast<std::uint16_t>(core::capture_json::uint(pv, 0xffffu));
                }
            } else {
                res.pciVendor = 0x8086u;
            }

            const core::PanelAction *act =
                core::findPanelActionInTable(core::r84S05Actions(), res.board, res.action);
            core::capture_json::check(act != nullptr && act->decode != nullptr,
                                      "Unknown Domain D09 (S05) board/action capture");
            act->decode(inputsNode, res, nullptr);
        } catch (const std::invalid_argument &ex) {
            res.error = -EINVAL;
            res.detail = ex.what();
        }

        lastCaptureResult_ = res;
        populateCaptureTable(res);

        if (res.error != 0) {
            setStatus(QStringLiteral("Offline S05 capture rejected (%1): %2")
                          .arg(errnoSummary(res.error))
                          .arg(QString::fromStdString(res.detail)),
                      true);
            return false;
        }

        hydrateFromBoardCapture(res, rootObj.value(QStringLiteral("inputs")).toObject());
        setStatus(QStringLiteral("Offline S05 capture loaded (%1 / %2 -> %3 field(s)).")
                      .arg(QString::fromStdString(res.board))
                      .arg(QString::fromStdString(res.action))
                      .arg(static_cast<int>(res.fields.size())),
                  false);
        return true;
    }

    setStatus(QStringLiteral("Unrecognized JSON format (expected S05 board capture or D09 workbench snapshot)."),
              true);
    return false;
}

void R9D09OctvbVfPanel::hydrateFromBoardCapture(const core::BoardPanelResult &res,
                                                const QJsonObject &inputsObj) {
    const QString action = QString::fromStdString(res.action);

    // Sync execution mode if present in inputs
    core::S05ExecutionMode parsedMode = currentMode();
    if (stringToMode(inputsObj.value(QStringLiteral("mode")).toString(), parsedMode)) {
        setComboByIntData(modeCombo_, static_cast<int>(parsedMode));
    }

    // 1. OCTVB captures
    if (action.startsWith(QStringLiteral("s05-octvb"))) {
        if (action == QStringLiteral("s05-octvb-cml-apply")) {
            setComboByIntData(genCombo_, static_cast<int>(core::S05IntelGen::LegacyCml));
        } else if (action == QStringLiteral("s05-octvb3-apply")) {
            setComboByIntData(genCombo_, static_cast<int>(core::S05IntelGen::AdlRplRkl));
        } else if (action == QStringLiteral("s05-octvb4-apply")) {
            setComboByIntData(genCombo_, static_cast<int>(core::S05IntelGen::ArrowLake));
        } else if (action == QStringLiteral("s05-octvb5-apply")) {
            setComboByIntData(genCombo_, static_cast<int>(core::S05IntelGen::NovaLake));
        }

        std::vector<core::OctvbEntry> hydrated;
        const QJsonArray rowsArr = inputsObj.value(QStringLiteral("rows")).toArray();
        if (!rowsArr.isEmpty()) {
            for (int i = 0; i < rowsArr.size(); ++i) {
                const QJsonObject ro = rowsArr.at(i).toObject();
                core::OctvbEntry e;
                e.index = i + 1;
                e.tempA = ro.value(QStringLiteral("tempA")).toInt();
                e.binsA = ro.value(QStringLiteral("binsA")).toInt();
                e.tempB = ro.value(QStringLiteral("tempB")).toInt();
                e.binsB = ro.value(QStringLiteral("binsB")).toInt();
                e.computeUnit = inputsObj.value(QStringLiteral("compute_unit")).toInt(0);
                hydrated.push_back(e);
            }
        } else {
            // Hydrate from decoded boost.row.N fields ("TA,BA,TB,BB")
            int idx = 0;
            for (std::size_t i = 0; i < res.fields.size(); ++i) {
                const QString ctrl = QString::fromStdString(res.fields[i].control);
                if (!ctrl.startsWith(QStringLiteral("boost.row."))) continue;
                const QStringList nums = QString::fromStdString(res.fields[i].raw).split(QLatin1Char(','));
                if (nums.size() == 4) {
                    core::OctvbEntry e;
                    e.index = idx++;
                    e.tempA = nums.at(0).toInt();
                    e.binsA = nums.at(1).toInt();
                    e.tempB = nums.at(2).toInt();
                    e.binsB = nums.at(3).toInt();
                    e.computeUnit = inputsObj.value(QStringLiteral("compute_unit")).toInt(0);
                    hydrated.push_back(e);
                }
            }
        }
        if (!hydrated.empty()) {
            octvbEntries_ = hydrated;
            populateOctvbTable(octvbEntries_);
        }
        boostSummaryLabel_->setText(
            QStringLiteral("Loaded capture %1: %2").arg(action, QString::fromStdString(res.detail)));
        return;
    }

    // 2. VF Points captures
    if (action.startsWith(QStringLiteral("s05-vfpoints"))) {
        if (action == QStringLiteral("s05-vfpoints-arl-apply")) {
            setComboByIntData(genCombo_, static_cast<int>(core::S05IntelGen::ArrowLake));
        } else if (action == QStringLiteral("s05-vfpoints-nvl-apply")) {
            setComboByIntData(genCombo_, static_cast<int>(core::S05IntelGen::NovaLake));
        } else {
            core::S05IntelGen g = core::S05IntelGen::AdlRplRkl;
            if (stringToGen(inputsObj.value(QStringLiteral("gen")).toString(), g)) {
                setComboByIntData(genCombo_, static_cast<int>(g));
            }
        }

        std::vector<core::VfPointEntry> pts;
        const QJsonArray rawArr = inputsObj.value(QStringLiteral("raw_lo32_list")).toArray();
        const core::VfCodecVariant variant = activeVfCodecVariant();
        for (int i = 0; i < rawArr.size(); ++i) {
            std::uint32_t rawWord = 0;
            const QJsonValue v = rawArr.at(i);
            if (v.isString()) {
                (void)parseUInt32Token(v.toString(), rawWord);
            } else {
                rawWord = static_cast<std::uint32_t>(v.toDouble());
            }
            core::VfPointEntry p;
            p.pointIndex = (currentGen() == core::S05IntelGen::NovaLake) ? i : (i + 1);
            p.ratio = static_cast<int>(rawWord & 0xffu);
            p.offsetMv = core::s05DecodeVfOffsetMv(rawWord, variant);
            p.rawLo32 = rawWord;
            pts.push_back(p);
        }
        if (pts.empty() && inputsObj.contains(QStringLiteral("point_idx"))) {
            core::VfPointEntry p;
            p.pointIndex = inputsObj.value(QStringLiteral("point_idx")).toInt();
            p.offsetMv = inputsObj.value(QStringLiteral("offset_mv")).toInt();
            (void)core::s05EncodeVfOffsetLo32(p.offsetMv, variant, p.rawLo32);
            pts.push_back(p);
        }
        if (!pts.empty()) {
            vfPoints_ = pts;
            populateVfTable(vfPoints_);
        }
        return;
    }

    // 3. Target DieSense capture
    if (action == QStringLiteral("s05-target-diesense-propose")) {
        const QJsonArray ptsArr = inputsObj.value(QStringLiteral("vf_points")).toArray();
        std::vector<core::VfPointEntry> pts;
        for (int i = 0; i < ptsArr.size(); ++i) {
            const QJsonObject po = ptsArr.at(i).toObject();
            core::VfPointEntry p;
            p.pointIndex = po.value(QStringLiteral("point_index")).toInt(i + 1);
            p.ratio = po.value(QStringLiteral("ratio")).toInt();
            p.offsetMv = po.value(QStringLiteral("offset_mv")).toInt();
            pts.push_back(p);
        }
        vfPoints_ = pts;
        populateVfTable(vfPoints_);

        const int llc = inputsObj.value(QStringLiteral("llc_level")).toInt(4);
        const double acLl = inputsObj.value(QStringLiteral("ac_ll_mohm")).toDouble(0.5);
        const double dcLl = inputsObj.value(QStringLiteral("dc_ll_mohm")).toDouble(0.98);
        const int row = inputsObj.value(QStringLiteral("selected_row")).toInt(0);
        const int targetMv = inputsObj.value(QStringLiteral("target_diesense_mv")).toInt(1280);
        dieSenseLlcSpin_->setValue(llc);
        dieSenseAcLlSpin_->setValue(acLl);
        dieSenseDcLlSpin_->setValue(dcLl);
        dieSenseRowSpin_->setValue(row);
        dieSenseTargetMvSpin_->setValue(targetMv);

        std::vector<core::DieSenseProposalRow> proposal;
        if (core::s05ComputeDieSenseProposal(vfPoints_, llc, acLl, dcLl, row, targetMv, proposal) == 0) {
            dieSenseProposal_ = proposal;
            populateDieSenseUi(dieSenseProposal_);
        }
        return;
    }

    // 4. VF Curve Sweep capture
    if (action == QStringLiteral("s05-vf-curve-sweep")) {
        core::S05IntelGen g = core::S05IntelGen::AdlRplRkl;
        if (stringToGen(inputsObj.value(QStringLiteral("gen")).toString(), g)) {
            setComboByIntData(genCombo_, static_cast<int>(g));
        }
        const bool perCore = inputsObj.value(QStringLiteral("per_core")).toBool(false);
        curvePerCoreCheck_->setChecked(perCore);

        core::VfCurveSweepResult sweep;
        for (std::size_t i = 0; i < res.fields.size(); ++i) {
            const QString ctrl = QString::fromStdString(res.fields[i].control);
            if (ctrl == QStringLiteral("turbo_limits_restored")) {
                sweep.turboLimitsRestored = (res.fields[i].raw == "true");
            } else if (ctrl == QStringLiteral("csv_filename")) {
                sweep.csvFilename = res.fields[i].raw;
            } else if (ctrl.startsWith(QStringLiteral("sample."))) {
                const QStringList fv = QString::fromStdString(res.fields[i].raw).split(QLatin1Char(','));
                if (fv.size() == 2) {
                    core::VfCurveSample s;
                    s.coreIndex = perCore ? 0 : -1;
                    s.freqMhz = fv.at(0).toInt();
                    s.voltMv = fv.at(1).toInt();
                    s.ratio = s.freqMhz / 100;
                    if (perCore) {
                        sweep.perCoreSamples.push_back(s);
                    } else {
                        sweep.bigSamples.push_back(s);
                    }
                }
            }
        }
        lastSweepResult_ = sweep;
        populateCurveTableAndPlot();
        return;
    }

    // 5. VF Trace Poll capture
    if (action == QStringLiteral("s05-vf-trace-poll")) {
        core::S05IntelGen g = core::S05IntelGen::AdlRplRkl;
        if (stringToGen(inputsObj.value(QStringLiteral("gen")).toString(), g)) {
            setComboByIntData(genCombo_, static_cast<int>(g));
        }
        traceSamples_.clear();
        for (std::size_t i = 0; i < res.fields.size(); ++i) {
            const QString ctrl = QString::fromStdString(res.fields[i].control);
            if (!ctrl.startsWith(QStringLiteral("trace."))) continue;
            const QStringList fv = QString::fromStdString(res.fields[i].raw).split(QLatin1Char(','));
            if (fv.size() == 2) {
                core::VfCurveSample s;
                s.coreIndex = 0;
                s.freqMhz = fv.at(0).toInt();
                s.voltMv = fv.at(1).toInt();
                s.ratio = s.freqMhz / 100;
                traceSamples_.push_back(s);
            }
        }
        populateTraceTableAndPlot();
    }
}

bool R9D09OctvbVfPanel::loadWorkbenchSnapshotObject(const QJsonObject &root) {
    core::S05IntelGen gen = currentGen();
    if (stringToGen(root.value(QStringLiteral("gen")).toString(), gen)) {
        setComboByIntData(genCombo_, static_cast<int>(gen));
    }
    core::S05ExecutionMode mode = currentMode();
    if (stringToMode(root.value(QStringLiteral("mode")).toString(), mode)) {
        setComboByIntData(modeCombo_, static_cast<int>(mode));
    }
    if (root.contains(QStringLiteral("cpu"))) {
        cpuSpin_->setValue(std::max(0, std::min(255, root.value(QStringLiteral("cpu")).toInt(0))));
    }
    if (root.contains(QStringLiteral("compute_unit"))) {
        setComboByIntData(cuCombo_, root.value(QStringLiteral("compute_unit")).toInt(0));
    }

    // OCTVB entries
    octvbEntries_.clear();
    const QJsonArray octArr = root.value(QStringLiteral("octvb_entries")).toArray();
    for (int i = 0; i < octArr.size(); ++i) {
        const QJsonObject o = octArr.at(i).toObject();
        core::OctvbEntry e;
        e.index = o.value(QStringLiteral("index")).toInt();
        e.ratio = o.value(QStringLiteral("ratio")).toInt();
        e.tempA = o.value(QStringLiteral("temp_a")).toInt();
        e.binsA = o.value(QStringLiteral("bins_a")).toInt();
        e.tempB = o.value(QStringLiteral("temp_b")).toInt();
        e.binsB = o.value(QStringLiteral("bins_b")).toInt();
        e.computeUnit = o.value(QStringLiteral("compute_unit")).toInt();
        octvbEntries_.push_back(e);
    }
    populateOctvbTable(octvbEntries_);

    // VF points
    vfPoints_.clear();
    const QJsonArray vfArr = root.value(QStringLiteral("vf_points")).toArray();
    for (int i = 0; i < vfArr.size(); ++i) {
        const QJsonObject o = vfArr.at(i).toObject();
        core::VfPointEntry p;
        p.pointIndex = o.value(QStringLiteral("point_index")).toInt();
        p.ratio = o.value(QStringLiteral("ratio")).toInt();
        p.offsetMv = o.value(QStringLiteral("offset_mv")).toInt();
        std::uint32_t rawWord = 0;
        if (parseUInt32Token(o.value(QStringLiteral("raw_lo32")).toString(), rawWord)) {
            p.rawLo32 = rawWord;
        }
        vfPoints_.push_back(p);
    }
    populateVfTable(vfPoints_);

    // DieSense proposal
    dieSenseProposal_.clear();
    const QJsonArray dsArr = root.value(QStringLiteral("diesense_proposal")).toArray();
    for (int i = 0; i < dsArr.size(); ++i) {
        const QJsonObject o = dsArr.at(i).toObject();
        core::DieSenseProposalRow row;
        row.pointIndex = o.value(QStringLiteral("point_index")).toInt();
        row.ratio = o.value(QStringLiteral("ratio")).toInt();
        row.loadCurrentA = o.value(QStringLiteral("load_current_a")).toDouble();
        row.targetDieSenseMv = o.value(QStringLiteral("target_diesense_mv")).toInt();
        row.proposedOffsetMv = o.value(QStringLiteral("proposed_offset_mv")).toInt();
        dieSenseProposal_.push_back(row);
    }
    populateDieSenseUi(dieSenseProposal_);

    // VF Curve sweep
    auto readSampleArray = [](const QJsonArray &arr, std::vector<core::VfCurveSample> &dst) {
        dst.clear();
        for (int i = 0; i < arr.size(); ++i) {
            const QJsonObject o = arr.at(i).toObject();
            core::VfCurveSample s;
            s.coreIndex = o.value(QStringLiteral("core")).toInt(-1);
            s.ratio = o.value(QStringLiteral("ratio")).toInt();
            s.freqMhz = o.value(QStringLiteral("freq_mhz")).toInt();
            s.voltMv = o.value(QStringLiteral("volt_mv")).toInt();
            dst.push_back(s);
        }
    };
    const QJsonObject curveObj = root.value(QStringLiteral("vf_curve")).toObject();
    lastSweepResult_ = core::VfCurveSweepResult();
    lastSweepResult_.turboLimitsRestored = curveObj.value(QStringLiteral("turbo_limits_restored")).toBool(false);
    lastSweepResult_.csvFilename = curveObj.value(QStringLiteral("csv_filename")).toString().toStdString();
    readSampleArray(curveObj.value(QStringLiteral("big")).toArray(), lastSweepResult_.bigSamples);
    readSampleArray(curveObj.value(QStringLiteral("ring")).toArray(), lastSweepResult_.ringSamples);
    readSampleArray(curveObj.value(QStringLiteral("atom")).toArray(), lastSweepResult_.atomSamples);
    readSampleArray(curveObj.value(QStringLiteral("per_core")).toArray(), lastSweepResult_.perCoreSamples);
    populateCurveTableAndPlot();

    // Trace samples
    readSampleArray(root.value(QStringLiteral("vf_trace")).toArray(), traceSamples_);
    populateTraceTableAndPlot();

    // OC gate
    if (root.contains(QStringLiteral("oc_gate"))) {
        const QJsonObject g = root.value(QStringLiteral("oc_gate")).toObject();
        lastOcGate_.ocLock = g.value(QStringLiteral("oc_lock")).toBool(false);
        lastOcGate_.ocEnable = g.value(QStringLiteral("oc_enable")).toBool(false);
        lastOcGate_.ocOptIn = g.value(QStringLiteral("oc_optin")).toBool(false);
        lastOcGate_.ok = g.value(QStringLiteral("ok")).toBool(false);
        lastOcGate_.warningText = g.value(QStringLiteral("warning")).toString().toStdString();
        lastOcGate_.ocEnableSource =
            g.value(QStringLiteral("oc_enable_source")).toString(QStringLiteral("capid0b")).toStdString();
        lastOcGate_.ocBins = static_cast<std::uint8_t>(g.value(QStringLiteral("oc_bins")).toInt(0) & 0x7);
        lastOcGate_.capid0bValid = g.value(QStringLiteral("capid0b_valid")).toBool(true);
        std::uint32_t capsWord = 0u;
        if (parseUInt32Token(g.value(QStringLiteral("ocmb_caps")).toString(), capsWord)) {
            lastOcGate_.ocmbCapsRaw = capsWord;
        }
        populateOcGateUi(lastOcGate_, false, false, 0u, false);
    }

    setStatus(QStringLiteral("D09 workbench snapshot loaded successfully."), false);
    return true;
}

bool R9D09OctvbVfPanel::loadCaptureFile(const QString &filePath) {
    QString path = filePath;
    if (path.isEmpty()) {
        if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) {
            setStatus(QStringLiteral("No capture path provided while dialogs are suppressed."), true);
            return false;
        }
        path = QFileDialog::getOpenFileName(
            this,
            QStringLiteral("Load S05 Capture or D09 Snapshot JSON"),
            QString(),
            QStringLiteral("JSON Files (*.json);;All Files (*)"));
        if (path.isEmpty()) return false;
    }

    QString content;
    QString err;
    if (!r9ReadBoundedUtf8File(path, content, 4u * 1024u * 1024u, &err)) {
        setStatus(QStringLiteral("Failed to read capture file: %1").arg(err), true);
        return false;
    }
    return loadCaptureJson(content);
}

QString R9D09OctvbVfPanel::exportWorkbenchJson() const {
    QJsonObject root;
    root.insert(QStringLiteral("format"), QStringLiteral("octool.r9.d09.octvb_vf.v1"));
    root.insert(QStringLiteral("feature_id"), QStringLiteral("r9.d09.octvb_vf"));
    root.insert(QStringLiteral("cli_command"), QStringLiteral("r9-octvb-vf"));
    root.insert(QStringLiteral("gen"), genToString(currentGen()));
    root.insert(QStringLiteral("mode"), modeToString(currentMode()));
    root.insert(QStringLiteral("cpu"), static_cast<int>(currentCpu()));
    root.insert(QStringLiteral("compute_unit"), currentComputeUnit());

    QJsonArray octArr;
    for (std::size_t i = 0; i < octvbEntries_.size(); ++i) {
        const core::OctvbEntry &e = octvbEntries_[i];
        QJsonObject o;
        o.insert(QStringLiteral("index"), e.index);
        o.insert(QStringLiteral("ratio"), e.ratio);
        o.insert(QStringLiteral("temp_a"), e.tempA);
        o.insert(QStringLiteral("bins_a"), e.binsA);
        o.insert(QStringLiteral("temp_b"), e.tempB);
        o.insert(QStringLiteral("bins_b"), e.binsB);
        o.insert(QStringLiteral("compute_unit"), e.computeUnit);
        octArr.append(o);
    }
    root.insert(QStringLiteral("octvb_entries"), octArr);

    QJsonArray vfArr;
    for (std::size_t i = 0; i < vfPoints_.size(); ++i) {
        const core::VfPointEntry &p = vfPoints_[i];
        QJsonObject o;
        o.insert(QStringLiteral("point_index"), p.pointIndex);
        o.insert(QStringLiteral("ratio"), p.ratio);
        o.insert(QStringLiteral("offset_mv"), p.offsetMv);
        o.insert(QStringLiteral("raw_lo32"), formatHex32(p.rawLo32));
        vfArr.append(o);
    }
    root.insert(QStringLiteral("vf_points"), vfArr);

    QJsonArray dsArr;
    for (std::size_t i = 0; i < dieSenseProposal_.size(); ++i) {
        const core::DieSenseProposalRow &r = dieSenseProposal_[i];
        QJsonObject o;
        o.insert(QStringLiteral("point_index"), r.pointIndex);
        o.insert(QStringLiteral("ratio"), r.ratio);
        o.insert(QStringLiteral("load_current_a"), r.loadCurrentA);
        o.insert(QStringLiteral("target_diesense_mv"), r.targetDieSenseMv);
        o.insert(QStringLiteral("proposed_offset_mv"), r.proposedOffsetMv);
        dsArr.append(o);
    }
    root.insert(QStringLiteral("diesense_proposal"), dsArr);

    auto encodeSamples = [](const std::vector<core::VfCurveSample> &samples) -> QJsonArray {
        QJsonArray arr;
        for (std::size_t i = 0; i < samples.size(); ++i) {
            QJsonObject o;
            o.insert(QStringLiteral("core"), samples[i].coreIndex);
            o.insert(QStringLiteral("ratio"), samples[i].ratio);
            o.insert(QStringLiteral("freq_mhz"), samples[i].freqMhz);
            o.insert(QStringLiteral("volt_mv"), samples[i].voltMv);
            arr.append(o);
        }
        return arr;
    };

    QJsonObject curveObj;
    curveObj.insert(QStringLiteral("turbo_limits_restored"), lastSweepResult_.turboLimitsRestored);
    curveObj.insert(QStringLiteral("csv_filename"), QString::fromStdString(lastSweepResult_.csvFilename));
    curveObj.insert(QStringLiteral("big"), encodeSamples(lastSweepResult_.bigSamples));
    curveObj.insert(QStringLiteral("ring"), encodeSamples(lastSweepResult_.ringSamples));
    curveObj.insert(QStringLiteral("atom"), encodeSamples(lastSweepResult_.atomSamples));
    curveObj.insert(QStringLiteral("per_core"), encodeSamples(lastSweepResult_.perCoreSamples));
    root.insert(QStringLiteral("vf_curve"), curveObj);

    root.insert(QStringLiteral("vf_trace"), encodeSamples(traceSamples_));

    QJsonObject gateObj;
    gateObj.insert(QStringLiteral("oc_lock"), lastOcGate_.ocLock);
    gateObj.insert(QStringLiteral("oc_enable"), lastOcGate_.ocEnable);
    gateObj.insert(QStringLiteral("oc_enable_source"), QString::fromStdString(lastOcGate_.ocEnableSource));
    gateObj.insert(QStringLiteral("oc_bins"), static_cast<int>(lastOcGate_.ocBins));
    gateObj.insert(QStringLiteral("ocmb_caps"), formatHex32(lastOcGate_.ocmbCapsRaw));
    gateObj.insert(QStringLiteral("capid0b_valid"), lastOcGate_.capid0bValid);
    gateObj.insert(QStringLiteral("oc_optin"), lastOcGate_.ocOptIn);
    gateObj.insert(QStringLiteral("ok"), lastOcGate_.ok);
    gateObj.insert(QStringLiteral("warning"), QString::fromStdString(lastOcGate_.warningText));
    root.insert(QStringLiteral("oc_gate"), gateObj);

    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented));
}

bool R9D09OctvbVfPanel::exportSnapshotToFile(const QString &filePath) {
    QString err;
    const bool ok = r9SaveTextFileOrPrompt(
        this,
        QStringLiteral("Export D09 OCTVB / V/F Snapshot JSON"),
        QStringLiteral("JSON Files (*.json);;All Files (*)"),
        exportWorkbenchJson(),
        filePath,
        suppressDialogs_,
        &err);
    if (!ok) {
        if (!err.isEmpty()) {
            setStatus(QStringLiteral("Export JSON failed: %1").arg(err), true);
        }
        return false;
    }
    setStatus(QStringLiteral("D09 workbench snapshot JSON exported."), false);
    return true;
}

QTableWidget *R9D09OctvbVfPanel::activeExportTable() const {
    const int idx = subTabs_ ? subTabs_->currentIndex() : 0;
    switch (idx) {
    case 0: return octvbTable_;
    case 1: return vfTable_;
    case 2: return dieSenseTable_;
    case 3: return curveTable_;
    case 4: return ocGateTable_;
    default: return octvbTable_;
    }
}

bool R9D09OctvbVfPanel::exportActiveTableCsvToFile(const QString &filePath) {
    QString err;
    const QString csv = r9ExportTableToCsv(activeExportTable());
    const bool ok = r9SaveTextFileOrPrompt(
        this,
        QStringLiteral("Export Active D09 Table CSV"),
        QStringLiteral("CSV Files (*.csv);;All Files (*)"),
        csv,
        filePath,
        suppressDialogs_,
        &err);
    if (!ok) {
        if (!err.isEmpty()) {
            setStatus(QStringLiteral("Export CSV failed: %1").arg(err), true);
        }
        return false;
    }
    setStatus(QStringLiteral("Active table CSV exported."), false);
    return true;
}

bool R9D09OctvbVfPanel::exportCurveCsvToFile(const QString &filePath) {
    const QString content = !lastSweepResult_.csvContent.empty()
                                ? QString::fromStdString(lastSweepResult_.csvContent)
                                : r9ExportTableToCsv(curveTable_);
    QString err;
    const bool ok = r9SaveTextFileOrPrompt(
        this,
        QStringLiteral("Export V/F Curve CSV"),
        QStringLiteral("CSV Files (*.csv);;All Files (*)"),
        content,
        filePath,
        suppressDialogs_,
        &err);
    if (!ok) {
        if (!err.isEmpty()) {
            setStatus(QStringLiteral("Export V/F Curve CSV failed: %1").arg(err), true);
        }
        return false;
    }
    setStatus(QStringLiteral("V/F Curve CSV exported."), false);
    return true;
}

// ============================================================================
// Private UI Slots
// ============================================================================

void R9D09OctvbVfPanel::onGenOrModeChanged() {
    onTraceConfigChanged();
    const bool isNvl = (currentGen() == core::S05IntelGen::NovaLake);
    if (vfRowSpin_) {
        vfRowSpin_->setMaximum(isNvl ? 15 : 14);
    }
    if (octvbAuditLabel_) {
        const core::S05ScrollBarAudit scrollAudit = core::s05AuditOctvbScrollSafety(currentMode());
        octvbAuditLabel_->setText(
            QStringLiteral("Gen=%1 | Mode=%2 | ScrollSafe=%3")
                .arg(genToString(currentGen()))
                .arg(modeToString(currentMode()))
                .arg(scrollAudit.usesSafeScrollArea ? QStringLiteral("true") : QStringLiteral("false")));
    }
    onUpdateVfCodecPreview();
}

void R9D09OctvbVfPanel::onTraceConfigChanged() {
    if (traceSession_) {
        traceSession_->shutdown();
        traceSession_.reset();
    }
}

void R9D09OctvbVfPanel::onAddOctvbRow() {
    if (!octvbTable_) return;
    const int row = octvbTable_->rowCount();
    const bool zeroBased = (currentGen() == core::S05IntelGen::NovaLake ||
                            currentGen() == core::S05IntelGen::ArrowLake);
    octvbTable_->insertRow(row);
    octvbTable_->setItem(row, 0, makeEditableItem(QString::number(zeroBased ? row : (row + 1))));
    octvbTable_->setItem(row, 1, makeEditableItem(QStringLiteral("55")));
    octvbTable_->setItem(row, 2, makeEditableItem(QStringLiteral("70")));
    octvbTable_->setItem(row, 3, makeEditableItem(QStringLiteral("1")));
    octvbTable_->setItem(row, 4, makeEditableItem(QStringLiteral("90")));
    octvbTable_->setItem(row, 5, makeEditableItem(QStringLiteral("1")));
    octvbTable_->setItem(row, 6, makeEditableItem(QString::number(currentComputeUnit())));
}

void R9D09OctvbVfPanel::onRemoveOctvbRow() {
    if (!octvbTable_ || octvbTable_->rowCount() <= 0) return;
    int targetRow = octvbTable_->currentRow();
    if (targetRow < 0) targetRow = octvbTable_->rowCount() - 1;
    octvbTable_->removeRow(targetRow);
}

void R9D09OctvbVfPanel::onVfRowSelected() {
    if (!vfTable_) return;
    const int row = vfTable_->currentRow();
    if (row < 0 || static_cast<std::size_t>(row) >= vfPoints_.size()) return;
    if (vfRowSpin_) vfRowSpin_->setValue(row);
    if (vfOffsetSpin_) vfOffsetSpin_->setValue(vfPoints_[static_cast<std::size_t>(row)].offsetMv);
    if (dieSenseRowSpin_) dieSenseRowSpin_->setValue(row);
}

void R9D09OctvbVfPanel::onUpdateVfCodecPreview() {
    if (!vfCodecPreviewLabel_ || !vfOffsetSpin_) return;
    const int mv = vfOffsetSpin_->value();
    const core::VfCodecVariant variant = activeVfCodecVariant();
    std::uint32_t encoded = 0u;
    const int rc = core::s05EncodeVfOffsetLo32(mv, variant, encoded);
    if (rc != 0) {
        vfCodecPreviewLabel_->setText(
            QStringLiteral("S11.0.10 preview: %1 mV -> error (%2)").arg(mv).arg(errnoSummary(rc)));
        return;
    }
    const int decoded = core::s05DecodeVfOffsetMv(encoded, variant);
    vfCodecPreviewLabel_->setText(
        QStringLiteral("S11.0.10 preview: %1 mV -> lo32=%2 -> round-trip=%3 mV (%4)")
            .arg(mv)
            .arg(formatHex32(encoded))
            .arg(decoded)
            .arg(modeToString(currentMode())));
}

void R9D09OctvbVfPanel::onDieSenseLlcChanged(int llcLevel) {
    if (!dieSenseVrmLlLabel_) return;
    double mohm = 0.0;
    if (core::s05LookupLlcLoadlineMohm(llcLevel, mohm)) {
        dieSenseVrmLlLabel_->setText(
            QStringLiteral("VRM LLC %1: %2 mOhm").arg(llcLevel).arg(QString::number(mohm, 'f', 2)));
    } else {
        dieSenseVrmLlLabel_->setText(QStringLiteral("VRM LLC: invalid"));
    }
}

void R9D09OctvbVfPanel::onToggleLiveTrace() {
    if (isLiveTraceActive()) {
        stopLiveTrace();
        setStatus(QStringLiteral("Live V/F trace stopped."), false);
    } else {
        startLiveTrace();
    }
}

void R9D09OctvbVfPanel::onTraceTimerTick() {
    if (!pollVfTraceOnce()) {
        stopLiveTrace();
    }
}

void R9D09OctvbVfPanel::onLoadCaptureClicked() {
    (void)loadCaptureFile(QString());
}

void R9D09OctvbVfPanel::onExportJsonClicked() {
    (void)exportSnapshotToFile(QString());
}

void R9D09OctvbVfPanel::onExportCsvClicked() {
    (void)exportActiveTableCsvToFile(QString());
}

void R9D09OctvbVfPanel::onExportCurveCsvClicked() {
    (void)exportCurveCsvToFile(QString());
}

} } // namespace octool::gui
