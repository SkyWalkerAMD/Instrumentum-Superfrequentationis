// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d03_rw_debug_widget.h"

#include "core/board_panel.h"
#include "core/board_panel_registry.h"
#include "core/bounded_json.h"

#include <QAbstractItemView>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDateTime>
#include <QFileDialog>
#include <QFont>
#include <QFontDatabase>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStringList>
#include <QTabWidget>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace octool { namespace gui {

namespace {

const int kMaxHistoryRows = 500;

QFont fixedMonospaceFont() {
    return QFontDatabase::systemFont(QFontDatabase::FixedFont);
}

QPlainTextEdit *makeMonospaceOutput(QWidget *parent, const QString &objectName) {
    auto *edit = new QPlainTextEdit(parent);
    edit->setObjectName(objectName);
    edit->setReadOnly(true);
    edit->setFont(fixedMonospaceFont());
    edit->setMinimumHeight(140);
    return edit;
}

QLineEdit *makeHexEdit(QWidget *parent,
                       const QString &objectName,
                       const QString &initial,
                       const QString &placeholder) {
    auto *edit = new QLineEdit(initial, parent);
    edit->setObjectName(objectName);
    edit->setPlaceholderText(placeholder);
    edit->setClearButtonEnabled(true);
    edit->setFont(fixedMonospaceFont());
    return edit;
}

QString qHexUpper(std::uint64_t value, unsigned minDigits) {
    return QStringLiteral("0x") +
           QString::fromStdString(core::r84FormatHexUpper(value, minDigits));
}

QString formatErrText(int err, const std::string &detail = std::string()) {
    QString base = QStringLiteral("Error (%1)").arg(err);
    if (!detail.empty()) {
        base += QStringLiteral(": ") + QString::fromStdString(detail);
    }
    return base;
}

QString formatCoreListString(const std::vector<unsigned> &ids) {
    QStringList parts;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        parts.push_back(QString::number(ids[i]));
    }
    return parts.join(QLatin1Char(','));
}

std::string formatDwordGrid64(std::uint64_t rowBase, const std::vector<std::uint32_t> &dwords) {
    std::ostringstream oss;
    oss << "     03020100 07060504 0B0A0908 0F0E0D0C\n";
    for (unsigned row = 0; row < 16u; ++row) {
        const std::uint64_t rowAddr = rowBase + static_cast<std::uint64_t>(row) * 16u;
        oss << "0x" << core::r84FormatHexUpper(rowAddr & 0xFFFFu, 4u) << " ";
        for (unsigned col = 0; col < 4u; ++col) {
            if (col > 0u) oss << ' ';
            const std::size_t idx = static_cast<std::size_t>(row) * 4u + col;
            const std::uint32_t val = (idx < dwords.size()) ? dwords[idx] : 0u;
            oss << core::r84FormatHexUpper(val, 8u);
        }
        oss << '\n';
    }
    return oss.str();
}

std::uint64_t maxValueForWidthBytes(int width) {
    switch (width) {
    case 1: return 0xFFu;
    case 2: return 0xFFFFu;
    case 4: return 0xFFFFFFFFu;
    case 8: return std::numeric_limits<std::uint64_t>::max();
    default: return 0u;
    }
}

unsigned hexDigitsForWidthBytes(int width) {
    switch (width) {
    case 1: return 2u;
    case 2: return 4u;
    case 4: return 8u;
    case 8: return 16u;
    default: return 8u;
    }
}

} // namespace

R9D03RwDebugPanel::R9D03RwDebugPanel(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      confirmHook_(),
      defaultConfirmWhenSuppressed_(true),
      lastError_(0),
      lastStatusText_(),
      coreLogicalIds_(1u, ctx.initialCpu),
      pciDevices_() {
    setObjectName(QStringLiteral("r9D03RwDebugPanel"));
    setWindowTitle(QStringLiteral("Low-Level RW Debug Suite (D03)"));
    ctx_.suppressDialogs = ctx.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS");

    auto *root = new QVBoxLayout(this);

    const bool hasBus = ctx_.transports.hasLowLevel();
    const bool hasEc = static_cast<bool>(ctx_.transports.ec) || hasBus;
    const QString initBanner = hasBus
        ? QStringLiteral("Ready (live low-level transport bound%1). No register access has been performed.")
              .arg(hasEc ? QStringLiteral(", EC transport ready") : QString())
        : (hasEc
            ? QStringLiteral("Ready (EC transport bound; low-level MSR/IO/PCI/MMIO detached). Offline capture decode remains available.")
            : QStringLiteral("Detached / Offline-only mode (no live hardware transport bound). Offline capture decode remains available."));
    statusBanner_ = r9MakeStatusBanner(this, QStringLiteral("r9D03StatusBanner"), initBanner);
    r9SetStatusBanner(statusBanner_, initBanner, false);
    lastStatusText_ = initBanner;
    root->addWidget(statusBanner_);

    // Shared toolbar: user-started poll timer (OFF by default), capture load, log export
    auto *toolbar = new QHBoxLayout;
    pollCheck_ = new QCheckBox(QStringLiteral("Auto-Poll Active Tab"), this);
    pollCheck_->setObjectName(QStringLiteral("r9D03PollCheck"));
    pollCheck_->setChecked(false);
    toolbar->addWidget(pollCheck_);

    pollIntervalSpin_ = new QSpinBox(this);
    pollIntervalSpin_->setObjectName(QStringLiteral("r9D03PollIntervalSpin"));
    pollIntervalSpin_->setRange(100, 60000);
    pollIntervalSpin_->setSingleStep(100);
    pollIntervalSpin_->setValue(1000);
    pollIntervalSpin_->setSuffix(QStringLiteral(" ms"));
    toolbar->addWidget(pollIntervalSpin_);

    toolbar->addStretch(1);

    loadCaptureBtn_ = new QPushButton(QStringLiteral("Load Capture JSON..."), this);
    loadCaptureBtn_->setObjectName(QStringLiteral("r9D03LoadCaptureBtn"));
    toolbar->addWidget(loadCaptureBtn_);

    exportJsonBtn_ = new QPushButton(QStringLiteral("Export Log JSON..."), this);
    exportJsonBtn_->setObjectName(QStringLiteral("r9D03ExportJsonBtn"));
    toolbar->addWidget(exportJsonBtn_);

    exportCsvBtn_ = new QPushButton(QStringLiteral("Export Log CSV..."), this);
    exportCsvBtn_->setObjectName(QStringLiteral("r9D03ExportCsvBtn"));
    toolbar->addWidget(exportCsvBtn_);

    clearHistoryBtn_ = new QPushButton(QStringLiteral("Clear Log"), this);
    clearHistoryBtn_->setObjectName(QStringLiteral("r9D03ClearHistoryBtn"));
    toolbar->addWidget(clearHistoryBtn_);
    root->addLayout(toolbar);

    // 8 interactive sub-tabs covering all 8 S01 tools / 14 CLI operations + offline capture
    tabs_ = new QTabWidget(this);
    tabs_->setObjectName(QStringLiteral("r9D03TabWidget"));
    tabs_->addTab(buildMsrTab(), QStringLiteral("MSR"));
    tabs_->addTab(buildIoPortTab(), QStringLiteral("I/O Port"));
    tabs_->addTab(buildPciTab(), QStringLiteral("PCI Config"));
    tabs_->addTab(buildMemoryTab(), QStringLiteral("Memory / MMIO"));
    tabs_->addTab(buildEcRamTab(), QStringLiteral("EC RAM"));
    tabs_->addTab(buildOcmbTab(), QStringLiteral("OCMB / GNR"));
    tabs_->addTab(buildBiosMbTab(), QStringLiteral("BIOS / PCODE MB"));
    tabs_->addTab(buildOfflineCaptureTab(), QStringLiteral("Offline Capture"));
    root->addWidget(tabs_, 3);

    // Shared transaction history table
    auto *historyLabel = new QLabel(QStringLiteral("Transaction History"), this);
    root->addWidget(historyLabel);

    historyTable_ = new QTableWidget(0, 6, this);
    historyTable_->setObjectName(QStringLiteral("r9D03HistoryTable"));
    QStringList historyHeaders;
    historyHeaders << QStringLiteral("Timestamp")
                   << QStringLiteral("Operation")
                   << QStringLiteral("Target")
                   << QStringLiteral("Request")
                   << QStringLiteral("Result")
                   << QStringLiteral("Status");
    historyTable_->setHorizontalHeaderLabels(historyHeaders);
    historyTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    historyTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    historyTable_->horizontalHeader()->setStretchLastSection(true);
    historyTable_->setMinimumHeight(120);
    root->addWidget(historyTable_, 2);

    // Optional poll timer: strictly OFF by default (zero I/O in constructor!)
    pollTimer_ = new QTimer(this);
    pollTimer_->setObjectName(QStringLiteral("r9D03PollTimer"));
    pollTimer_->setInterval(pollIntervalSpin_->value());

    // Populate pure in-memory dropdown tables (zero hardware I/O)
    rebuildCoreCombos();
    rebuildPciDeviceCombo();
    rebuildOcmbPresets();
    updateOcmbEncodedPreview();
    rebuildBiosMbParam2Presets();
    updateBiosMbTransportFields();

    // Wire shared toolbar signals
    connect(pollCheck_, &QCheckBox::toggled, this, &R9D03RwDebugPanel::onPollToggled);
    connect(pollIntervalSpin_, static_cast<void (QSpinBox::*)(int)>(&QSpinBox::valueChanged),
            this, &R9D03RwDebugPanel::onPollIntervalChanged);
    connect(pollTimer_, &QTimer::timeout, this, &R9D03RwDebugPanel::onPollTick);
    connect(loadCaptureBtn_, &QPushButton::clicked, this, &R9D03RwDebugPanel::onLoadCaptureFileClicked);
    connect(exportJsonBtn_, &QPushButton::clicked, this, &R9D03RwDebugPanel::onExportJsonClicked);
    connect(exportCsvBtn_, &QPushButton::clicked, this, &R9D03RwDebugPanel::onExportCsvClicked);
    connect(clearHistoryBtn_, &QPushButton::clicked, this, &R9D03RwDebugPanel::onClearHistoryClicked);
}

R9D03RwDebugPanel::~R9D03RwDebugPanel() {
    stopPollingInternal();
}

void R9D03RwDebugPanel::closeEvent(QCloseEvent *event) {
    stopPollingInternal();
    QWidget::closeEvent(event);
}

void R9D03RwDebugPanel::setSuppressDialogs(bool suppress) {
    ctx_.suppressDialogs = suppress || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS");
}

void R9D03RwDebugPanel::setConfirmHook(R9ConfirmHook hook) {
    confirmHook_ = std::move(hook);
}

void R9D03RwDebugPanel::setDefaultConfirmWhenSuppressed(bool allow) {
    defaultConfirmWhenSuppressed_ = allow;
}

void R9D03RwDebugPanel::setPhysicalCores(const std::vector<unsigned> &logicalIds) {
    coreLogicalIds_ = logicalIds;
    if (msrCpuListEdit_) {
        QSignalBlocker blocker(msrCpuListEdit_);
        msrCpuListEdit_->setText(formatCoreListString(coreLogicalIds_));
    }
    rebuildCoreCombos();
}

void R9D03RwDebugPanel::setPciDevices(const std::vector<core::R84PciDeviceEntry> &devices) {
    pciDevices_ = devices;
    rebuildPciDeviceCombo();
}

void R9D03RwDebugPanel::setPollingEnabled(bool enabled) {
    if (!pollCheck_ || !pollTimer_) return;
    if (enabled) {
        pollTimer_->setInterval(pollIntervalSpin_ ? pollIntervalSpin_->value() : 1000);
        pollTimer_->start();
        QSignalBlocker blocker(pollCheck_);
        pollCheck_->setChecked(true);
    } else {
        stopPollingInternal();
    }
}

void R9D03RwDebugPanel::setPollIntervalMs(int ms) {
    if (ms < 100) ms = 100;
    if (ms > 60000) ms = 60000;
    if (pollIntervalSpin_) {
        QSignalBlocker blocker(pollIntervalSpin_);
        pollIntervalSpin_->setValue(ms);
    }
    if (pollTimer_) {
        pollTimer_->setInterval(ms);
    }
}

bool R9D03RwDebugPanel::isPollingEnabled() const {
    return pollTimer_ && pollTimer_->isActive();
}

void R9D03RwDebugPanel::stopPollingInternal() {
    if (pollTimer_ && pollTimer_->isActive()) {
        pollTimer_->stop();
    }
    if (pollCheck_ && pollCheck_->isChecked()) {
        QSignalBlocker blocker(pollCheck_);
        pollCheck_->setChecked(false);
    }
}

// ============================================================================
// Sub-Tab Builders
// ============================================================================

QWidget *R9D03RwDebugPanel::buildMsrTab() {
    auto *page = new QWidget(tabs_);
    page->setObjectName(QStringLiteral("r9D03MsrTab"));
    auto *layout = new QVBoxLayout(page);

    auto *form = new QFormLayout;
    msrCpuListEdit_ = new QLineEdit(formatCoreListString(coreLogicalIds_), page);
    msrCpuListEdit_->setObjectName(QStringLiteral("r9D03MsrCpuListEdit"));
    msrCpuListEdit_->setPlaceholderText(QStringLiteral("Comma-separated logical CPU IDs, e.g. 0 or 0,2,4,6"));
    form->addRow(QStringLiteral("Physical Core CPUs (decimal CSV):"), msrCpuListEdit_);

    msrCoreCombo_ = new QComboBox(page);
    msrCoreCombo_->setObjectName(QStringLiteral("r9D03MsrCoreCombo"));
    form->addRow(QStringLiteral("Core Selection:"), msrCoreCombo_);

    msrAddrEdit_ = makeHexEdit(page, QStringLiteral("r9D03MsrAddrEdit"),
                               QStringLiteral("1A0"), QStringLiteral("32-bit hex MSR index, e.g. 1A0"));
    form->addRow(QStringLiteral("MSR Address (hex):"), msrAddrEdit_);

    msrEdxEdit_ = makeHexEdit(page, QStringLiteral("r9D03MsrEdxEdit"),
                              QStringLiteral("00000000"), QStringLiteral("High 32-bit EDX hex"));
    form->addRow(QStringLiteral("EDX [63:32] (hex):"), msrEdxEdit_);

    msrEaxEdit_ = makeHexEdit(page, QStringLiteral("r9D03MsrEaxEdit"),
                              QStringLiteral("00000000"), QStringLiteral("Low 32-bit EAX hex"));
    form->addRow(QStringLiteral("EAX [31:0] (hex):"), msrEaxEdit_);
    layout->addLayout(form);

    auto *btns = new QHBoxLayout;
    msrReadBtn_ = new QPushButton(QStringLiteral("Read MSR"), page);
    msrReadBtn_->setObjectName(QStringLiteral("r9D03MsrReadBtn"));
    msrWriteBtn_ = new QPushButton(QStringLiteral("Write MSR..."), page);
    msrWriteBtn_->setObjectName(QStringLiteral("r9D03MsrWriteBtn"));
    btns->addWidget(msrReadBtn_);
    btns->addWidget(msrWriteBtn_);
    btns->addStretch(1);
    layout->addLayout(btns);

    msrOutput_ = makeMonospaceOutput(page, QStringLiteral("r9D03MsrOutput"));
    layout->addWidget(msrOutput_, 1);

    connect(msrCpuListEdit_, &QLineEdit::editingFinished, this, &R9D03RwDebugPanel::onMsrCpuListEdited);
    connect(msrReadBtn_, &QPushButton::clicked, this, &R9D03RwDebugPanel::onMsrReadClicked);
    connect(msrWriteBtn_, &QPushButton::clicked, this, &R9D03RwDebugPanel::onMsrWriteClicked);
    return page;
}

QWidget *R9D03RwDebugPanel::buildIoPortTab() {
    auto *page = new QWidget(tabs_);
    page->setObjectName(QStringLiteral("r9D03IoTab"));
    auto *layout = new QVBoxLayout(page);

    auto *form = new QFormLayout;
    ioPortEdit_ = makeHexEdit(page, QStringLiteral("r9D03IoPortEdit"),
                              QStringLiteral("80"), QStringLiteral("16-bit hex I/O port (0000..FFFF)"));
    form->addRow(QStringLiteral("Port Address (hex):"), ioPortEdit_);

    ioWidthCombo_ = new QComboBox(page);
    ioWidthCombo_->setObjectName(QStringLiteral("r9D03IoWidthCombo"));
    ioWidthCombo_->addItem(QStringLiteral("1 Byte (8-bit)"), 1);
    ioWidthCombo_->addItem(QStringLiteral("2 Bytes (16-bit)"), 2);
    ioWidthCombo_->addItem(QStringLiteral("4 Bytes (32-bit)"), 4);
    ioWidthCombo_->setCurrentIndex(1); // Default 2B Word matching rw_ioport
    form->addRow(QStringLiteral("Access Width:"), ioWidthCombo_);

    ioRangeScanCheck_ = new QCheckBox(
        QStringLiteral("Allow 256-byte range scan (disabled by default for EC/SMBus safety)"), page);
    ioRangeScanCheck_->setObjectName(QStringLiteral("r9D03IoRangeScanCheck"));
    ioRangeScanCheck_->setChecked(false);
    form->addRow(QStringLiteral("Scan Mode:"), ioRangeScanCheck_);

    ioValueEdit_ = makeHexEdit(page, QStringLiteral("r9D03IoValueEdit"),
                               QString(), QStringLiteral("Hex value to write / last read value"));
    form->addRow(QStringLiteral("Value (hex):"), ioValueEdit_);
    layout->addLayout(form);

    auto *btns = new QHBoxLayout;
    ioReadBtn_ = new QPushButton(QStringLiteral("Read I/O Port"), page);
    ioReadBtn_->setObjectName(QStringLiteral("r9D03IoReadBtn"));
    ioWriteBtn_ = new QPushButton(QStringLiteral("Write I/O Port..."), page);
    ioWriteBtn_->setObjectName(QStringLiteral("r9D03IoWriteBtn"));
    btns->addWidget(ioReadBtn_);
    btns->addWidget(ioWriteBtn_);
    btns->addStretch(1);
    layout->addLayout(btns);

    ioOutput_ = makeMonospaceOutput(page, QStringLiteral("r9D03IoOutput"));
    layout->addWidget(ioOutput_, 1);

    connect(ioReadBtn_, &QPushButton::clicked, this, &R9D03RwDebugPanel::onIoReadClicked);
    connect(ioWriteBtn_, &QPushButton::clicked, this, &R9D03RwDebugPanel::onIoWriteClicked);
    return page;
}

QWidget *R9D03RwDebugPanel::buildPciTab() {
    auto *page = new QWidget(tabs_);
    page->setObjectName(QStringLiteral("r9D03PciTab"));
    auto *layout = new QVBoxLayout(page);

    auto *form = new QFormLayout;
    pciDeviceCombo_ = new QComboBox(page);
    pciDeviceCombo_->setObjectName(QStringLiteral("r9D03PciDeviceCombo"));
    form->addRow(QStringLiteral("Enumerated Device:"), pciDeviceCombo_);

    auto *bdfRow = new QHBoxLayout;
    pciBusEdit_ = makeHexEdit(page, QStringLiteral("r9D03PciBusEdit"),
                              QStringLiteral("00"), QStringLiteral("00..FF"));
    pciDevEdit_ = makeHexEdit(page, QStringLiteral("r9D03PciDevEdit"),
                              QStringLiteral("00"), QStringLiteral("00..1F"));
    pciFnEdit_ = makeHexEdit(page, QStringLiteral("r9D03PciFnEdit"),
                             QStringLiteral("0"), QStringLiteral("0..7"));
    bdfRow->addWidget(new QLabel(QStringLiteral("Bus:"), page));
    bdfRow->addWidget(pciBusEdit_);
    bdfRow->addWidget(new QLabel(QStringLiteral("Dev:"), page));
    bdfRow->addWidget(pciDevEdit_);
    bdfRow->addWidget(new QLabel(QStringLiteral("Fn:"), page));
    bdfRow->addWidget(pciFnEdit_);
    form->addRow(QStringLiteral("BDF (hex):"), bdfRow);

    pciOffsetEdit_ = makeHexEdit(page, QStringLiteral("r9D03PciOffsetEdit"),
                                 QStringLiteral("00"), QStringLiteral("000..FFF"));
    form->addRow(QStringLiteral("Config Offset (hex):"), pciOffsetEdit_);

    pciWidthCombo_ = new QComboBox(page);
    pciWidthCombo_->setObjectName(QStringLiteral("r9D03PciWidthCombo"));
    pciWidthCombo_->addItem(QStringLiteral("1 Byte (8-bit)"), 1);
    pciWidthCombo_->addItem(QStringLiteral("2 Bytes (16-bit)"), 2);
    pciWidthCombo_->addItem(QStringLiteral("4 Bytes (32-bit DWORD)"), 4);
    pciWidthCombo_->setCurrentIndex(2); // Default 4B DWORD matching rw_pci
    form->addRow(QStringLiteral("Access Width:"), pciWidthCombo_);

    auto *optRow = new QHBoxLayout;
    pciExtended4kCheck_ = new QCheckBox(QStringLiteral("Allow Extended PCIe 4K (0x000..0xFFF)"), page);
    pciExtended4kCheck_->setObjectName(QStringLiteral("r9D03PciExtended4kCheck"));
    pciExtended4kCheck_->setChecked(true);
    pciDump256Check_ = new QCheckBox(QStringLiteral("Read full 256B DWORD window"), page);
    pciDump256Check_->setObjectName(QStringLiteral("r9D03PciDump256Check"));
    pciDump256Check_->setChecked(true);
    optRow->addWidget(pciExtended4kCheck_);
    optRow->addWidget(pciDump256Check_);
    optRow->addStretch(1);
    form->addRow(QStringLiteral("Options:"), optRow);

    pciValueEdit_ = makeHexEdit(page, QStringLiteral("r9D03PciValueEdit"),
                                QString(), QStringLiteral("Hex value to write / read back"));
    form->addRow(QStringLiteral("Value (hex):"), pciValueEdit_);
    layout->addLayout(form);

    auto *btns = new QHBoxLayout;
    pciReadBtn_ = new QPushButton(QStringLiteral("Read PCI"), page);
    pciReadBtn_->setObjectName(QStringLiteral("r9D03PciReadBtn"));
    pciWriteBtn_ = new QPushButton(QStringLiteral("Write PCI..."), page);
    pciWriteBtn_->setObjectName(QStringLiteral("r9D03PciWriteBtn"));
    btns->addWidget(pciReadBtn_);
    btns->addWidget(pciWriteBtn_);
    btns->addStretch(1);
    layout->addLayout(btns);

    pciOutput_ = makeMonospaceOutput(page, QStringLiteral("r9D03PciOutput"));
    layout->addWidget(pciOutput_, 1);

    connect(pciDeviceCombo_, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D03RwDebugPanel::onPciDeviceChanged);
    connect(pciReadBtn_, &QPushButton::clicked, this, &R9D03RwDebugPanel::onPciReadClicked);
    connect(pciWriteBtn_, &QPushButton::clicked, this, &R9D03RwDebugPanel::onPciWriteClicked);
    return page;
}

QWidget *R9D03RwDebugPanel::buildMemoryTab() {
    auto *page = new QWidget(tabs_);
    page->setObjectName(QStringLiteral("r9D03MemTab"));
    auto *layout = new QVBoxLayout(page);

    auto *form = new QFormLayout;
    memAddrEdit_ = makeHexEdit(page, QStringLiteral("r9D03MemAddrEdit"),
                               QStringLiteral("FED10000"),
                               QStringLiteral("64-bit physical base address (hex)"));
    form->addRow(QStringLiteral("Physical Base Address (hex):"), memAddrEdit_);

    memOffsetEdit_ = makeHexEdit(page, QStringLiteral("r9D03MemOffsetEdit"),
                                 QStringLiteral("0"), QStringLiteral("Hex byte offset from base"));
    form->addRow(QStringLiteral("Offset (hex):"), memOffsetEdit_);

    memWidthCombo_ = new QComboBox(page);
    memWidthCombo_->setObjectName(QStringLiteral("r9D03MemWidthCombo"));
    memWidthCombo_->addItem(QStringLiteral("1 Byte (8-bit)"), 1);
    memWidthCombo_->addItem(QStringLiteral("2 Bytes (16-bit)"), 2);
    memWidthCombo_->addItem(QStringLiteral("4 Bytes (32-bit)"), 4);
    memWidthCombo_->addItem(QStringLiteral("8 Bytes (64-bit)"), 8);
    memWidthCombo_->setCurrentIndex(2); // Default 4B
    form->addRow(QStringLiteral("Access Width:"), memWidthCombo_);

    auto *optRow = new QHBoxLayout;
    memDump256Check_ = new QCheckBox(QStringLiteral("Read 256B DWORD window (4B, offset 0)"), page);
    memDump256Check_->setObjectName(QStringLiteral("r9D03MemDump256Check"));
    memDump256Check_->setChecked(true);
    memAllowZeroCheck_ = new QCheckBox(QStringLiteral("Allow physical address 0x0 (blocked by default)"), page);
    memAllowZeroCheck_->setObjectName(QStringLiteral("r9D03MemAllowZeroCheck"));
    memAllowZeroCheck_->setChecked(false);
    optRow->addWidget(memDump256Check_);
    optRow->addWidget(memAllowZeroCheck_);
    optRow->addStretch(1);
    form->addRow(QStringLiteral("Safety / Mode:"), optRow);

    memValueEdit_ = makeHexEdit(page, QStringLiteral("r9D03MemValueEdit"),
                                QString(), QStringLiteral("Hex value to write / read back"));
    form->addRow(QStringLiteral("Value (hex):"), memValueEdit_);
    layout->addLayout(form);

    auto *btns = new QHBoxLayout;
    memReadBtn_ = new QPushButton(QStringLiteral("Read Memory"), page);
    memReadBtn_->setObjectName(QStringLiteral("r9D03MemReadBtn"));
    memWriteBtn_ = new QPushButton(QStringLiteral("Write Memory..."), page);
    memWriteBtn_->setObjectName(QStringLiteral("r9D03MemWriteBtn"));
    btns->addWidget(memReadBtn_);
    btns->addWidget(memWriteBtn_);
    btns->addStretch(1);
    layout->addLayout(btns);

    memOutput_ = makeMonospaceOutput(page, QStringLiteral("r9D03MemOutput"));
    layout->addWidget(memOutput_, 1);

    connect(memReadBtn_, &QPushButton::clicked, this, &R9D03RwDebugPanel::onMemReadClicked);
    connect(memWriteBtn_, &QPushButton::clicked, this, &R9D03RwDebugPanel::onMemWriteClicked);
    return page;
}

QWidget *R9D03RwDebugPanel::buildEcRamTab() {
    auto *page = new QWidget(tabs_);
    page->setObjectName(QStringLiteral("r9D03EcRamTab"));
    auto *layout = new QVBoxLayout(page);

    auto *form = new QFormLayout;
    ecBankEdit_ = makeHexEdit(page, QStringLiteral("r9D03EcBankEdit"),
                              QStringLiteral("0"), QStringLiteral("EC Bank (00..FF)"));
    form->addRow(QStringLiteral("Bank (hex 00..FF):"), ecBankEdit_);

    ecOffsetEdit_ = makeHexEdit(page, QStringLiteral("r9D03EcOffsetEdit"),
                                QStringLiteral("0"), QStringLiteral("EC Offset (00..FF)"));
    form->addRow(QStringLiteral("Offset (hex 00..FF):"), ecOffsetEdit_);

    ecValueEdit_ = makeHexEdit(page, QStringLiteral("r9D03EcValueEdit"),
                               QString(), QStringLiteral("Byte value (00..FF)"));
    form->addRow(QStringLiteral("Value (hex 00..FF):"), ecValueEdit_);
    layout->addLayout(form);

    auto *btns = new QHBoxLayout;
    ecReadBtn_ = new QPushButton(QStringLiteral("Read EC RAM Bank"), page);
    ecReadBtn_->setObjectName(QStringLiteral("r9D03EcReadBtn"));
    ecWriteBtn_ = new QPushButton(QStringLiteral("Write EC RAM Byte..."), page);
    ecWriteBtn_->setObjectName(QStringLiteral("r9D03EcWriteBtn"));
    btns->addWidget(ecReadBtn_);
    btns->addWidget(ecWriteBtn_);
    btns->addStretch(1);
    layout->addLayout(btns);

    ecOutput_ = makeMonospaceOutput(page, QStringLiteral("r9D03EcOutput"));
    layout->addWidget(ecOutput_, 1);

    connect(ecReadBtn_, &QPushButton::clicked, this, &R9D03RwDebugPanel::onEcRamReadClicked);
    connect(ecWriteBtn_, &QPushButton::clicked, this, &R9D03RwDebugPanel::onEcRamWriteClicked);
    return page;
}

QWidget *R9D03RwDebugPanel::buildOcmbTab() {
    auto *page = new QWidget(tabs_);
    page->setObjectName(QStringLiteral("r9D03OcmbTab"));
    auto *layout = new QVBoxLayout(page);

    auto *form = new QFormLayout;
    auto *variantRow = new QHBoxLayout;
    ocmbVariantCombo_ = new QComboBox(page);
    ocmbVariantCombo_->setObjectName(QStringLiteral("r9D03OcmbVariantCombo"));
    ocmbVariantCombo_->addItem(QStringLiteral("Client (rw_ocmb)"),
                               static_cast<int>(core::R84OcmbVariant::Client));
    ocmbVariantCombo_->addItem(QStringLiteral("SPR (rw_ocmb)"),
                               static_cast<int>(core::R84OcmbVariant::Spr));
    ocmbVariantCombo_->addItem(QStringLiteral("GNR-SP (rw_ocmb_gnr)"),
                               static_cast<int>(core::R84OcmbVariant::GnrSp));
    ocmbVariantCombo_->addItem(QStringLiteral("NVL (rw_ocmb_gnr)"),
                               static_cast<int>(core::R84OcmbVariant::Nvl));
    ocmbGnrCheck_ = new QCheckBox(QStringLiteral("GNR / NVL Mode (rw_ocmb_gnr)"), page);
    ocmbGnrCheck_->setObjectName(QStringLiteral("r9D03OcmbGnrCheck"));
    ocmbGnrCheck_->setChecked(false);
    variantRow->addWidget(ocmbVariantCombo_, 1);
    variantRow->addWidget(ocmbGnrCheck_);
    form->addRow(QStringLiteral("OCMB Tool Variant:"), variantRow);

    ocmbCoreCombo_ = new QComboBox(page);
    ocmbCoreCombo_->setObjectName(QStringLiteral("r9D03OcmbCoreCombo"));
    form->addRow(QStringLiteral("Target Core:"), ocmbCoreCombo_);

    ocmbCmdPresetCombo_ = new QComboBox(page);
    ocmbCmdPresetCombo_->setObjectName(QStringLiteral("r9D03OcmbCmdPresetCombo"));
    form->addRow(QStringLiteral("Command Preset:"), ocmbCmdPresetCombo_);

    ocmbDomainPresetCombo_ = new QComboBox(page);
    ocmbDomainPresetCombo_->setObjectName(QStringLiteral("r9D03OcmbDomainPresetCombo"));
    form->addRow(QStringLiteral("Domain Preset (Param1):"), ocmbDomainPresetCombo_);

    ocmbParam2PresetCombo_ = new QComboBox(page);
    ocmbParam2PresetCombo_->setObjectName(QStringLiteral("r9D03OcmbParam2PresetCombo"));
    form->addRow(QStringLiteral("Param2 / Instance Preset:"), ocmbParam2PresetCombo_);

    auto *paramsRow = new QHBoxLayout;
    ocmbCmdEdit_ = makeHexEdit(page, QStringLiteral("r9D03OcmbCmdEdit"),
                               QStringLiteral("10"), QStringLiteral("00..FF"));
    ocmbParam1Edit_ = makeHexEdit(page, QStringLiteral("r9D03OcmbParam1Edit"),
                                  QStringLiteral("0"), QStringLiteral("00..FF / 00..1F"));
    ocmbParam2Edit_ = makeHexEdit(page, QStringLiteral("r9D03OcmbParam2Edit"),
                                  QStringLiteral("0"), QStringLiteral("00..FF / 0000..1FFF"));
    paramsRow->addWidget(new QLabel(QStringLiteral("CMD:"), page));
    paramsRow->addWidget(ocmbCmdEdit_);
    paramsRow->addWidget(new QLabel(QStringLiteral("Param1:"), page));
    paramsRow->addWidget(ocmbParam1Edit_);
    paramsRow->addWidget(new QLabel(QStringLiteral("Param2:"), page));
    paramsRow->addWidget(ocmbParam2Edit_);
    form->addRow(QStringLiteral("Mailbox Parameters (hex):"), paramsRow);

    ocmbDataEdit_ = makeHexEdit(page, QStringLiteral("r9D03OcmbDataEdit"),
                                QStringLiteral("00000000"), QStringLiteral("32-bit EAX Data (hex)"));
    form->addRow(QStringLiteral("Data DWORD (hex):"), ocmbDataEdit_);

    ocmbEncodedEdxLabel_ = new QLabel(QStringLiteral("MSR 0x150 EDX preview: --"), page);
    ocmbEncodedEdxLabel_->setObjectName(QStringLiteral("r9D03OcmbEncodedEdxLabel"));
    ocmbEncodedEdxLabel_->setFont(fixedMonospaceFont());
    form->addRow(QStringLiteral("Encoded Interface:"), ocmbEncodedEdxLabel_);

    ocmbCompletionLabel_ = new QLabel(QStringLiteral("Completion: --"), page);
    ocmbCompletionLabel_->setObjectName(QStringLiteral("r9D03OcmbCompletionLabel"));
    form->addRow(QStringLiteral("Last Completion:"), ocmbCompletionLabel_);
    layout->addLayout(form);

    auto *btns = new QHBoxLayout;
    ocmbReadBtn_ = new QPushButton(QStringLiteral("Read OCMB"), page);
    ocmbReadBtn_->setObjectName(QStringLiteral("r9D03OcmbReadBtn"));
    ocmbWriteBtn_ = new QPushButton(QStringLiteral("Write OCMB..."), page);
    ocmbWriteBtn_->setObjectName(QStringLiteral("r9D03OcmbWriteBtn"));
    btns->addWidget(ocmbReadBtn_);
    btns->addWidget(ocmbWriteBtn_);
    btns->addStretch(1);
    layout->addLayout(btns);

    ocmbOutput_ = makeMonospaceOutput(page, QStringLiteral("r9D03OcmbOutput"));
    layout->addWidget(ocmbOutput_, 1);

    connect(ocmbVariantCombo_, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D03RwDebugPanel::onOcmbVariantChanged);
    connect(ocmbGnrCheck_, &QCheckBox::toggled, this, &R9D03RwDebugPanel::onOcmbGnrToggled);
    connect(ocmbCmdPresetCombo_, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D03RwDebugPanel::onOcmbCmdPresetChanged);
    connect(ocmbDomainPresetCombo_, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D03RwDebugPanel::onOcmbDomainPresetChanged);
    connect(ocmbParam2PresetCombo_, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D03RwDebugPanel::onOcmbParam2PresetChanged);
    connect(ocmbCmdEdit_, &QLineEdit::textChanged, this, &R9D03RwDebugPanel::onOcmbFieldsChanged);
    connect(ocmbParam1Edit_, &QLineEdit::textChanged, this, &R9D03RwDebugPanel::onOcmbFieldsChanged);
    connect(ocmbParam2Edit_, &QLineEdit::textChanged, this, &R9D03RwDebugPanel::onOcmbFieldsChanged);
    connect(ocmbReadBtn_, &QPushButton::clicked, this, &R9D03RwDebugPanel::onOcmbReadClicked);
    connect(ocmbWriteBtn_, &QPushButton::clicked, this, &R9D03RwDebugPanel::onOcmbWriteClicked);
    return page;
}

QWidget *R9D03RwDebugPanel::buildBiosMbTab() {
    auto *page = new QWidget(tabs_);
    page->setObjectName(QStringLiteral("r9D03BiosMbTab"));
    auto *layout = new QVBoxLayout(page);

    auto *form = new QFormLayout;
    auto *transportRow = new QHBoxLayout;
    biosMbTransportCombo_ = new QComboBox(page);
    biosMbTransportCombo_->setObjectName(QStringLiteral("r9D03BiosMbTransportCombo"));
    biosMbTransportCombo_->addItem(QStringLiteral("MSR 0x607 / 0x608 (Client / NVL)"),
                                   static_cast<int>(core::R84BiosMbTransport::Msr607_608));
    biosMbTransportCombo_->addItem(QStringLiteral("GNR-SP Punit PCIe (0x194 / 0x190)"),
                                   static_cast<int>(core::R84BiosMbTransport::GnrSpPunitPcie));
    biosMbTransportCombo_->addItem(QStringLiteral("SPR PCU CR1 PCI (0x90 / 0x8C)"),
                                   static_cast<int>(core::R84BiosMbTransport::SprPcuCr1Pci));
    biosMbNvlCheck_ = new QCheckBox(QStringLiteral("NVL Param2 Domain Presets"), page);
    biosMbNvlCheck_->setObjectName(QStringLiteral("r9D03BiosMbNvlCheck"));
    biosMbNvlCheck_->setChecked(false);
    transportRow->addWidget(biosMbTransportCombo_, 1);
    transportRow->addWidget(biosMbNvlCheck_);
    form->addRow(QStringLiteral("Mailbox Transport:"), transportRow);

    auto *targetRow = new QHBoxLayout;
    biosMbCpuSpin_ = new QSpinBox(page);
    biosMbCpuSpin_->setObjectName(QStringLiteral("r9D03BiosMbCpuSpin"));
    biosMbCpuSpin_->setRange(0, 4095);
    biosMbCpuSpin_->setValue(static_cast<int>(std::min<unsigned>(ctx_.initialCpu, 4095u)));
    biosMbPunitBusEdit_ = makeHexEdit(page, QStringLiteral("r9D03BiosMbPunitBusEdit"),
                                      QStringLiteral("00"), QStringLiteral("Bus hex"));
    biosMbPunitDevEdit_ = makeHexEdit(page, QStringLiteral("r9D03BiosMbPunitDevEdit"),
                                      QStringLiteral("1E"), QStringLiteral("Dev hex (1E=30)"));
    biosMbPunitFnEdit_ = makeHexEdit(page, QStringLiteral("r9D03BiosMbPunitFnEdit"),
                                     QStringLiteral("1"), QStringLiteral("Fn hex"));
    targetRow->addWidget(new QLabel(QStringLiteral("MSR CPU:"), page));
    targetRow->addWidget(biosMbCpuSpin_);
    targetRow->addWidget(new QLabel(QStringLiteral("Punit B:D:F (hex):"), page));
    targetRow->addWidget(biosMbPunitBusEdit_);
    targetRow->addWidget(biosMbPunitDevEdit_);
    targetRow->addWidget(biosMbPunitFnEdit_);
    form->addRow(QStringLiteral("Transport Target:"), targetRow);

    biosMbCmdPresetCombo_ = new QComboBox(page);
    biosMbCmdPresetCombo_->setObjectName(QStringLiteral("r9D03BiosMbCmdPresetCombo"));
    const std::vector<core::R84S01PresetEntry> &cmds = core::r84BiosMbCommandPresets();
    for (std::size_t i = 0; i < cmds.size(); ++i) {
        biosMbCmdPresetCombo_->addItem(QString::fromLatin1(cmds[i].label),
                                       QString::fromLatin1(cmds[i].hexText));
    }
    form->addRow(QStringLiteral("BIOS/PCODE Command:"), biosMbCmdPresetCombo_);

    biosMbSubcmdPresetCombo_ = new QComboBox(page);
    biosMbSubcmdPresetCombo_->setObjectName(QStringLiteral("r9D03BiosMbSubcmdPresetCombo"));
    const std::vector<core::R84S01PresetEntry> &subcmds = core::r84BiosMbSubcommandPresets();
    for (std::size_t i = 0; i < subcmds.size(); ++i) {
        biosMbSubcmdPresetCombo_->addItem(QString::fromLatin1(subcmds[i].label),
                                          QString::fromLatin1(subcmds[i].hexText));
    }
    form->addRow(QStringLiteral("Subcommand (Param1):"), biosMbSubcmdPresetCombo_);

    biosMbParam2PresetCombo_ = new QComboBox(page);
    biosMbParam2PresetCombo_->setObjectName(QStringLiteral("r9D03BiosMbParam2PresetCombo"));
    form->addRow(QStringLiteral("Domain (Param2):"), biosMbParam2PresetCombo_);

    auto *paramsRow = new QHBoxLayout;
    biosMbCmdEdit_ = makeHexEdit(page, QStringLiteral("r9D03BiosMbCmdEdit"),
                                 QStringLiteral("37"), QStringLiteral("00..FF"));
    biosMbParam1Edit_ = makeHexEdit(page, QStringLiteral("r9D03BiosMbParam1Edit"),
                                    QStringLiteral("0"), QStringLiteral("00..FF"));
    biosMbParam2Edit_ = makeHexEdit(page, QStringLiteral("r9D03BiosMbParam2Edit"),
                                    QStringLiteral("0"), QStringLiteral("00..FF"));
    paramsRow->addWidget(new QLabel(QStringLiteral("CMD:"), page));
    paramsRow->addWidget(biosMbCmdEdit_);
    paramsRow->addWidget(new QLabel(QStringLiteral("Param1:"), page));
    paramsRow->addWidget(biosMbParam1Edit_);
    paramsRow->addWidget(new QLabel(QStringLiteral("Param2:"), page));
    paramsRow->addWidget(biosMbParam2Edit_);
    form->addRow(QStringLiteral("Mailbox Parameters (hex):"), paramsRow);

    biosMbDataEdit_ = makeHexEdit(page, QStringLiteral("r9D03BiosMbDataEdit"),
                                  QStringLiteral("00000000"), QStringLiteral("32-bit Data DWORD (hex)"));
    form->addRow(QStringLiteral("Data DWORD (hex):"), biosMbDataEdit_);

    biosMbCompletionLabel_ = new QLabel(QStringLiteral("Completion: --"), page);
    biosMbCompletionLabel_->setObjectName(QStringLiteral("r9D03BiosMbCompletionLabel"));
    form->addRow(QStringLiteral("Last Completion:"), biosMbCompletionLabel_);
    layout->addLayout(form);

    auto *btns = new QHBoxLayout;
    biosMbReadBtn_ = new QPushButton(QStringLiteral("Read BIOS MB"), page);
    biosMbReadBtn_->setObjectName(QStringLiteral("r9D03BiosMbReadBtn"));
    biosMbWriteBtn_ = new QPushButton(QStringLiteral("Write BIOS MB..."), page);
    biosMbWriteBtn_->setObjectName(QStringLiteral("r9D03BiosMbWriteBtn"));
    btns->addWidget(biosMbReadBtn_);
    btns->addWidget(biosMbWriteBtn_);
    btns->addStretch(1);
    layout->addLayout(btns);

    biosMbOutput_ = makeMonospaceOutput(page, QStringLiteral("r9D03BiosMbOutput"));
    layout->addWidget(biosMbOutput_, 1);

    connect(biosMbTransportCombo_, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D03RwDebugPanel::onBiosMbTransportChanged);
    connect(biosMbNvlCheck_, &QCheckBox::toggled, this, &R9D03RwDebugPanel::onBiosMbNvlToggled);
    connect(biosMbCmdPresetCombo_, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D03RwDebugPanel::onBiosMbCmdPresetChanged);
    connect(biosMbSubcmdPresetCombo_, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D03RwDebugPanel::onBiosMbSubcmdPresetChanged);
    connect(biosMbParam2PresetCombo_, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D03RwDebugPanel::onBiosMbParam2PresetChanged);
    connect(biosMbReadBtn_, &QPushButton::clicked, this, &R9D03RwDebugPanel::onBiosMbReadClicked);
    connect(biosMbWriteBtn_, &QPushButton::clicked, this, &R9D03RwDebugPanel::onBiosMbWriteClicked);
    return page;
}

QWidget *R9D03RwDebugPanel::buildOfflineCaptureTab() {
    auto *page = new QWidget(tabs_);
    page->setObjectName(QStringLiteral("r9D03CaptureTab"));
    auto *layout = new QVBoxLayout(page);

    auto *hint = new QLabel(
        QStringLiteral("Offline S01 capture decoder (zero hardware I/O). Supports all 8 actions: "
                       "r84-s01-rw-msr, r84-s01-rw-ioport, r84-s01-rw-pci, r84-s01-rw-memory, "
                       "r84-s01-rw-ecram, r84-s01-rw-ocmb, r84-s01-rw-ocmb-gnr, r84-s01-rw-biosmb."),
        page);
    hint->setWordWrap(true);
    layout->addWidget(hint);

    captureJsonEdit_ = new QPlainTextEdit(page);
    captureJsonEdit_->setObjectName(QStringLiteral("r9D03CaptureJsonEdit"));
    captureJsonEdit_->setFont(fixedMonospaceFont());
    captureJsonEdit_->setPlaceholderText(
        QStringLiteral("{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s01-rw-msr\",\"inputs\":{...}}"));
    captureJsonEdit_->setMinimumHeight(110);
    layout->addWidget(captureJsonEdit_, 1);

    auto *btns = new QHBoxLayout;
    captureLoadFileBtn_ = new QPushButton(QStringLiteral("Load Capture File..."), page);
    captureLoadFileBtn_->setObjectName(QStringLiteral("r9D03CaptureLoadFileBtn"));
    captureDecodeBtn_ = new QPushButton(QStringLiteral("Decode Capture JSON"), page);
    captureDecodeBtn_->setObjectName(QStringLiteral("r9D03CaptureDecodeBtn"));
    btns->addWidget(captureLoadFileBtn_);
    btns->addWidget(captureDecodeBtn_);
    btns->addStretch(1);
    layout->addLayout(btns);

    captureResultTable_ = new QTableWidget(0, 4, page);
    captureResultTable_->setObjectName(QStringLiteral("r9D03CaptureResultTable"));
    QStringList capHeaders;
    capHeaders << QStringLiteral("Control")
               << QStringLiteral("Label")
               << QStringLiteral("Raw")
               << QStringLiteral("Display");
    captureResultTable_->setHorizontalHeaderLabels(capHeaders);
    captureResultTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    captureResultTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    captureResultTable_->horizontalHeader()->setStretchLastSection(true);
    layout->addWidget(captureResultTable_, 2);

    connect(captureLoadFileBtn_, &QPushButton::clicked, this, &R9D03RwDebugPanel::onLoadCaptureFileClicked);
    connect(captureDecodeBtn_, &QPushButton::clicked, this, &R9D03RwDebugPanel::onDecodeCaptureClicked);
    return page;
}

// ============================================================================
// Pure In-Memory UI State Synchronization Helpers
// ============================================================================

void R9D03RwDebugPanel::rebuildCoreCombos() {
    if (msrCoreCombo_) {
        QSignalBlocker blocker(msrCoreCombo_);
        const int prev = msrCoreCombo_->currentIndex();
        msrCoreCombo_->clear();
        msrCoreCombo_->addItem(QStringLiteral("All"));
        for (std::size_t i = 0; i < coreLogicalIds_.size(); ++i) {
            msrCoreCombo_->addItem(QStringLiteral("Core %1 (CPU %2)")
                                       .arg(static_cast<unsigned>(i))
                                       .arg(coreLogicalIds_[i]));
        }
        msrCoreCombo_->setCurrentIndex(
            (prev >= 0 && prev < msrCoreCombo_->count()) ? prev : 0);
    }
    if (ocmbCoreCombo_) {
        QSignalBlocker blocker(ocmbCoreCombo_);
        const int prev = ocmbCoreCombo_->currentIndex();
        ocmbCoreCombo_->clear();
        ocmbCoreCombo_->addItem(QStringLiteral("All Cores"));
        for (std::size_t i = 0; i < coreLogicalIds_.size(); ++i) {
            ocmbCoreCombo_->addItem(QStringLiteral("Core%1 (CPU %2)")
                                        .arg(static_cast<unsigned>(i))
                                        .arg(coreLogicalIds_[i]));
        }
        ocmbCoreCombo_->setCurrentIndex(
            (prev >= 0 && prev < ocmbCoreCombo_->count()) ? prev : 0);
    }
}

void R9D03RwDebugPanel::rebuildPciDeviceCombo() {
    if (!pciDeviceCombo_) return;
    QSignalBlocker blocker(pciDeviceCombo_);
    pciDeviceCombo_->clear();
    pciDeviceCombo_->addItem(QStringLiteral("Manual BDF (use fields below)"), -1);
    for (std::size_t i = 0; i < pciDevices_.size(); ++i) {
        const core::R84PciDeviceEntry &d = pciDevices_[i];
        const QString label = QStringLiteral("Bus 0x%1, Dev 0x%2, Fn 0x%3 (VID 0x%4, DID 0x%5)")
            .arg(QString::fromStdString(core::r84FormatHexUpper(d.bus, 2u)))
            .arg(QString::fromStdString(core::r84FormatHexUpper(d.device, 2u)))
            .arg(QString::fromStdString(core::r84FormatHexUpper(d.function, 1u)))
            .arg(QString::fromStdString(core::r84FormatHexUpper(d.vendorId, 4u)))
            .arg(QString::fromStdString(core::r84FormatHexUpper(d.deviceId, 4u)));
        pciDeviceCombo_->addItem(label, static_cast<int>(i));
    }
    if (!pciDevices_.empty()) {
        pciDeviceCombo_->setCurrentIndex(1);
        const core::R84PciDeviceEntry &d = pciDevices_[0];
        if (pciBusEdit_) pciBusEdit_->setText(QString::fromStdString(core::r84FormatHexUpper(d.bus, 2u)));
        if (pciDevEdit_) pciDevEdit_->setText(QString::fromStdString(core::r84FormatHexUpper(d.device, 2u)));
        if (pciFnEdit_) pciFnEdit_->setText(QString::fromStdString(core::r84FormatHexUpper(d.function, 1u)));
    }
}

void R9D03RwDebugPanel::rebuildOcmbPresets() {
    const core::R84OcmbVariant variant = selectedOcmbVariant();
    const bool gnr = core::r84IsGnrOrNvlOcmb(variant);

    if (ocmbGnrCheck_) {
        QSignalBlocker blocker(ocmbGnrCheck_);
        ocmbGnrCheck_->setChecked(gnr);
    }

    if (ocmbCmdPresetCombo_) {
        QSignalBlocker blocker(ocmbCmdPresetCombo_);
        ocmbCmdPresetCombo_->clear();
        const std::vector<core::R84S01PresetEntry> &cmds = core::r84OcmbCommandPresets(variant);
        for (std::size_t i = 0; i < cmds.size(); ++i) {
            ocmbCmdPresetCombo_->addItem(QString::fromLatin1(cmds[i].label),
                                         QString::fromLatin1(cmds[i].hexText));
        }
    }

    if (ocmbDomainPresetCombo_) {
        QSignalBlocker blocker(ocmbDomainPresetCombo_);
        ocmbDomainPresetCombo_->clear();
        const std::vector<core::R84S01PresetEntry> &domains = core::r84OcmbDomainPresets(variant);
        for (std::size_t i = 0; i < domains.size(); ++i) {
            ocmbDomainPresetCombo_->addItem(QString::fromLatin1(domains[i].label),
                                            QString::fromLatin1(domains[i].hexText));
        }
    }

    if (ocmbParam2PresetCombo_) {
        QSignalBlocker blocker(ocmbParam2PresetCombo_);
        ocmbParam2PresetCombo_->clear();
        const std::vector<std::string> p2 = core::r84OcmbParam2Presets(variant);
        if (p2.empty()) {
            ocmbParam2PresetCombo_->addItem(QStringLiteral("Manual InstanceID (0x0000..0x1FFF)"),
                                            QString());
        } else {
            for (std::size_t i = 0; i < p2.size(); ++i) {
                const QString text = QString::fromStdString(p2[i]);
                ocmbParam2PresetCombo_->addItem(text, text);
            }
        }
    }

    if (ocmbParam1Edit_) {
        ocmbParam1Edit_->setPlaceholderText(gnr ? QStringLiteral("DomainID 00..1F")
                                                : QStringLiteral("Param1 00..FF"));
    }
    if (ocmbParam2Edit_) {
        ocmbParam2Edit_->setPlaceholderText(gnr ? QStringLiteral("InstanceID 0000..1FFF")
                                                : QStringLiteral("Param2 00..FF"));
    }
}

void R9D03RwDebugPanel::updateOcmbEncodedPreview() {
    if (!ocmbEncodedEdxLabel_) return;
    const core::R84OcmbVariant variant = selectedOcmbVariant();
    const bool gnr = core::r84IsGnrOrNvlOcmb(variant);
    const QString toolName = gnr ? QStringLiteral("rw_ocmb_gnr") : QStringLiteral("rw_ocmb");

    std::uint64_t cmd = 0, p1 = 0, p2 = 0;
    const int rcCmd = core::r84ParseHexStrict(
        ocmbCmdEdit_ ? ocmbCmdEdit_->text().toStdString() : std::string(), cmd, 0xFFu);
    const int rcP1 = core::r84ParseHexStrict(
        ocmbParam1Edit_ ? ocmbParam1Edit_->text().toStdString() : std::string(), p1, gnr ? 0x1Fu : 0xFFu);
    const int rcP2 = core::r84ParseHexStrict(
        ocmbParam2Edit_ ? ocmbParam2Edit_->text().toStdString() : std::string(), p2, gnr ? 0x1FFFu : 0xFFu);

    if (rcCmd != 0 || rcP1 != 0 || rcP2 != 0) {
        ocmbEncodedEdxLabel_->setText(
            QStringLiteral("[%1] Invalid hex parameter for selected variant").arg(toolName));
        return;
    }

    const std::uint32_t edx = core::r84EncodeOcmbEdx(
        variant,
        static_cast<std::uint32_t>(cmd),
        static_cast<std::uint32_t>(p1),
        static_cast<std::uint32_t>(p2),
        core::R84S01Mode::SafeHardwareWrite);
    ocmbEncodedEdxLabel_->setText(
        QStringLiteral("[%1] MSR 0x150 EDX = %2").arg(toolName, qHexUpper(edx, 8u)));
}

void R9D03RwDebugPanel::rebuildBiosMbParam2Presets() {
    if (!biosMbParam2PresetCombo_) return;
    QSignalBlocker blocker(biosMbParam2PresetCombo_);
    biosMbParam2PresetCombo_->clear();
    const bool isNvl = biosMbNvlCheck_ && biosMbNvlCheck_->isChecked();
    const std::vector<core::R84S01PresetEntry> &domains = core::r84BiosMbParam2Presets(isNvl);
    for (std::size_t i = 0; i < domains.size(); ++i) {
        biosMbParam2PresetCombo_->addItem(QString::fromLatin1(domains[i].label),
                                          QString::fromLatin1(domains[i].hexText));
    }
}

void R9D03RwDebugPanel::updateBiosMbTransportFields() {
    const core::R84BiosMbTransport tr = selectedBiosMbTransport();
    const bool isSpr = (tr == core::R84BiosMbTransport::SprPcuCr1Pci);
    const bool isPci = (tr == core::R84BiosMbTransport::GnrSpPunitPcie || isSpr);
    if (biosMbCpuSpin_) biosMbCpuSpin_->setEnabled(!isPci);
    if (biosMbPunitBusEdit_) {
        biosMbPunitBusEdit_->setEnabled(isPci);
        biosMbPunitBusEdit_->setPlaceholderText(
            isSpr ? QStringLiteral("Bus hex or auto") : QStringLiteral("Bus hex"));
        const QString curBus = biosMbPunitBusEdit_->text().trimmed();
        if (isSpr && (curBus.isEmpty() || curBus == QStringLiteral("00"))) {
            biosMbPunitBusEdit_->setText(QStringLiteral("auto"));
        } else if (!isSpr && curBus.compare(QStringLiteral("auto"), Qt::CaseInsensitive) == 0) {
            biosMbPunitBusEdit_->setText(QStringLiteral("00"));
        }
    }
    if (biosMbPunitDevEdit_) {
        biosMbPunitDevEdit_->setEnabled(isPci);
        if (isSpr && biosMbPunitDevEdit_->text().trimmed().isEmpty()) {
            biosMbPunitDevEdit_->setText(QStringLiteral("1E"));
        }
    }
    if (biosMbPunitFnEdit_) {
        biosMbPunitFnEdit_->setEnabled(isPci);
        if (isSpr && biosMbPunitFnEdit_->text().trimmed().isEmpty()) {
            biosMbPunitFnEdit_->setText(QStringLiteral("1"));
        }
    }
}

bool R9D03RwDebugPanel::parseCoreCpuList(std::vector<unsigned> &out, QString &errorOut) const {
    out.clear();
    errorOut.clear();
    if (!msrCpuListEdit_) {
        out = coreLogicalIds_;
        if (out.empty()) {
            errorOut = QStringLiteral("No CPU cores configured");
            return false;
        }
        return true;
    }

    const QString text = msrCpuListEdit_->text().trimmed();
    if (text.isEmpty()) {
        errorOut = QStringLiteral("CPU list is empty");
        return false;
    }

    const QStringList tokens = text.split(QLatin1Char(','));
    for (int i = 0; i < tokens.size(); ++i) {
        const QString part = tokens.at(i).trimmed();
        if (part.isEmpty()) {
            errorOut = QStringLiteral("Empty entry in CPU list");
            return false;
        }
        bool ok = false;
        const unsigned long val = part.toULong(&ok, 10);
        if (!ok || val > 4095ul) {
            errorOut = QStringLiteral("Invalid logical CPU ID '%1' (expected 0..4095)").arg(part);
            return false;
        }
        out.push_back(static_cast<unsigned>(val));
    }
    if (out.empty()) {
        errorOut = QStringLiteral("No valid CPU cores specified");
        return false;
    }
    return true;
}

bool R9D03RwDebugPanel::resolvePciTarget(core::R84PciDeviceEntry &out, QString &errorOut) const {
    out = core::R84PciDeviceEntry();
    errorOut.clear();

    std::uint64_t bus = 0, dev = 0, fn = 0;
    if (core::r84ParseHexStrict(pciBusEdit_ ? pciBusEdit_->text().toStdString() : std::string(),
                                bus, 0xFFu) != 0) {
        errorOut = QStringLiteral("Invalid PCI Bus hex (expected 00..FF)");
        return false;
    }
    if (core::r84ParseHexStrict(pciDevEdit_ ? pciDevEdit_->text().toStdString() : std::string(),
                                dev, 0x1Fu) != 0) {
        errorOut = QStringLiteral("Invalid PCI Device hex (expected 00..1F)");
        return false;
    }
    if (core::r84ParseHexStrict(pciFnEdit_ ? pciFnEdit_->text().toStdString() : std::string(),
                                fn, 0x07u) != 0) {
        errorOut = QStringLiteral("Invalid PCI Function hex (expected 0..7)");
        return false;
    }

    out.bus = static_cast<std::uint8_t>(bus);
    out.device = static_cast<std::uint8_t>(dev);
    out.function = static_cast<std::uint8_t>(fn);
    return true;
}

core::R84OcmbVariant R9D03RwDebugPanel::selectedOcmbVariant() const {
    if (!ocmbVariantCombo_) return core::R84OcmbVariant::Client;
    return static_cast<core::R84OcmbVariant>(ocmbVariantCombo_->currentData().toInt());
}

core::R84BiosMbTransport R9D03RwDebugPanel::selectedBiosMbTransport() const {
    if (!biosMbTransportCombo_) return core::R84BiosMbTransport::Msr607_608;
    return static_cast<core::R84BiosMbTransport>(biosMbTransportCombo_->currentData().toInt());
}

bool R9D03RwDebugPanel::confirmWrite(const QString &operation, const QString &details) {
    return r9ConfirmHardwareWrite(
        this,
        QStringLiteral("Confirm Hardware Write: ") + operation,
        details,
        ctx_.suppressDialogs,
        defaultConfirmWhenSuppressed_,
        confirmHook_);
}

void R9D03RwDebugPanel::setStatus(const QString &text, int errorCode) {
    lastError_ = errorCode;
    lastStatusText_ = text;
    r9SetStatusBanner(statusBanner_, text, errorCode != 0);
}

void R9D03RwDebugPanel::appendHistory(const QString &operation,
                                      const QString &target,
                                      const QString &requestSummary,
                                      const QString &resultSummary,
                                      int errorCode) {
    if (!historyTable_) return;
    while (historyTable_->rowCount() >= kMaxHistoryRows) {
        historyTable_->removeRow(0);
    }
    const int row = historyTable_->rowCount();
    historyTable_->insertRow(row);
    const QString ts = QDateTime::currentDateTime().toString(Qt::ISODate);
    const QString statusStr = (errorCode == 0)
        ? QStringLiteral("OK")
        : ((errorCode == -ECANCELED)
            ? QStringLiteral("CANCELLED")
            : QStringLiteral("ERR (%1)").arg(errorCode));

    historyTable_->setItem(row, 0, new QTableWidgetItem(ts));
    historyTable_->setItem(row, 1, new QTableWidgetItem(operation));
    historyTable_->setItem(row, 2, new QTableWidgetItem(target));
    historyTable_->setItem(row, 3, new QTableWidgetItem(requestSummary));
    historyTable_->setItem(row, 4, new QTableWidgetItem(resultSummary));
    historyTable_->setItem(row, 5, new QTableWidgetItem(statusStr));
}

// ============================================================================
// 1. MSR Operations (`msr-read`, `msr-write`)
// ============================================================================

int R9D03RwDebugPanel::executeMsrRead(bool fromPoll) {
    if (!ctx_.transports.hasLowLevel()) {
        const QString msg = QStringLiteral("msr-read failed: no live low-level hardware transport bound");
        setStatus(msg, -ENODEV);
        appendHistory(QStringLiteral("msr-read"), QStringLiteral("MSR"), QString(), msg, -ENODEV);
        return -ENODEV;
    }

    std::vector<unsigned> cores;
    QString coreErr;
    if (!parseCoreCpuList(cores, coreErr)) {
        setStatus(QStringLiteral("msr-read: ") + coreErr, -EINVAL);
        appendHistory(QStringLiteral("msr-read"), QStringLiteral("MSR"), QString(), coreErr, -EINVAL);
        return -EINVAL;
    }
    if (cores != coreLogicalIds_) {
        coreLogicalIds_ = cores;
        rebuildCoreCombos();
    }

    const std::string msrHex = msrAddrEdit_ ? msrAddrEdit_->text().trimmed().toStdString() : std::string();
    const int comboIdx = msrCoreCombo_ ? msrCoreCombo_->currentIndex() : 0;

    core::R84RwMsrController ctl(*ctx_.transports.lowLevel, coreLogicalIds_,
                                 core::R84S01Mode::SafeHardwareWrite);
    const core::R84S01Status st = ctl.startRead(msrHex, comboIdx);
    if (st.error != 0) {
        ctl.close();
        const QString msg = QStringLiteral("msr-read: ") + formatErrText(st.error, st.detail);
        setStatus(msg, st.error);
        appendHistory(QStringLiteral("msr-read"), QString::fromStdString(msrHex),
                      QStringLiteral("combo=%1").arg(comboIdx), msg, st.error);
        return st.error;
    }

    const core::R84RwMsrRefreshResult ref = ctl.refresh(comboIdx);
    ctl.close();

    if (msrOutput_) {
        msrOutput_->setPlainText(QString::fromStdString(ref.formattedDump));
    }
    if (!fromPoll && ref.autoFilled) {
        if (msrEdxEdit_) msrEdxEdit_->setText(QString::fromStdString(ref.autoFillEdxHex));
        if (msrEaxEdit_) msrEaxEdit_->setText(QString::fromStdString(ref.autoFillEaxHex));
    }

    const QString target = QStringLiteral("MSR %1 (combo=%2)")
        .arg(qHexUpper(ref.msrAddress, 8u)).arg(comboIdx);
    if (ref.status.error != 0) {
        const QString msg = QStringLiteral("msr-read failed: ") +
                            formatErrText(ref.status.error, ref.status.detail);
        setStatus(msg, ref.status.error);
        appendHistory(QStringLiteral("msr-read"), target, QStringLiteral("read"), msg, ref.status.error);
        return ref.status.error;
    }

    const QString summary = QStringLiteral("cores=%1 EDX=0x%2 EAX=0x%3")
        .arg(ref.coresReadCount)
        .arg(QString::fromStdString(ref.autoFillEdxHex))
        .arg(QString::fromStdString(ref.autoFillEaxHex));
    setStatus(QStringLiteral("msr-read OK: ") + target + QStringLiteral(" -> ") + summary, 0);
    appendHistory(QStringLiteral("msr-read"), target, QStringLiteral("read"), summary, 0);
    return 0;
}

int R9D03RwDebugPanel::executeMsrWrite() {
    if (!ctx_.transports.hasLowLevel()) {
        const QString msg = QStringLiteral("msr-write failed: no live low-level hardware transport bound");
        setStatus(msg, -ENODEV);
        appendHistory(QStringLiteral("msr-write"), QStringLiteral("MSR"), QString(), msg, -ENODEV);
        return -ENODEV;
    }

    std::vector<unsigned> cores;
    QString coreErr;
    if (!parseCoreCpuList(cores, coreErr)) {
        setStatus(QStringLiteral("msr-write: ") + coreErr, -EINVAL);
        appendHistory(QStringLiteral("msr-write"), QStringLiteral("MSR"), QString(), coreErr, -EINVAL);
        return -EINVAL;
    }
    if (cores != coreLogicalIds_) {
        coreLogicalIds_ = cores;
        rebuildCoreCombos();
    }

    const std::string msrHex = msrAddrEdit_ ? msrAddrEdit_->text().trimmed().toStdString() : std::string();
    const std::string edxHex = msrEdxEdit_ ? msrEdxEdit_->text().trimmed().toStdString() : std::string();
    const std::string eaxHex = msrEaxEdit_ ? msrEaxEdit_->text().trimmed().toStdString() : std::string();
    const int comboIdx = msrCoreCombo_ ? msrCoreCombo_->currentIndex() : 0;

    std::uint64_t msrVal = 0, edxVal = 0, eaxVal = 0;
    int vrc = core::r84ParseHexStrict(msrHex, msrVal, 0xFFFFFFFFu);
    if (vrc == 0) vrc = core::r84ParseHexStrict(edxHex, edxVal, 0xFFFFFFFFu);
    if (vrc == 0) vrc = core::r84ParseHexStrict(eaxHex, eaxVal, 0xFFFFFFFFu);
    if (vrc != 0) {
        const QString msg = QStringLiteral("msr-write rejected: MSR/EDX/EAX must be valid 32-bit hex values");
        setStatus(msg, vrc);
        appendHistory(QStringLiteral("msr-write"), QString::fromStdString(msrHex),
                      QStringLiteral("EDX=%1 EAX=%2").arg(QString::fromStdString(edxHex),
                                                          QString::fromStdString(eaxHex)),
                      msg, vrc);
        return vrc;
    }

    const QString target = QStringLiteral("MSR %1 (combo=%2)").arg(qHexUpper(msrVal, 8u)).arg(comboIdx);
    const QString reqText = QStringLiteral("EDX=%1 EAX=%2").arg(qHexUpper(edxVal, 8u), qHexUpper(eaxVal, 8u));
    if (!confirmWrite(QStringLiteral("msr-write"),
                      QStringLiteral("Write %1 to %2?").arg(reqText, target))) {
        const QString msg = QStringLiteral("msr-write cancelled by user (no hardware write performed)");
        setStatus(msg, -ECANCELED);
        appendHistory(QStringLiteral("msr-write"), target, reqText, msg, -ECANCELED);
        return -ECANCELED;
    }

    core::R84RwMsrController ctl(*ctx_.transports.lowLevel, coreLogicalIds_,
                                 core::R84S01Mode::SafeHardwareWrite);
    const core::R84RwMsrWriteResult wr = ctl.write(msrHex, edxHex, eaxHex, comboIdx);
    ctl.close();

    if (wr.status.error != 0) {
        const QString msg = QStringLiteral("msr-write failed: ") +
                            formatErrText(wr.status.error, wr.status.detail);
        if (msrOutput_) msrOutput_->setPlainText(msg);
        setStatus(msg, wr.status.error);
        appendHistory(QStringLiteral("msr-write"), target, reqText, msg, wr.status.error);
        return wr.status.error;
    }

    const QString summary = QStringLiteral("Written %1 to %2 core(s)").arg(reqText).arg(wr.coresWritten);
    if (msrOutput_) msrOutput_->setPlainText(target + QStringLiteral(": ") + summary);
    setStatus(QStringLiteral("msr-write OK: ") + summary, 0);
    appendHistory(QStringLiteral("msr-write"), target, reqText, summary, 0);
    return 0;
}

// ============================================================================
// 2. I/O Port Operations (`io-read`, `io-write`, 1 / 2 / 4 bytes)
// ============================================================================

int R9D03RwDebugPanel::executeIoRead(bool fromPoll) {
    if (!ctx_.transports.hasLowLevel()) {
        const QString msg = QStringLiteral("io-read failed: no live low-level hardware transport bound");
        setStatus(msg, -ENODEV);
        appendHistory(QStringLiteral("io-read"), QStringLiteral("IO"), QString(), msg, -ENODEV);
        return -ENODEV;
    }

    const std::string portHex = ioPortEdit_ ? ioPortEdit_->text().trimmed().toStdString() : std::string();
    const int width = ioWidthCombo_ ? ioWidthCombo_->currentData().toInt() : 2;
    const bool scan256 = ioRangeScanCheck_ && ioRangeScanCheck_->isChecked();

    if (width == 1 || width == 2) {
        core::R84RwIoPortConfig cfg;
        cfg.mode = core::R84S01Mode::SafeHardwareWrite;
        cfg.allowRangeScan256 = scan256;
        const core::R84IoWidth ioWidth = (width == 1) ? core::R84IoWidth::Byte : core::R84IoWidth::Word;

        core::R84RwIoPortController ctl(*ctx_.transports.lowLevel, cfg);
        const core::R84S01Status st = ctl.startRead(portHex, ioWidth);
        if (st.error != 0) {
            ctl.close();
            const QString msg = QStringLiteral("io-read: ") + formatErrText(st.error, st.detail);
            setStatus(msg, st.error);
            appendHistory(QStringLiteral("io-read"), QString::fromStdString(portHex),
                          QStringLiteral("width=%1B").arg(width), msg, st.error);
            return st.error;
        }

        const core::R84RwIoPortRefreshResult ref = ctl.refresh(ioWidth);
        ctl.close();
        if (ioOutput_) ioOutput_->setPlainText(QString::fromStdString(ref.formattedDump));
        if (ref.status.error != 0) {
            const QString msg = QStringLiteral("io-read failed: ") +
                                formatErrText(ref.status.error, ref.status.detail);
            setStatus(msg, ref.status.error);
            appendHistory(QStringLiteral("io-read"), qHexUpper(ref.basePort, 4u),
                          QStringLiteral("width=%1B").arg(width), msg, ref.status.error);
            return ref.status.error;
        }

        if (!fromPoll && ref.autoFilled && ioValueEdit_) {
            ioValueEdit_->setText(QString::fromStdString(ref.autoFillValueHex));
        }
        const QString target = QStringLiteral("Port %1 (%2B)").arg(qHexUpper(ref.basePort, 4u)).arg(width);
        const QString summary = QStringLiteral("val=0x%1 (reads=%2)")
            .arg(QString::fromStdString(ref.autoFillValueHex)).arg(ref.portsReadCount);
        setStatus(QStringLiteral("io-read OK: ") + target + QStringLiteral(" -> ") + summary, 0);
        appendHistory(QStringLiteral("io-read"), target,
                      scan256 ? QStringLiteral("scan256") : QStringLiteral("single"), summary, 0);
        return 0;
    }

    // 4-byte (32-bit DWORD) I/O port read directly via R8LowLevelBus with wraparound guard
    std::uint64_t portVal = 0;
    const int prc = core::r84ParseHexStrict(portHex, portVal, 0xFFFFu);
    if (prc != 0) {
        const QString msg = QStringLiteral("io-read rejected: invalid 16-bit I/O port address");
        setStatus(msg, prc);
        appendHistory(QStringLiteral("io-read"), QString::fromStdString(portHex),
                      QStringLiteral("width=4B"), msg, prc);
        return prc;
    }
    if (portVal > 0xFFFCu) {
        const QString msg = QStringLiteral("io-read rejected: 32-bit I/O access crosses 16-bit port boundary");
        setStatus(msg, -ERANGE);
        appendHistory(QStringLiteral("io-read"), qHexUpper(portVal, 4u),
                      QStringLiteral("width=4B"), msg, -ERANGE);
        return -ERANGE;
    }
    if (scan256 && portVal > 0xFF00u) {
        const QString msg = QStringLiteral("io-read rejected: 256-byte scan requires base port <= 0xFF00");
        setStatus(msg, -ERANGE);
        appendHistory(QStringLiteral("io-read"), qHexUpper(portVal, 4u),
                      QStringLiteral("width=4B scan256"), msg, -ERANGE);
        return -ERANGE;
    }

    const std::uint16_t basePort = static_cast<std::uint16_t>(portVal);
    if (!scan256) {
        std::uint32_t raw = 0;
        const int rc = ctx_.transports.lowLevel->ioRead(basePort, 4, raw);
        if (rc != 0) {
            const QString msg = QStringLiteral("io-read (4B) failed: ") + formatErrText(rc);
            setStatus(msg, rc);
            appendHistory(QStringLiteral("io-read"), qHexUpper(basePort, 4u),
                          QStringLiteral("width=4B"), msg, rc);
            return rc;
        }
        const QString valHex = QString::fromStdString(core::r84FormatHexUpper(raw, 8u));
        if (ioOutput_) {
            ioOutput_->setPlainText(
                QStringLiteral("Port %1 (4B) = 0x%2\n").arg(qHexUpper(basePort, 4u), valHex));
        }
        if (!fromPoll && ioValueEdit_) ioValueEdit_->setText(valHex);
        const QString target = QStringLiteral("Port %1 (4B)").arg(qHexUpper(basePort, 4u));
        const QString summary = QStringLiteral("val=0x%1 (reads=1)").arg(valHex);
        setStatus(QStringLiteral("io-read OK: ") + target + QStringLiteral(" -> ") + summary, 0);
        appendHistory(QStringLiteral("io-read"), target, QStringLiteral("single"), summary, 0);
        return 0;
    }

    std::vector<std::uint32_t> dwords(64u, 0u);
    for (unsigned i = 0; i < 64u; ++i) {
        std::uint32_t raw = 0;
        const int rc = ctx_.transports.lowLevel->ioRead(static_cast<std::uint16_t>(basePort + i * 4u), 4, raw);
        if (rc != 0) {
            const QString msg = QStringLiteral("io-read (4B scan) failed: ") + formatErrText(rc);
            setStatus(msg, rc);
            appendHistory(QStringLiteral("io-read"), qHexUpper(basePort, 4u),
                          QStringLiteral("width=4B scan256"), msg, rc);
            return rc;
        }
        dwords[i] = raw;
    }
    const QString firstHex = QString::fromStdString(core::r84FormatHexUpper(dwords[0], 8u));
    if (ioOutput_) ioOutput_->setPlainText(QString::fromStdString(formatDwordGrid64(basePort, dwords)));
    if (!fromPoll && ioValueEdit_) ioValueEdit_->setText(firstHex);
    const QString target = QStringLiteral("Port %1 (4B)").arg(qHexUpper(basePort, 4u));
    const QString summary = QStringLiteral("val=0x%1 (reads=64)").arg(firstHex);
    setStatus(QStringLiteral("io-read OK: ") + target + QStringLiteral(" -> ") + summary, 0);
    appendHistory(QStringLiteral("io-read"), target, QStringLiteral("scan256"), summary, 0);
    return 0;
}

int R9D03RwDebugPanel::executeIoWrite() {
    if (!ctx_.transports.hasLowLevel()) {
        const QString msg = QStringLiteral("io-write failed: no live low-level hardware transport bound");
        setStatus(msg, -ENODEV);
        appendHistory(QStringLiteral("io-write"), QStringLiteral("IO"), QString(), msg, -ENODEV);
        return -ENODEV;
    }

    const std::string portHex = ioPortEdit_ ? ioPortEdit_->text().trimmed().toStdString() : std::string();
    const std::string valueHex = ioValueEdit_ ? ioValueEdit_->text().trimmed().toStdString() : std::string();
    const int width = ioWidthCombo_ ? ioWidthCombo_->currentData().toInt() : 2;
    const std::uint64_t maxVal = maxValueForWidthBytes(width);
    if (maxVal == 0u || width > 4) {
        const QString msg = QStringLiteral("io-write rejected: unsupported I/O width %1").arg(width);
        setStatus(msg, -EINVAL);
        return -EINVAL;
    }

    std::uint64_t portVal = 0, dataVal = 0;
    int rc = core::r84ParseHexStrict(portHex, portVal, 0xFFFFu);
    if (rc != 0) {
        const QString msg = QStringLiteral("io-write rejected: invalid 16-bit I/O port address");
        setStatus(msg, rc);
        appendHistory(QStringLiteral("io-write"), QString::fromStdString(portHex),
                      QString::fromStdString(valueHex), msg, rc);
        return rc;
    }
    if (portVal + static_cast<std::uint64_t>(width) > 0x10000u) {
        const QString msg = QStringLiteral("io-write rejected: %1-byte write at %2 crosses 16-bit I/O space")
            .arg(width).arg(qHexUpper(portVal, 4u));
        setStatus(msg, -ERANGE);
        appendHistory(QStringLiteral("io-write"), qHexUpper(portVal, 4u),
                      QString::fromStdString(valueHex), msg, -ERANGE);
        return -ERANGE;
    }
    rc = core::r84ParseHexStrict(valueHex, dataVal, maxVal);
    if (rc != 0) {
        const QString msg = QStringLiteral("io-write rejected: value out of range for %1-byte width").arg(width);
        setStatus(msg, rc);
        appendHistory(QStringLiteral("io-write"), qHexUpper(portVal, 4u),
                      QString::fromStdString(valueHex), msg, rc);
        return rc;
    }

    const QString target = QStringLiteral("Port %1 (%2B)").arg(qHexUpper(portVal, 4u)).arg(width);
    const QString valFormatted = qHexUpper(dataVal, hexDigitsForWidthBytes(width));
    if (!confirmWrite(QStringLiteral("io-write"),
                      QStringLiteral("Write %1 to %2?").arg(valFormatted, target))) {
        const QString msg = QStringLiteral("io-write cancelled by user (no hardware write performed)");
        setStatus(msg, -ECANCELED);
        appendHistory(QStringLiteral("io-write"), target, valFormatted, msg, -ECANCELED);
        return -ECANCELED;
    }

    if (width == 1 || width == 2) {
        core::R84RwIoPortConfig cfg;
        cfg.mode = core::R84S01Mode::SafeHardwareWrite;
        core::R84RwIoPortController ctl(*ctx_.transports.lowLevel, cfg);
        const core::R84IoWidth ioWidth = (width == 1) ? core::R84IoWidth::Byte : core::R84IoWidth::Word;
        const core::R84RwIoPortWriteResult wr = ctl.write(portHex, valueHex, ioWidth);
        ctl.close();
        if (wr.status.error != 0) {
            const QString msg = QStringLiteral("io-write failed: ") +
                                formatErrText(wr.status.error, wr.status.detail);
            if (ioOutput_) ioOutput_->setPlainText(msg);
            setStatus(msg, wr.status.error);
            appendHistory(QStringLiteral("io-write"), target, valFormatted, msg, wr.status.error);
            return wr.status.error;
        }
    } else {
        const int wrc = ctx_.transports.lowLevel->ioWrite(
            static_cast<std::uint16_t>(portVal), 4, static_cast<std::uint32_t>(dataVal));
        if (wrc != 0) {
            const QString msg = QStringLiteral("io-write (4B) failed: ") + formatErrText(wrc);
            if (ioOutput_) ioOutput_->setPlainText(msg);
            setStatus(msg, wrc);
            appendHistory(QStringLiteral("io-write"), target, valFormatted, msg, wrc);
            return wrc;
        }
    }

    const QString summary = QStringLiteral("Written %1").arg(valFormatted);
    if (ioOutput_) ioOutput_->setPlainText(target + QStringLiteral(": ") + summary);
    setStatus(QStringLiteral("io-write OK: ") + target + QStringLiteral(" <- ") + valFormatted, 0);
    appendHistory(QStringLiteral("io-write"), target, valFormatted, summary, 0);
    return 0;
}

// ============================================================================
// 3. PCI Configuration Space Operations (`pci-read`, `pci-write`, 0..0xFFF)
// ============================================================================

int R9D03RwDebugPanel::executePciRead(bool fromPoll) {
    if (!ctx_.transports.hasLowLevel()) {
        const QString msg = QStringLiteral("pci-read failed: no live low-level hardware transport bound");
        setStatus(msg, -ENODEV);
        appendHistory(QStringLiteral("pci-read"), QStringLiteral("PCI"), QString(), msg, -ENODEV);
        return -ENODEV;
    }

    core::R84PciDeviceEntry dev;
    QString bdfErr;
    if (!resolvePciTarget(dev, bdfErr)) {
        setStatus(QStringLiteral("pci-read: ") + bdfErr, -EINVAL);
        appendHistory(QStringLiteral("pci-read"), QStringLiteral("PCI"), QString(), bdfErr, -EINVAL);
        return -EINVAL;
    }

    const bool allow4k = pciExtended4kCheck_ && pciExtended4kCheck_->isChecked();
    const std::uint64_t maxSpace = allow4k ? 0x1000u : 0x0100u;
    const int width = pciWidthCombo_ ? pciWidthCombo_->currentData().toInt() : 4;
    if (width != 1 && width != 2 && width != 4) {
        const QString msg = QStringLiteral("pci-read rejected: unsupported PCI width %1").arg(width);
        setStatus(msg, -EINVAL);
        return -EINVAL;
    }
    const bool dump256 = pciDump256Check_ && pciDump256Check_->isChecked();
    const std::string offHex = pciOffsetEdit_ ? pciOffsetEdit_->text().trimmed().toStdString() : std::string();

    std::uint64_t offVal = 0;
    const int orc = core::r84ParseHexStrict(offHex, offVal, maxSpace - 1u);
    if (orc != 0 || offVal + static_cast<std::uint64_t>(width) > maxSpace) {
        const int err = (orc == -EINVAL) ? -EINVAL : -ERANGE;
        const QString msg = allow4k
            ? QStringLiteral("pci-read rejected: offset must be within 0x000..0xFFF for selected width")
            : QStringLiteral("pci-read rejected: legacy PCI offset must be within 0x00..0xFF for selected width");
        setStatus(msg, err);
        appendHistory(QStringLiteral("pci-read"), QString::fromStdString(offHex),
                      QStringLiteral("width=%1B").arg(width), msg, err);
        return err;
    }
    if ((offVal & static_cast<std::uint64_t>(width - 1)) != 0u) {
        const QString msg = QStringLiteral("pci-read rejected: offset %1 must be %2-byte aligned")
            .arg(qHexUpper(offVal, 3u)).arg(width);
        setStatus(msg, -EINVAL);
        appendHistory(QStringLiteral("pci-read"), qHexUpper(offVal, 3u),
                      QStringLiteral("width=%1B").arg(width), msg, -EINVAL);
        return -EINVAL;
    }

    const QString bdfText = QStringLiteral("0000:%1:%2.%3+%4 (%5B)")
        .arg(QString::fromStdString(core::r84FormatHexUpper(dev.bus, 2u)))
        .arg(QString::fromStdString(core::r84FormatHexUpper(dev.device, 2u)))
        .arg(QString::fromStdString(core::r84FormatHexUpper(dev.function, 1u)))
        .arg(qHexUpper(offVal, allow4k ? 3u : 2u))
        .arg(width);

    if (width == 4 && dump256) {
        core::R84RwPciConfig cfg;
        cfg.mode = core::R84S01Mode::SafeHardwareWrite;
        cfg.allowExtendedConfig4k = allow4k;
        std::vector<core::R84PciDeviceEntry> single(1u, dev);

        core::R84RwPciController ctl(*ctx_.transports.lowLevel, single, cfg);
        const std::uint16_t winBase = static_cast<std::uint16_t>(offVal & 0xFF00u);
        const core::R84RwPciRefreshResult ref = ctl.refresh(0, winBase);
        ctl.close();

        if (ref.status.error != 0) {
            const QString msg = QStringLiteral("pci-read failed: ") +
                                formatErrText(ref.status.error, ref.status.detail);
            if (pciOutput_) pciOutput_->setPlainText(msg);
            setStatus(msg, ref.status.error);
            appendHistory(QStringLiteral("pci-read"), bdfText, QStringLiteral("window256"), msg, ref.status.error);
            return ref.status.error;
        }

        const unsigned dwordIdx = static_cast<unsigned>((offVal - winBase) / 4u);
        const std::uint32_t regVal = ref.dwords[dwordIdx];
        const QString valHex = QString::fromStdString(core::r84FormatHexUpper(regVal, 8u));
        if (pciOutput_) {
            pciOutput_->setPlainText(
                QStringLiteral("%1 window base %2 (target = 0x%3)\n%4")
                    .arg(bdfText, qHexUpper(winBase, 3u), valHex,
                         QString::fromStdString(ref.formattedDump)));
        }
        if (!fromPoll && pciValueEdit_) pciValueEdit_->setText(valHex);
        const QString summary = QStringLiteral("val=0x%1 (dwords=%2)").arg(valHex).arg(ref.dwordsRead);
        setStatus(QStringLiteral("pci-read OK: ") + bdfText + QStringLiteral(" -> ") + summary, 0);
        appendHistory(QStringLiteral("pci-read"), bdfText, QStringLiteral("window256"), summary, 0);
        return 0;
    }

    std::uint32_t raw = 0;
    const int rc = ctx_.transports.lowLevel->pciRead(
        dev.bus, dev.device, dev.function, static_cast<std::uint16_t>(offVal), width, raw);
    if (rc != 0) {
        const QString msg = QStringLiteral("pci-read failed: ") + formatErrText(rc);
        if (pciOutput_) pciOutput_->setPlainText(msg);
        setStatus(msg, rc);
        appendHistory(QStringLiteral("pci-read"), bdfText, QStringLiteral("single"), msg, rc);
        return rc;
    }
    raw &= static_cast<std::uint32_t>(maxValueForWidthBytes(width));
    const QString valHex = QString::fromStdString(core::r84FormatHexUpper(raw, hexDigitsForWidthBytes(width)));
    if (pciOutput_) {
        pciOutput_->setPlainText(QStringLiteral("%1 = 0x%2\n").arg(bdfText, valHex));
    }
    if (!fromPoll && pciValueEdit_) pciValueEdit_->setText(valHex);
    const QString summary = QStringLiteral("val=0x%1").arg(valHex);
    setStatus(QStringLiteral("pci-read OK: ") + bdfText + QStringLiteral(" -> ") + summary, 0);
    appendHistory(QStringLiteral("pci-read"), bdfText, QStringLiteral("single"), summary, 0);
    return 0;
}

int R9D03RwDebugPanel::executePciWrite() {
    if (!ctx_.transports.hasLowLevel()) {
        const QString msg = QStringLiteral("pci-write failed: no live low-level hardware transport bound");
        setStatus(msg, -ENODEV);
        appendHistory(QStringLiteral("pci-write"), QStringLiteral("PCI"), QString(), msg, -ENODEV);
        return -ENODEV;
    }

    core::R84PciDeviceEntry dev;
    QString bdfErr;
    if (!resolvePciTarget(dev, bdfErr)) {
        setStatus(QStringLiteral("pci-write: ") + bdfErr, -EINVAL);
        appendHistory(QStringLiteral("pci-write"), QStringLiteral("PCI"), QString(), bdfErr, -EINVAL);
        return -EINVAL;
    }

    const bool allow4k = pciExtended4kCheck_ && pciExtended4kCheck_->isChecked();
    const std::uint64_t maxSpace = allow4k ? 0x1000u : 0x0100u;
    const int width = pciWidthCombo_ ? pciWidthCombo_->currentData().toInt() : 4;
    if (width != 1 && width != 2 && width != 4) {
        const QString msg = QStringLiteral("pci-write rejected: unsupported PCI width %1").arg(width);
        setStatus(msg, -EINVAL);
        return -EINVAL;
    }
    const std::uint64_t maxVal = maxValueForWidthBytes(width);
    const std::string offHex = pciOffsetEdit_ ? pciOffsetEdit_->text().trimmed().toStdString() : std::string();
    const std::string valHex = pciValueEdit_ ? pciValueEdit_->text().trimmed().toStdString() : std::string();

    std::uint64_t offVal = 0, dataVal = 0;
    const int orc = core::r84ParseHexStrict(offHex, offVal, maxSpace - 1u);
    if (orc != 0 || offVal + static_cast<std::uint64_t>(width) > maxSpace) {
        const int err = (orc == -EINVAL) ? -EINVAL : -ERANGE;
        const QString msg = allow4k
            ? QStringLiteral("pci-write rejected: offset out of range (0x000..0xFFF)")
            : QStringLiteral("pci-write rejected: legacy PCI offset out of range (0x00..0xFF)");
        setStatus(msg, err);
        appendHistory(QStringLiteral("pci-write"), QString::fromStdString(offHex),
                      QString::fromStdString(valHex), msg, err);
        return err;
    }
    if ((offVal & static_cast<std::uint64_t>(width - 1)) != 0u) {
        const QString msg = QStringLiteral("pci-write rejected: offset %1 must be %2-byte aligned")
            .arg(qHexUpper(offVal, 3u)).arg(width);
        setStatus(msg, -EINVAL);
        appendHistory(QStringLiteral("pci-write"), qHexUpper(offVal, 3u),
                      QString::fromStdString(valHex), msg, -EINVAL);
        return -EINVAL;
    }
    const int vrc = core::r84ParseHexStrict(valHex, dataVal, maxVal);
    if (vrc != 0) {
        const QString msg = QStringLiteral("pci-write rejected: value out of range for %1-byte width").arg(width);
        setStatus(msg, vrc);
        appendHistory(QStringLiteral("pci-write"), qHexUpper(offVal, 3u),
                      QString::fromStdString(valHex), msg, vrc);
        return vrc;
    }

    const QString target = QStringLiteral("PCI 0000:%1:%2.%3+%4 (%5B)")
        .arg(QString::fromStdString(core::r84FormatHexUpper(dev.bus, 2u)))
        .arg(QString::fromStdString(core::r84FormatHexUpper(dev.device, 2u)))
        .arg(QString::fromStdString(core::r84FormatHexUpper(dev.function, 1u)))
        .arg(qHexUpper(offVal, allow4k ? 3u : 2u))
        .arg(width);
    const QString valFormatted = qHexUpper(dataVal, hexDigitsForWidthBytes(width));

    if (!confirmWrite(QStringLiteral("pci-write"),
                      QStringLiteral("Write %1 to %2?").arg(valFormatted, target))) {
        const QString msg = QStringLiteral("pci-write cancelled by user (no hardware write performed)");
        setStatus(msg, -ECANCELED);
        appendHistory(QStringLiteral("pci-write"), target, valFormatted, msg, -ECANCELED);
        return -ECANCELED;
    }

    if (width == 4) {
        core::R84RwPciConfig cfg;
        cfg.mode = core::R84S01Mode::SafeHardwareWrite;
        cfg.allowExtendedConfig4k = allow4k;
        std::vector<core::R84PciDeviceEntry> single(1u, dev);

        core::R84RwPciController ctl(*ctx_.transports.lowLevel, single, cfg);
        const core::R84RwPciWriteResult wr = ctl.write(0, offHex, valHex);
        ctl.close();
        if (wr.status.error != 0) {
            const QString msg = QStringLiteral("pci-write failed: ") +
                                formatErrText(wr.status.error, wr.status.detail);
            if (pciOutput_) pciOutput_->setPlainText(msg);
            setStatus(msg, wr.status.error);
            appendHistory(QStringLiteral("pci-write"), target, valFormatted, msg, wr.status.error);
            return wr.status.error;
        }
    } else {
        const int wrc = ctx_.transports.lowLevel->pciWrite(
            dev.bus, dev.device, dev.function,
            static_cast<std::uint16_t>(offVal), width, static_cast<std::uint32_t>(dataVal));
        if (wrc != 0) {
            const QString msg = QStringLiteral("pci-write failed: ") + formatErrText(wrc);
            if (pciOutput_) pciOutput_->setPlainText(msg);
            setStatus(msg, wrc);
            appendHistory(QStringLiteral("pci-write"), target, valFormatted, msg, wrc);
            return wrc;
        }
    }

    const QString summary = QStringLiteral("Written %1").arg(valFormatted);
    if (pciOutput_) pciOutput_->setPlainText(target + QStringLiteral(": ") + summary);
    setStatus(QStringLiteral("pci-write OK: ") + target + QStringLiteral(" <- ") + valFormatted, 0);
    appendHistory(QStringLiteral("pci-write"), target, valFormatted, summary, 0);
    return 0;
}

// ============================================================================
// 4. Physical Memory / MMIO Operations (`mem-read`, `mem-write`, 1 / 2 / 4 / 8B)
// ============================================================================

int R9D03RwDebugPanel::executeMemRead(bool fromPoll) {
    if (!ctx_.transports.hasLowLevel()) {
        const QString msg = QStringLiteral("mem-read failed: no live low-level hardware transport bound");
        setStatus(msg, -ENODEV);
        appendHistory(QStringLiteral("mem-read"), QStringLiteral("MMIO"), QString(), msg, -ENODEV);
        return -ENODEV;
    }

    const std::string addrHex = memAddrEdit_ ? memAddrEdit_->text().trimmed().toStdString() : std::string();
    const std::string offHex = memOffsetEdit_ ? memOffsetEdit_->text().trimmed().toStdString() : std::string();
    const int width = memWidthCombo_ ? memWidthCombo_->currentData().toInt() : 4;
    if (width != 1 && width != 2 && width != 4 && width != 8) {
        const QString msg = QStringLiteral("mem-read rejected: unsupported MMIO width %1").arg(width);
        setStatus(msg, -EINVAL);
        return -EINVAL;
    }
    const bool allowZero = memAllowZeroCheck_ && memAllowZeroCheck_->isChecked();
    const bool dump256 = memDump256Check_ && memDump256Check_->isChecked();

    std::uint64_t baseAddr = 0, offVal = 0;
    int rc = core::r84ParseHexStrict(addrHex, baseAddr, std::numeric_limits<std::uint64_t>::max());
    if (rc != 0) {
        const QString msg = QStringLiteral("mem-read rejected: invalid 64-bit physical base address");
        setStatus(msg, rc);
        appendHistory(QStringLiteral("mem-read"), QString::fromStdString(addrHex),
                      QStringLiteral("width=%1B").arg(width), msg, rc);
        return rc;
    }
    if (!offHex.empty()) {
        rc = core::r84ParseHexStrict(offHex, offVal, std::numeric_limits<std::uint64_t>::max());
        if (rc != 0) {
            const QString msg = QStringLiteral("mem-read rejected: invalid hex offset");
            setStatus(msg, rc);
            appendHistory(QStringLiteral("mem-read"), qHexUpper(baseAddr, 8u),
                          QString::fromStdString(offHex), msg, rc);
            return rc;
        }
    }
    if (baseAddr > std::numeric_limits<std::uint64_t>::max() - offVal) {
        const QString msg = QStringLiteral("mem-read rejected: base + offset overflows 64-bit address space");
        setStatus(msg, -ERANGE);
        appendHistory(QStringLiteral("mem-read"), qHexUpper(baseAddr, 8u),
                      qHexUpper(offVal, 4u), msg, -ERANGE);
        return -ERANGE;
    }
    const std::uint64_t targetPhys = baseAddr + offVal;
    if (targetPhys == 0u && !allowZero) {
        const QString msg = QStringLiteral("mem-read blocked: physical address 0x0 requires explicit opt-in");
        setStatus(msg, -EACCES);
        appendHistory(QStringLiteral("mem-read"), QStringLiteral("0x00000000"),
                      QStringLiteral("width=%1B").arg(width), msg, -EACCES);
        return -EACCES;
    }
    if ((targetPhys & static_cast<std::uint64_t>(width - 1)) != 0u) {
        const QString msg = QStringLiteral("mem-read rejected: address %1 must be %2-byte aligned")
            .arg(qHexUpper(targetPhys, 8u)).arg(width);
        setStatus(msg, -EINVAL);
        appendHistory(QStringLiteral("mem-read"), qHexUpper(targetPhys, 8u),
                      QStringLiteral("width=%1B").arg(width), msg, -EINVAL);
        return -EINVAL;
    }

    const QString target = QStringLiteral("MMIO %1 (%2B)").arg(qHexUpper(targetPhys, 8u)).arg(width);

    if (width == 4 && dump256 && offVal == 0u) {
        core::R84RwMemoryConfig cfg;
        cfg.mode = core::R84S01Mode::SafeHardwareWrite;
        cfg.allowPhysicalZero = allowZero;

        core::R84RwMemoryController ctl(*ctx_.transports.lowLevel, cfg);
        const core::R84S01Status st = ctl.startRead(addrHex);
        if (st.error != 0) {
            ctl.close();
            const QString msg = QStringLiteral("mem-read: ") + formatErrText(st.error, st.detail);
            setStatus(msg, st.error);
            appendHistory(QStringLiteral("mem-read"), target, QStringLiteral("window256"), msg, st.error);
            return st.error;
        }
        const core::R84RwMemoryRefreshResult ref = ctl.refresh();
        ctl.close();
        if (ref.status.error != 0) {
            const QString msg = QStringLiteral("mem-read failed: ") +
                                formatErrText(ref.status.error, ref.status.detail);
            if (memOutput_) memOutput_->setPlainText(msg);
            setStatus(msg, ref.status.error);
            appendHistory(QStringLiteral("mem-read"), target, QStringLiteral("window256"), msg, ref.status.error);
            return ref.status.error;
        }
        if (memOutput_) memOutput_->setPlainText(QString::fromStdString(ref.formattedDump));
        if (!fromPoll && ref.autoFilled && memValueEdit_) {
            memValueEdit_->setText(QString::fromStdString(ref.autoFillValueHex));
        }
        const QString summary = QStringLiteral("val=0x%1 (dwords=%2)")
            .arg(QString::fromStdString(ref.autoFillValueHex)).arg(ref.dwordsRead);
        setStatus(QStringLiteral("mem-read OK: ") + target + QStringLiteral(" -> ") + summary, 0);
        appendHistory(QStringLiteral("mem-read"), target, QStringLiteral("window256"), summary, 0);
        return 0;
    }

    std::uint64_t raw = 0;
    const int rrc = core::r8MmioRead(*ctx_.transports.lowLevel, baseAddr, offVal, width, raw);
    if (rrc != 0) {
        const QString msg = QStringLiteral("mem-read failed: ") + formatErrText(rrc);
        if (memOutput_) memOutput_->setPlainText(msg);
        setStatus(msg, rrc);
        appendHistory(QStringLiteral("mem-read"), target, QStringLiteral("single"), msg, rrc);
        return rrc;
    }
    raw &= maxValueForWidthBytes(width);
    const QString valHex = QString::fromStdString(core::r84FormatHexUpper(raw, hexDigitsForWidthBytes(width)));
    if (memOutput_) {
        memOutput_->setPlainText(QStringLiteral("%1 = 0x%2\n").arg(target, valHex));
    }
    if (!fromPoll && memValueEdit_) memValueEdit_->setText(valHex);
    const QString summary = QStringLiteral("val=0x%1").arg(valHex);
    setStatus(QStringLiteral("mem-read OK: ") + target + QStringLiteral(" -> ") + summary, 0);
    appendHistory(QStringLiteral("mem-read"), target, QStringLiteral("single"), summary, 0);
    return 0;
}

int R9D03RwDebugPanel::executeMemWrite() {
    if (!ctx_.transports.hasLowLevel()) {
        const QString msg = QStringLiteral("mem-write failed: no live low-level hardware transport bound");
        setStatus(msg, -ENODEV);
        appendHistory(QStringLiteral("mem-write"), QStringLiteral("MMIO"), QString(), msg, -ENODEV);
        return -ENODEV;
    }

    const std::string addrHex = memAddrEdit_ ? memAddrEdit_->text().trimmed().toStdString() : std::string();
    const std::string offHex = memOffsetEdit_ ? memOffsetEdit_->text().trimmed().toStdString() : std::string();
    const std::string valHex = memValueEdit_ ? memValueEdit_->text().trimmed().toStdString() : std::string();
    const int width = memWidthCombo_ ? memWidthCombo_->currentData().toInt() : 4;
    if (width != 1 && width != 2 && width != 4 && width != 8) {
        const QString msg = QStringLiteral("mem-write rejected: unsupported MMIO width %1").arg(width);
        setStatus(msg, -EINVAL);
        return -EINVAL;
    }
    const bool allowZero = memAllowZeroCheck_ && memAllowZeroCheck_->isChecked();
    const std::uint64_t maxVal = maxValueForWidthBytes(width);

    std::uint64_t baseAddr = 0, offVal = 0, dataVal = 0;
    int rc = core::r84ParseHexStrict(addrHex, baseAddr, std::numeric_limits<std::uint64_t>::max());
    if (rc != 0) {
        const QString msg = QStringLiteral("mem-write rejected: invalid 64-bit physical base address");
        setStatus(msg, rc);
        appendHistory(QStringLiteral("mem-write"), QString::fromStdString(addrHex),
                      QString::fromStdString(valHex), msg, rc);
        return rc;
    }
    if (!offHex.empty()) {
        rc = core::r84ParseHexStrict(offHex, offVal, std::numeric_limits<std::uint64_t>::max());
        if (rc != 0) {
            const QString msg = QStringLiteral("mem-write rejected: invalid hex offset");
            setStatus(msg, rc);
            appendHistory(QStringLiteral("mem-write"), qHexUpper(baseAddr, 8u),
                          QString::fromStdString(valHex), msg, rc);
            return rc;
        }
    }
    if (baseAddr > std::numeric_limits<std::uint64_t>::max() - offVal) {
        const QString msg = QStringLiteral("mem-write rejected: base + offset overflows 64-bit address space");
        setStatus(msg, -ERANGE);
        appendHistory(QStringLiteral("mem-write"), qHexUpper(baseAddr, 8u),
                      QString::fromStdString(valHex), msg, -ERANGE);
        return -ERANGE;
    }
    const std::uint64_t targetPhys = baseAddr + offVal;
    if (targetPhys == 0u && !allowZero) {
        const QString msg = QStringLiteral("mem-write blocked: write to physical address 0x0 requires explicit opt-in");
        setStatus(msg, -EACCES);
        appendHistory(QStringLiteral("mem-write"), QStringLiteral("0x00000000"),
                      QString::fromStdString(valHex), msg, -EACCES);
        return -EACCES;
    }
    if ((targetPhys & static_cast<std::uint64_t>(width - 1)) != 0u) {
        const QString msg = QStringLiteral("mem-write rejected: address %1 must be %2-byte aligned")
            .arg(qHexUpper(targetPhys, 8u)).arg(width);
        setStatus(msg, -EINVAL);
        appendHistory(QStringLiteral("mem-write"), qHexUpper(targetPhys, 8u),
                      QString::fromStdString(valHex), msg, -EINVAL);
        return -EINVAL;
    }
    rc = core::r84ParseHexStrict(valHex, dataVal, maxVal);
    if (rc != 0) {
        const QString msg = QStringLiteral("mem-write rejected: value out of range for %1-byte width").arg(width);
        setStatus(msg, rc);
        appendHistory(QStringLiteral("mem-write"), qHexUpper(targetPhys, 8u),
                      QString::fromStdString(valHex), msg, rc);
        return rc;
    }

    const QString target = QStringLiteral("MMIO %1 (%2B)").arg(qHexUpper(targetPhys, 8u)).arg(width);
    const QString valFormatted = qHexUpper(dataVal, hexDigitsForWidthBytes(width));

    if (!confirmWrite(QStringLiteral("mem-write"),
                      QStringLiteral("Write %1 to physical %2?").arg(valFormatted, target))) {
        const QString msg = QStringLiteral("mem-write cancelled by user (no hardware write performed)");
        setStatus(msg, -ECANCELED);
        appendHistory(QStringLiteral("mem-write"), target, valFormatted, msg, -ECANCELED);
        return -ECANCELED;
    }

    if (width == 4 || width == 8) {
        core::R84RwMemoryConfig cfg;
        cfg.mode = core::R84S01Mode::SafeHardwareWrite;
        cfg.allowPhysicalZero = allowZero;

        core::R84RwMemoryController ctl(*ctx_.transports.lowLevel, cfg);
        const core::R84RwMemoryWriteResult wr = ctl.write(
            addrHex, valHex, offHex.empty() ? std::string("0") : offHex, width);
        ctl.close();
        if (wr.status.error != 0) {
            const QString msg = QStringLiteral("mem-write failed: ") +
                                formatErrText(wr.status.error, wr.status.detail);
            if (memOutput_) memOutput_->setPlainText(msg);
            setStatus(msg, wr.status.error);
            appendHistory(QStringLiteral("mem-write"), target, valFormatted, msg, wr.status.error);
            return wr.status.error;
        }
    } else {
        const int wrc = core::r8MmioWrite(*ctx_.transports.lowLevel, baseAddr, offVal, width, dataVal);
        if (wrc != 0) {
            const QString msg = QStringLiteral("mem-write failed: ") + formatErrText(wrc);
            if (memOutput_) memOutput_->setPlainText(msg);
            setStatus(msg, wrc);
            appendHistory(QStringLiteral("mem-write"), target, valFormatted, msg, wrc);
            return wrc;
        }
    }

    const QString summary = QStringLiteral("Written %1").arg(valFormatted);
    if (memOutput_) memOutput_->setPlainText(target + QStringLiteral(": ") + summary);
    setStatus(QStringLiteral("mem-write OK: ") + target + QStringLiteral(" <- ") + valFormatted, 0);
    appendHistory(QStringLiteral("mem-write"), target, valFormatted, summary, 0);
    return 0;
}

// ============================================================================
// 5. EC RAM Operations (`ecram-read`, `ecram-write`, bank + offset)
// ============================================================================

int R9D03RwDebugPanel::executeEcRamRead(bool fromPoll) {
    std::unique_ptr<core::R84BoundedEcPortAdapter> fallbackEc;
    core::R8EcTransport *ec = ctx_.transports.ec.get();
    if (!ec && ctx_.transports.hasLowLevel()) {
        fallbackEc.reset(new core::R84BoundedEcPortAdapter(*ctx_.transports.lowLevel));
        ec = fallbackEc.get();
    }
    if (!ec) {
        const QString msg = QStringLiteral("ecram-read failed: no live EC transport bound");
        setStatus(msg, -ENODEV);
        appendHistory(QStringLiteral("ecram-read"), QStringLiteral("ECRAM"), QString(), msg, -ENODEV);
        return -ENODEV;
    }

    const std::string bankHex = ecBankEdit_ ? ecBankEdit_->text().trimmed().toStdString() : std::string("0");
    const std::string offHex = ecOffsetEdit_ ? ecOffsetEdit_->text().trimmed().toStdString() : std::string("0");

    core::R84RwEcRamController ctl(*ec, core::R84S01Mode::SafeHardwareWrite);
    const core::R84RwEcRamRefreshResult ref = ctl.refresh(bankHex.empty() ? std::string("0") : bankHex,
                                                          offHex.empty() ? std::string("0") : offHex);
    ctl.close();

    const QString target = QStringLiteral("ECRAM Bank %1 Off %2")
        .arg(qHexUpper(ref.bank, 2u),
             QString::fromStdString(offHex.empty() ? std::string("0") : offHex));

    if (ref.status.error != 0) {
        const QString msg = QStringLiteral("ecram-read failed: ") +
                            formatErrText(ref.status.error, ref.status.detail);
        if (ecOutput_) ecOutput_->setPlainText(msg);
        setStatus(msg, ref.status.error);
        appendHistory(QStringLiteral("ecram-read"), target, QStringLiteral("bank256"), msg, ref.status.error);
        return ref.status.error;
    }

    if (ecOutput_) {
        ecOutput_->setPlainText(
            QStringLiteral("Bank %1 (arbitrated=%2, bytes=%3)\n%4")
                .arg(qHexUpper(ref.bank, 2u),
                     ref.arbitrated ? QStringLiteral("true") : QStringLiteral("false"))
                .arg(ref.bytesRead)
                .arg(QString::fromStdString(ref.formattedDump)));
    }
    if (!fromPoll && ref.autoFilled && ecValueEdit_) {
        ecValueEdit_->setText(QString::fromStdString(ref.autoFillValueHex));
    }

    const QString summary = QStringLiteral("val=0x%1 (bytes=%2, arbitrated=%3)")
        .arg(QString::fromStdString(ref.autoFillValueHex))
        .arg(ref.bytesRead)
        .arg(ref.arbitrated ? QStringLiteral("true") : QStringLiteral("false"));
    setStatus(QStringLiteral("ecram-read OK: ") + target + QStringLiteral(" -> ") + summary, 0);
    appendHistory(QStringLiteral("ecram-read"), target, QStringLiteral("bank256"), summary, 0);
    return 0;
}

int R9D03RwDebugPanel::executeEcRamWrite() {
    std::unique_ptr<core::R84BoundedEcPortAdapter> fallbackEc;
    core::R8EcTransport *ec = ctx_.transports.ec.get();
    if (!ec && ctx_.transports.hasLowLevel()) {
        fallbackEc.reset(new core::R84BoundedEcPortAdapter(*ctx_.transports.lowLevel));
        ec = fallbackEc.get();
    }
    if (!ec) {
        const QString msg = QStringLiteral("ecram-write failed: no live EC transport bound");
        setStatus(msg, -ENODEV);
        appendHistory(QStringLiteral("ecram-write"), QStringLiteral("ECRAM"), QString(), msg, -ENODEV);
        return -ENODEV;
    }

    const std::string bankHex = ecBankEdit_ ? ecBankEdit_->text().trimmed().toStdString() : std::string("0");
    const std::string offHex = ecOffsetEdit_ ? ecOffsetEdit_->text().trimmed().toStdString() : std::string();
    const std::string valHex = ecValueEdit_ ? ecValueEdit_->text().trimmed().toStdString() : std::string();

    std::uint64_t bankVal = 0, offVal = 0, dataVal = 0;
    int rc = bankHex.empty() ? 0 : core::r84ParseHexStrict(bankHex, bankVal, 0xFFu);
    if (rc == 0) rc = core::r84ParseHexStrict(offHex, offVal, 0xFFu);
    if (rc == 0) rc = core::r84ParseHexStrict(valHex, dataVal, 0xFFu);
    if (rc != 0) {
        const QString msg = QStringLiteral("ecram-write rejected: bank, offset, and value must be in 0x00..0xFF");
        setStatus(msg, rc);
        appendHistory(QStringLiteral("ecram-write"), QStringLiteral("ECRAM"),
                      QStringLiteral("bank=%1 off=%2 val=%3")
                          .arg(QString::fromStdString(bankHex),
                               QString::fromStdString(offHex),
                               QString::fromStdString(valHex)),
                      msg, rc);
        return rc;
    }

    const QString target = QStringLiteral("ECRAM Bank %1 Off %2")
        .arg(qHexUpper(bankVal, 2u), qHexUpper(offVal, 2u));
    const QString valFormatted = qHexUpper(dataVal, 2u);

    if (!confirmWrite(QStringLiteral("ecram-write"),
                      QStringLiteral("Write byte %1 to %2 (with EC arbitration)?").arg(valFormatted, target))) {
        const QString msg = QStringLiteral("ecram-write cancelled by user (no hardware write performed)");
        setStatus(msg, -ECANCELED);
        appendHistory(QStringLiteral("ecram-write"), target, valFormatted, msg, -ECANCELED);
        return -ECANCELED;
    }

    core::R84RwEcRamController ctl(*ec, core::R84S01Mode::SafeHardwareWrite);
    const core::R84RwEcRamWriteResult wr = ctl.write(bankHex, offHex, valHex);
    ctl.close();

    if (wr.status.error != 0) {
        const QString msg = QStringLiteral("ecram-write failed: ") +
                            formatErrText(wr.status.error, wr.status.detail);
        if (ecOutput_) ecOutput_->setPlainText(msg);
        setStatus(msg, wr.status.error);
        appendHistory(QStringLiteral("ecram-write"), target, valFormatted, msg, wr.status.error);
        return wr.status.error;
    }

    const QString summary = QStringLiteral("Written %1 (arbitrated=%2)")
        .arg(valFormatted, wr.arbitrated ? QStringLiteral("true") : QStringLiteral("false"));
    if (ecOutput_) ecOutput_->setPlainText(target + QStringLiteral(": ") + summary);
    setStatus(QStringLiteral("ecram-write OK: ") + target + QStringLiteral(" <- ") + valFormatted, 0);
    appendHistory(QStringLiteral("ecram-write"), target, valFormatted, summary, 0);
    return 0;
}

// ============================================================================
// 6 & 7. OC Mailbox Operations (`ocmb-read`, `ocmb-write`: rw_ocmb + rw_ocmb_gnr)
// ============================================================================

int R9D03RwDebugPanel::executeOcmbRead(bool fromPoll) {
    if (!ctx_.transports.hasLowLevel()) {
        const QString msg = QStringLiteral("ocmb-read failed: no live low-level hardware transport bound");
        setStatus(msg, -ENODEV);
        appendHistory(QStringLiteral("ocmb-read"), QStringLiteral("OCMB"), QString(), msg, -ENODEV);
        return -ENODEV;
    }

    std::string cpuVendor;
    if (core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor) != 0) {
        const QString vendorText = cpuVendor.empty()
            ? QStringLiteral("non-Intel")
            : QString::fromStdString(cpuVendor);
        const QString msg = QStringLiteral("ocmb-read refused (-19 / -ENODEV): Intel-only OC Mailbox on non-Intel host (%1)")
            .arg(vendorText);
        if (ocmbCompletionLabel_) ocmbCompletionLabel_->setText(msg);
        if (ocmbOutput_) ocmbOutput_->setPlainText(msg);
        setStatus(msg, -ENODEV);
        appendHistory(QStringLiteral("ocmb-read"), QStringLiteral("OCMB"), QStringLiteral("read"), msg, -ENODEV);
        return -ENODEV;
    }

    std::vector<unsigned> cores;
    QString coreErr;
    if (!parseCoreCpuList(cores, coreErr)) {
        setStatus(QStringLiteral("ocmb-read: ") + coreErr, -EINVAL);
        appendHistory(QStringLiteral("ocmb-read"), QStringLiteral("OCMB"), QString(), coreErr, -EINVAL);
        return -EINVAL;
    }
    if (cores != coreLogicalIds_) {
        coreLogicalIds_ = cores;
        rebuildCoreCombos();
    }

    core::R84RwOcmbConfig cfg;
    cfg.variant = selectedOcmbVariant();
    cfg.mode = core::R84S01Mode::SafeHardwareWrite;

    const std::string cmdHex = ocmbCmdEdit_ ? ocmbCmdEdit_->text().trimmed().toStdString() : std::string();
    const std::string p1Hex = ocmbParam1Edit_ ? ocmbParam1Edit_->text().trimmed().toStdString() : std::string();
    const std::string p2Hex = ocmbParam2Edit_ ? ocmbParam2Edit_->text().trimmed().toStdString() : std::string();
    const int coreIdx = ocmbCoreCombo_ ? ocmbCoreCombo_->currentIndex() : 0;

    core::R84RwOcmbController ctl(*ctx_.transports.lowLevel, coreLogicalIds_, cfg);
    const core::R84RwOcmbResult r = ctl.read(cmdHex, p1Hex, p2Hex, coreIdx);

    const QString target = QStringLiteral("%1 cmd=0x%2 p1=0x%3 p2=0x%4")
        .arg(QString::fromLatin1(ctl.className()),
             QString::fromStdString(cmdHex),
             QString::fromStdString(p1Hex),
             QString::fromStdString(p2Hex));

    if (r.status.error != 0) {
        const QString msg = QStringLiteral("ocmb-read failed: ") +
                            formatErrText(r.status.error, r.status.detail);
        if (ocmbCompletionLabel_) ocmbCompletionLabel_->setText(msg);
        if (ocmbOutput_) ocmbOutput_->setPlainText(msg);
        setStatus(msg, r.status.error);
        appendHistory(QStringLiteral("ocmb-read"), target, QStringLiteral("read"), msg, r.status.error);
        return r.status.error;
    }

    const QString compText = QString::fromStdString(r.completionLabel);
    const QString dataText = QString::fromStdString(r.dataHex);
    if (ocmbCompletionLabel_) ocmbCompletionLabel_->setText(compText);
    if (!fromPoll && ocmbDataEdit_) ocmbDataEdit_->setText(dataText);
    if (ocmbOutput_) {
        ocmbOutput_->setPlainText(
            QStringLiteral("Class: %1\nEncoded EDX: %2\nResponse EDX: %3\nResponse EAX: 0x%4\n%5\nBusy polls: %6\n")
                .arg(QString::fromLatin1(ctl.className()),
                     qHexUpper(r.encodedEdx, 8u),
                     qHexUpper(r.responseEdx, 8u),
                     dataText,
                     compText)
                .arg(r.busyPolls));
    }

    const QString summary = QStringLiteral("data=0x%1 (%2)").arg(dataText, compText);
    setStatus(QStringLiteral("ocmb-read OK: ") + target + QStringLiteral(" -> ") + summary, 0);
    appendHistory(QStringLiteral("ocmb-read"), target, qHexUpper(r.encodedEdx, 8u), summary, 0);
    return 0;
}

int R9D03RwDebugPanel::executeOcmbWrite() {
    if (!ctx_.transports.hasLowLevel()) {
        const QString msg = QStringLiteral("ocmb-write failed: no live low-level hardware transport bound");
        setStatus(msg, -ENODEV);
        appendHistory(QStringLiteral("ocmb-write"), QStringLiteral("OCMB"), QString(), msg, -ENODEV);
        return -ENODEV;
    }

    std::vector<unsigned> cores;
    QString coreErr;
    if (!parseCoreCpuList(cores, coreErr)) {
        setStatus(QStringLiteral("ocmb-write: ") + coreErr, -EINVAL);
        appendHistory(QStringLiteral("ocmb-write"), QStringLiteral("OCMB"), QString(), coreErr, -EINVAL);
        return -EINVAL;
    }
    if (cores != coreLogicalIds_) {
        coreLogicalIds_ = cores;
        rebuildCoreCombos();
    }

    const core::R84OcmbVariant variant = selectedOcmbVariant();
    const bool gnr = core::r84IsGnrOrNvlOcmb(variant);
    const std::string cmdHex = ocmbCmdEdit_ ? ocmbCmdEdit_->text().trimmed().toStdString() : std::string();
    const std::string p1Hex = ocmbParam1Edit_ ? ocmbParam1Edit_->text().trimmed().toStdString() : std::string();
    const std::string p2Hex = ocmbParam2Edit_ ? ocmbParam2Edit_->text().trimmed().toStdString() : std::string();
    const std::string dataHex = ocmbDataEdit_ ? ocmbDataEdit_->text().trimmed().toStdString() : std::string();
    const int coreIdx = ocmbCoreCombo_ ? ocmbCoreCombo_->currentIndex() : 0;

    std::uint64_t cmdVal = 0, p1Val = 0, p2Val = 0, dataVal = 0;
    int rc = core::r84ParseHexStrict(cmdHex, cmdVal, 0xFFu);
    if (rc == 0) rc = core::r84ParseHexStrict(p1Hex, p1Val, gnr ? 0x1Fu : 0xFFu);
    if (rc == 0) rc = core::r84ParseHexStrict(p2Hex, p2Val, gnr ? 0x1FFFu : 0xFFu);
    if (rc == 0) rc = core::r84ParseHexStrict(dataHex, dataVal, 0xFFFFFFFFu);
    if (rc != 0) {
        const QString msg = QStringLiteral("ocmb-write rejected: invalid hex CMD/Param1/Param2/Data for variant");
        setStatus(msg, rc);
        appendHistory(QStringLiteral("ocmb-write"), QStringLiteral("OCMB"),
                      QStringLiteral("cmd=%1 p1=%2 p2=%3 data=%4")
                          .arg(QString::fromStdString(cmdHex), QString::fromStdString(p1Hex),
                               QString::fromStdString(p2Hex), QString::fromStdString(dataHex)),
                      msg, rc);
        return rc;
    }

    const std::uint32_t previewEdx = core::r84EncodeOcmbEdx(
        variant,
        static_cast<std::uint32_t>(cmdVal),
        static_cast<std::uint32_t>(p1Val),
        static_cast<std::uint32_t>(p2Val),
        core::R84S01Mode::SafeHardwareWrite);
    const QString className = gnr ? QStringLiteral("rw_ocmb_gnr") : QStringLiteral("rw_ocmb");
    const QString target = QStringLiteral("%1 MSR 0x150 EDX=%2 (core=%3)")
        .arg(className, qHexUpper(previewEdx, 8u)).arg(coreIdx);
    const QString reqText = QStringLiteral("EAX=%1").arg(qHexUpper(dataVal, 8u));

    if (!confirmWrite(QStringLiteral("ocmb-write"),
                      QStringLiteral("Submit OC Mailbox write %1 to %2?").arg(reqText, target))) {
        const QString msg = QStringLiteral("ocmb-write cancelled by user (no hardware write performed)");
        setStatus(msg, -ECANCELED);
        appendHistory(QStringLiteral("ocmb-write"), target, reqText, msg, -ECANCELED);
        return -ECANCELED;
    }

    std::string cpuVendor;
    if (core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor) != 0) {
        const QString vendorText = cpuVendor.empty()
            ? QStringLiteral("non-Intel")
            : QString::fromStdString(cpuVendor);
        const QString msg = QStringLiteral("ocmb-write refused (-19 / -ENODEV): Intel-only OC Mailbox on non-Intel host (%1)")
            .arg(vendorText);
        if (ocmbCompletionLabel_) ocmbCompletionLabel_->setText(msg);
        if (ocmbOutput_) ocmbOutput_->setPlainText(msg);
        setStatus(msg, -ENODEV);
        appendHistory(QStringLiteral("ocmb-write"), target, reqText, msg, -ENODEV);
        return -ENODEV;
    }

    core::R84RwOcmbConfig cfg;
    cfg.variant = variant;
    cfg.mode = core::R84S01Mode::SafeHardwareWrite;

    core::R84RwOcmbController ctl(*ctx_.transports.lowLevel, coreLogicalIds_, cfg);
    const core::R84RwOcmbResult r = ctl.write(cmdHex, p1Hex, p2Hex, dataHex, coreIdx);

    if (r.status.error != 0) {
        const QString msg = QStringLiteral("ocmb-write failed: ") +
                            formatErrText(r.status.error, r.status.detail);
        if (ocmbCompletionLabel_) ocmbCompletionLabel_->setText(msg);
        if (ocmbOutput_) ocmbOutput_->setPlainText(msg);
        setStatus(msg, r.status.error);
        appendHistory(QStringLiteral("ocmb-write"), target, reqText, msg, r.status.error);
        return r.status.error;
    }

    const QString compText = QString::fromStdString(r.completionLabel);
    if (ocmbCompletionLabel_) ocmbCompletionLabel_->setText(compText);
    if (ocmbOutput_) {
        ocmbOutput_->setPlainText(
            QStringLiteral("Class: %1\nEncoded EDX: %2\nRequest EAX: %3\nResponse EAX: 0x%4\n%5\nCores transacted: %6\n")
                .arg(className,
                     qHexUpper(r.encodedEdx, 8u),
                     qHexUpper(r.requestEax, 8u),
                     QString::fromStdString(r.dataHex),
                     compText)
                .arg(r.coresTransacted));
    }

    const QString summary = QStringLiteral("cores=%1 (%2)").arg(r.coresTransacted).arg(compText);
    setStatus(QStringLiteral("ocmb-write OK: ") + target + QStringLiteral(" -> ") + summary, 0);
    appendHistory(QStringLiteral("ocmb-write"), target, reqText, summary, 0);
    return 0;
}

// ============================================================================
// 8. BIOS / PCODE Mailbox Operations (`biosmb-read`, `biosmb-write`)
// ============================================================================

int R9D03RwDebugPanel::executeBiosMbRead(bool fromPoll) {
    if (!ctx_.transports.hasLowLevel()) {
        const QString msg = QStringLiteral("biosmb-read failed: no live low-level hardware transport bound");
        setStatus(msg, -ENODEV);
        appendHistory(QStringLiteral("biosmb-read"), QStringLiteral("BIOSMB"), QString(), msg, -ENODEV);
        return -ENODEV;
    }

    std::string cpuVendor;
    if (core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor) != 0) {
        const QString vendorText = cpuVendor.empty()
            ? QStringLiteral("non-Intel")
            : QString::fromStdString(cpuVendor);
        const QString msg = QStringLiteral("biosmb-read refused (-19 / -ENODEV): Intel-only BIOS Mailbox on non-Intel host (%1)")
            .arg(vendorText);
        if (biosMbCompletionLabel_) biosMbCompletionLabel_->setText(msg);
        if (biosMbOutput_) biosMbOutput_->setPlainText(msg);
        setStatus(msg, -ENODEV);
        appendHistory(QStringLiteral("biosmb-read"), QStringLiteral("BIOSMB"), QStringLiteral("read"), msg, -ENODEV);
        return -ENODEV;
    }

    core::R84RwBiosMbConfig cfg;
    cfg.transport = selectedBiosMbTransport();
    cfg.mode = core::R84S01Mode::SafeHardwareWrite;
    cfg.isNvl = biosMbNvlCheck_ && biosMbNvlCheck_->isChecked();
    cfg.msrCpu = biosMbCpuSpin_ ? static_cast<unsigned>(biosMbCpuSpin_->value()) : ctx_.initialCpu;

    if (cfg.transport == core::R84BiosMbTransport::GnrSpPunitPcie) {
        std::uint64_t bus = 0, dev = 0, fn = 0;
        if (core::r84ParseHexStrict(biosMbPunitBusEdit_ ? biosMbPunitBusEdit_->text().toStdString() : std::string("0"),
                                    bus, 0xFFu) != 0 ||
            core::r84ParseHexStrict(biosMbPunitDevEdit_ ? biosMbPunitDevEdit_->text().toStdString() : std::string("1E"),
                                    dev, 0x1Fu) != 0 ||
            core::r84ParseHexStrict(biosMbPunitFnEdit_ ? biosMbPunitFnEdit_->text().toStdString() : std::string("1"),
                                    fn, 0x07u) != 0) {
            const QString msg = QStringLiteral("biosmb-read rejected: invalid GNR-SP Punit B:D:F hex address");
            setStatus(msg, -EINVAL);
            appendHistory(QStringLiteral("biosmb-read"), QStringLiteral("GNR-SP Punit"), QString(), msg, -EINVAL);
            return -EINVAL;
        }
        cfg.punitBus = static_cast<unsigned>(bus);
        cfg.punitDevice = static_cast<unsigned>(dev);
        cfg.punitFunction = static_cast<unsigned>(fn);
    } else if (cfg.transport == core::R84BiosMbTransport::SprPcuCr1Pci) {
        const QString busText = biosMbPunitBusEdit_ ? biosMbPunitBusEdit_->text().trimmed() : QString();
        const bool wantAuto = busText.isEmpty() ||
                              busText.compare(QStringLiteral("auto"), Qt::CaseInsensitive) == 0;
        if (wantAuto) {
            unsigned discBus = 0u, discDev = 0u, discFn = 0u;
            const int discRc = core::R84RwBiosMbController::discoverSprPcuCr1(
                *ctx_.transports.lowLevel, ctx_.transports.pciSysfs.get(),
                discBus, discDev, discFn);
            if (discRc != 0) {
                const QString msg = QStringLiteral(
                    "biosmb-read failed (-19 / -ENODEV): No SPR PCU CR1 (8086:3259) PCI device found");
                if (biosMbCompletionLabel_) biosMbCompletionLabel_->setText(msg);
                if (biosMbOutput_) biosMbOutput_->setPlainText(msg);
                setStatus(msg, -ENODEV);
                appendHistory(QStringLiteral("biosmb-read"), QStringLiteral("SPR PCU CR1 PCI 0x90/0x8C"),
                              QStringLiteral("discover"), msg, -ENODEV);
                return -ENODEV;
            }
            cfg.punitBus = discBus;
            cfg.punitDevice = discDev;
            cfg.punitFunction = discFn;
            if (!fromPoll) {
                if (biosMbPunitBusEdit_) {
                    biosMbPunitBusEdit_->setText(QString::fromStdString(core::r84FormatHexUpper(discBus, 2u)));
                }
                if (biosMbPunitDevEdit_) {
                    biosMbPunitDevEdit_->setText(QString::fromStdString(core::r84FormatHexUpper(discDev, 2u)));
                }
                if (biosMbPunitFnEdit_) {
                    biosMbPunitFnEdit_->setText(QString::fromStdString(core::r84FormatHexUpper(discFn, 1u)));
                }
            }
        } else {
            std::uint64_t bus = 0, dev = 0, fn = 0;
            if (core::r84ParseHexStrict(busText.toStdString(), bus, 0xFFu) != 0 ||
                core::r84ParseHexStrict(biosMbPunitDevEdit_ ? biosMbPunitDevEdit_->text().toStdString() : std::string("1E"),
                                        dev, 0x1Fu) != 0 ||
                core::r84ParseHexStrict(biosMbPunitFnEdit_ ? biosMbPunitFnEdit_->text().toStdString() : std::string("1"),
                                        fn, 0x07u) != 0) {
                const QString msg = QStringLiteral("biosmb-read rejected: invalid SPR PCU CR1 B:D:F hex address");
                setStatus(msg, -EINVAL);
                appendHistory(QStringLiteral("biosmb-read"), QStringLiteral("SPR PCU CR1 PCI 0x90/0x8C"),
                              QString(), msg, -EINVAL);
                return -EINVAL;
            }
            cfg.punitBus = static_cast<unsigned>(bus);
            cfg.punitDevice = static_cast<unsigned>(dev);
            cfg.punitFunction = static_cast<unsigned>(fn);
        }
    }

    const std::string cmdHex = biosMbCmdEdit_ ? biosMbCmdEdit_->text().trimmed().toStdString() : std::string();
    const std::string p1Hex = biosMbParam1Edit_ ? biosMbParam1Edit_->text().trimmed().toStdString() : std::string();
    const std::string p2Hex = biosMbParam2Edit_ ? biosMbParam2Edit_->text().trimmed().toStdString() : std::string();

    core::R84RwBiosMbController ctl(*ctx_.transports.lowLevel, cfg);
    const core::R84RwBiosMbResult r = ctl.read(cmdHex, p1Hex, p2Hex);

    const QString transportName = (cfg.transport == core::R84BiosMbTransport::GnrSpPunitPcie)
        ? QStringLiteral("GNR-SP PCIe 0x194/0x190")
        : ((cfg.transport == core::R84BiosMbTransport::SprPcuCr1Pci)
            ? QStringLiteral("SPR PCU CR1 PCI 0x90/0x8C")
            : QStringLiteral("MSR 0x607/0x608"));
    const QString target = QStringLiteral("%1 cmd=0x%2 p1=0x%3 p2=0x%4")
        .arg(transportName,
             QString::fromStdString(cmdHex),
             QString::fromStdString(p1Hex),
             QString::fromStdString(p2Hex));

    if (r.status.error != 0) {
        const QString msg = QStringLiteral("biosmb-read failed: ") +
                            formatErrText(r.status.error, r.status.detail);
        if (biosMbCompletionLabel_) {
            biosMbCompletionLabel_->setText(
                r.completionLabel.empty() ? msg : QString::fromStdString(r.completionLabel));
        }
        if (biosMbOutput_) biosMbOutput_->setPlainText(msg);
        setStatus(msg, r.status.error);
        appendHistory(QStringLiteral("biosmb-read"), target, QStringLiteral("read"), msg, r.status.error);
        return r.status.error;
    }

    const QString compText = QString::fromStdString(r.completionLabel);
    const QString dataText = QString::fromStdString(r.dataHex);
    if (biosMbCompletionLabel_) biosMbCompletionLabel_->setText(compText);
    if (!fromPoll && biosMbDataEdit_) biosMbDataEdit_->setText(dataText);
    if (biosMbOutput_) {
        biosMbOutput_->setPlainText(
            QStringLiteral("Transport: %1\nInterface: %2\nResponse Data: 0x%3\n%4\nBusy polls: %5\n")
                .arg(transportName,
                     qHexUpper(r.encodedInterface, 8u),
                     dataText,
                     compText)
                .arg(r.busyPolls));
    }

    const QString summary = QStringLiteral("data=0x%1 (%2)").arg(dataText, compText);
    setStatus(QStringLiteral("biosmb-read OK: ") + target + QStringLiteral(" -> ") + summary, 0);
    appendHistory(QStringLiteral("biosmb-read"), target, qHexUpper(r.encodedInterface, 8u), summary, 0);
    return 0;
}

int R9D03RwDebugPanel::executeBiosMbWrite() {
    if (!ctx_.transports.hasLowLevel()) {
        const QString msg = QStringLiteral("biosmb-write failed: no live low-level hardware transport bound");
        setStatus(msg, -ENODEV);
        appendHistory(QStringLiteral("biosmb-write"), QStringLiteral("BIOSMB"), QString(), msg, -ENODEV);
        return -ENODEV;
    }

    core::R84RwBiosMbConfig cfg;
    cfg.transport = selectedBiosMbTransport();
    cfg.mode = core::R84S01Mode::SafeHardwareWrite;
    cfg.isNvl = biosMbNvlCheck_ && biosMbNvlCheck_->isChecked();
    cfg.msrCpu = biosMbCpuSpin_ ? static_cast<unsigned>(biosMbCpuSpin_->value()) : ctx_.initialCpu;

    bool sprWantAutoDiscover = false;
    if (cfg.transport == core::R84BiosMbTransport::GnrSpPunitPcie) {
        std::uint64_t bus = 0, dev = 0, fn = 0;
        if (core::r84ParseHexStrict(biosMbPunitBusEdit_ ? biosMbPunitBusEdit_->text().toStdString() : std::string("0"),
                                    bus, 0xFFu) != 0 ||
            core::r84ParseHexStrict(biosMbPunitDevEdit_ ? biosMbPunitDevEdit_->text().toStdString() : std::string("1E"),
                                    dev, 0x1Fu) != 0 ||
            core::r84ParseHexStrict(biosMbPunitFnEdit_ ? biosMbPunitFnEdit_->text().toStdString() : std::string("1"),
                                    fn, 0x07u) != 0) {
            const QString msg = QStringLiteral("biosmb-write rejected: invalid GNR-SP Punit B:D:F hex address");
            setStatus(msg, -EINVAL);
            appendHistory(QStringLiteral("biosmb-write"), QStringLiteral("GNR-SP Punit"), QString(), msg, -EINVAL);
            return -EINVAL;
        }
        cfg.punitBus = static_cast<unsigned>(bus);
        cfg.punitDevice = static_cast<unsigned>(dev);
        cfg.punitFunction = static_cast<unsigned>(fn);
    } else if (cfg.transport == core::R84BiosMbTransport::SprPcuCr1Pci) {
        const QString busText = biosMbPunitBusEdit_ ? biosMbPunitBusEdit_->text().trimmed() : QString();
        sprWantAutoDiscover = busText.isEmpty() ||
                              busText.compare(QStringLiteral("auto"), Qt::CaseInsensitive) == 0;
        if (!sprWantAutoDiscover) {
            std::uint64_t bus = 0, dev = 0, fn = 0;
            if (core::r84ParseHexStrict(busText.toStdString(), bus, 0xFFu) != 0 ||
                core::r84ParseHexStrict(biosMbPunitDevEdit_ ? biosMbPunitDevEdit_->text().toStdString() : std::string("1E"),
                                        dev, 0x1Fu) != 0 ||
                core::r84ParseHexStrict(biosMbPunitFnEdit_ ? biosMbPunitFnEdit_->text().toStdString() : std::string("1"),
                                        fn, 0x07u) != 0) {
                const QString msg = QStringLiteral("biosmb-write rejected: invalid SPR PCU CR1 B:D:F hex address");
                setStatus(msg, -EINVAL);
                appendHistory(QStringLiteral("biosmb-write"), QStringLiteral("SPR PCU CR1 PCI 0x90/0x8C"),
                              QString(), msg, -EINVAL);
                return -EINVAL;
            }
            cfg.punitBus = static_cast<unsigned>(bus);
            cfg.punitDevice = static_cast<unsigned>(dev);
            cfg.punitFunction = static_cast<unsigned>(fn);
        }
    }

    const std::string cmdHex = biosMbCmdEdit_ ? biosMbCmdEdit_->text().trimmed().toStdString() : std::string();
    const std::string p1Hex = biosMbParam1Edit_ ? biosMbParam1Edit_->text().trimmed().toStdString() : std::string();
    const std::string p2Hex = biosMbParam2Edit_ ? biosMbParam2Edit_->text().trimmed().toStdString() : std::string();
    const std::string dataHex = biosMbDataEdit_ ? biosMbDataEdit_->text().trimmed().toStdString() : std::string();

    std::uint64_t cmdVal = 0, p1Val = 0, p2Val = 0, dataVal = 0;
    int rc = core::r84ParseHexStrict(cmdHex, cmdVal, 0xFFu);
    if (rc == 0) rc = core::r84ParseHexStrict(p1Hex, p1Val, 0xFFu);
    if (rc == 0) rc = core::r84ParseHexStrict(p2Hex, p2Val, 0xFFu);
    if (rc == 0) rc = core::r84ParseHexStrict(dataHex, dataVal, 0xFFFFFFFFu);
    if (rc != 0) {
        const QString msg = QStringLiteral("biosmb-write rejected: CMD/Param1/Param2 must be 00..FF and Data 32-bit hex");
        setStatus(msg, rc);
        appendHistory(QStringLiteral("biosmb-write"), QStringLiteral("BIOSMB"),
                      QStringLiteral("cmd=%1 p1=%2 p2=%3 data=%4")
                          .arg(QString::fromStdString(cmdHex), QString::fromStdString(p1Hex),
                               QString::fromStdString(p2Hex), QString::fromStdString(dataHex)),
                      msg, rc);
        return rc;
    }

    const std::uint32_t iface = core::r84EncodeBiosMbInterface(
        static_cast<std::uint8_t>(cmdVal),
        static_cast<std::uint8_t>(p1Val),
        static_cast<std::uint8_t>(p2Val));
    const QString transportName = (cfg.transport == core::R84BiosMbTransport::GnrSpPunitPcie)
        ? QStringLiteral("GNR-SP PCIe 0x194/0x190")
        : ((cfg.transport == core::R84BiosMbTransport::SprPcuCr1Pci)
            ? QStringLiteral("SPR PCU CR1 PCI 0x90/0x8C")
            : QStringLiteral("MSR 0x607/0x608"));
    const QString target = QStringLiteral("%1 iface=%2").arg(transportName, qHexUpper(iface, 8u));
    const QString reqText = QStringLiteral("data=%1").arg(qHexUpper(dataVal, 8u));

    if (!confirmWrite(QStringLiteral("biosmb-write"),
                      QStringLiteral("Submit BIOS/PCODE Mailbox write %1 to %2?").arg(reqText, target))) {
        const QString msg = QStringLiteral("biosmb-write cancelled by user (no hardware write performed)");
        setStatus(msg, -ECANCELED);
        appendHistory(QStringLiteral("biosmb-write"), target, reqText, msg, -ECANCELED);
        return -ECANCELED;
    }

    std::string cpuVendor;
    if (core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor) != 0) {
        const QString vendorText = cpuVendor.empty()
            ? QStringLiteral("non-Intel")
            : QString::fromStdString(cpuVendor);
        const QString msg = QStringLiteral("biosmb-write refused (-19 / -ENODEV): Intel-only BIOS Mailbox on non-Intel host (%1)")
            .arg(vendorText);
        if (biosMbCompletionLabel_) biosMbCompletionLabel_->setText(msg);
        if (biosMbOutput_) biosMbOutput_->setPlainText(msg);
        setStatus(msg, -ENODEV);
        appendHistory(QStringLiteral("biosmb-write"), target, reqText, msg, -ENODEV);
        return -ENODEV;
    }

    if (cfg.transport == core::R84BiosMbTransport::SprPcuCr1Pci && sprWantAutoDiscover) {
        unsigned discBus = 0u, discDev = 0u, discFn = 0u;
        const int discRc = core::R84RwBiosMbController::discoverSprPcuCr1(
            *ctx_.transports.lowLevel, ctx_.transports.pciSysfs.get(),
            discBus, discDev, discFn);
        if (discRc != 0) {
            const QString msg = QStringLiteral(
                "biosmb-write failed (-19 / -ENODEV): No SPR PCU CR1 (8086:3259) PCI device found");
            if (biosMbCompletionLabel_) biosMbCompletionLabel_->setText(msg);
            if (biosMbOutput_) biosMbOutput_->setPlainText(msg);
            setStatus(msg, -ENODEV);
            appendHistory(QStringLiteral("biosmb-write"), target, reqText, msg, -ENODEV);
            return -ENODEV;
        }
        cfg.punitBus = discBus;
        cfg.punitDevice = discDev;
        cfg.punitFunction = discFn;
        if (biosMbPunitBusEdit_) {
            biosMbPunitBusEdit_->setText(QString::fromStdString(core::r84FormatHexUpper(discBus, 2u)));
        }
        if (biosMbPunitDevEdit_) {
            biosMbPunitDevEdit_->setText(QString::fromStdString(core::r84FormatHexUpper(discDev, 2u)));
        }
        if (biosMbPunitFnEdit_) {
            biosMbPunitFnEdit_->setText(QString::fromStdString(core::r84FormatHexUpper(discFn, 1u)));
        }
    }

    core::R84RwBiosMbController ctl(*ctx_.transports.lowLevel, cfg);
    const core::R84RwBiosMbResult r = ctl.write(cmdHex, p1Hex, p2Hex, dataHex);

    if (r.status.error != 0) {
        const QString msg = QStringLiteral("biosmb-write failed: ") +
                            formatErrText(r.status.error, r.status.detail);
        if (biosMbCompletionLabel_) {
            biosMbCompletionLabel_->setText(
                r.completionLabel.empty() ? msg : QString::fromStdString(r.completionLabel));
        }
        if (biosMbOutput_) biosMbOutput_->setPlainText(msg);
        setStatus(msg, r.status.error);
        appendHistory(QStringLiteral("biosmb-write"), target, reqText, msg, r.status.error);
        return r.status.error;
    }

    const QString compText = QString::fromStdString(r.completionLabel);
    if (biosMbCompletionLabel_) biosMbCompletionLabel_->setText(compText);
    if (biosMbOutput_) {
        biosMbOutput_->setPlainText(
            QStringLiteral("Transport: %1\nInterface: %2\nRequest Data: %3\n%4\nBusy polls: %5\n")
                .arg(transportName,
                     qHexUpper(r.encodedInterface, 8u),
                     qHexUpper(r.requestData, 8u),
                     compText)
                .arg(r.busyPolls));
    }

    setStatus(QStringLiteral("biosmb-write OK: ") + target + QStringLiteral(" -> ") + compText, 0);
    appendHistory(QStringLiteral("biosmb-write"), target, reqText, compText, 0);
    return 0;
}

// ============================================================================
// Offline Capture JSON Decode & History Export
// ============================================================================

int R9D03RwDebugPanel::loadOfflineCaptureJson(const QString &jsonText, QString *errorOut) {
    if (errorOut) errorOut->clear();
    if (captureJsonEdit_ && captureJsonEdit_->toPlainText() != jsonText) {
        captureJsonEdit_->setPlainText(jsonText);
    }
    if (captureResultTable_) {
        captureResultTable_->setRowCount(0);
    }

    const QByteArray utf8 = jsonText.toUtf8();
    const std::string raw(utf8.constData(), static_cast<std::size_t>(utf8.size()));

    core::BoardPanelResult result;
    std::string actionName;
    try {
        using namespace core::capture_json;
        const Json root = Parser(raw, core::BoardPanelCaptureMaxBytes).parse();
        check(root.kind == Json::Object, "Capture root must be a JSON object");
        if (root.has("schema")) {
            check(uint(root.at("schema"), 1u) == 1u, "Unsupported capture schema version");
        }
        std::string board = "global";
        if (root.has("board")) {
            const Json &b = root.at("board");
            check(b.kind == Json::String, "Expected string 'board'");
            board = b.text;
        }
        const Json &actNode = root.at("action");
        const Json &inputsNode = root.at("inputs");
        check(actNode.kind == Json::String && inputsNode.kind == Json::Object,
              "Expected string 'action' and object 'inputs'");
        actionName = actNode.text;

        const core::PanelAction *pa = core::findPanelActionInTable(
            core::r84S01Actions(), board, actionName);
        check(pa != nullptr, "Unsupported D03 S01 offline capture action");

        std::map<std::string, std::string> editsMap;
        bool hasEdits = false;
        if (root.has("edits")) {
            const Json &en = root.at("edits");
            check(en.kind == Json::Object, "Expected object 'edits'");
            for (std::map<std::string, Json>::const_iterator it = en.members.begin();
                 it != en.members.end(); ++it) {
                check(it->second.kind == Json::String, "Expected string value inside 'edits'");
                editsMap[it->first] = it->second.text;
            }
            hasEdits = true;
        }

        result.board = board;
        result.action = actionName;
        pa->decode(inputsNode, result, hasEdits ? &editsMap : nullptr);
    } catch (const std::invalid_argument &e) {
        const QString msg = QStringLiteral("Offline capture parse error: %1")
            .arg(QString::fromUtf8(e.what()));
        if (errorOut) *errorOut = msg;
        setStatus(msg, -EINVAL);
        appendHistory(QStringLiteral("capture-decode"), QString::fromStdString(actionName),
                      QStringLiteral("offline-json"), msg, -EINVAL);
        return -EINVAL;
    }

    if (captureResultTable_) {
        for (std::size_t i = 0; i < result.fields.size(); ++i) {
            const core::BoardPanelField &f = result.fields[i];
            const int row = captureResultTable_->rowCount();
            captureResultTable_->insertRow(row);
            captureResultTable_->setItem(row, 0, new QTableWidgetItem(QString::fromStdString(f.control)));
            captureResultTable_->setItem(row, 1, new QTableWidgetItem(QString::fromStdString(f.label)));
            captureResultTable_->setItem(row, 2, new QTableWidgetItem(QString::fromStdString(f.raw)));
            captureResultTable_->setItem(row, 3, new QTableWidgetItem(QString::fromStdString(f.display)));
        }
    }

    const QString actQ = QString::fromStdString(actionName);
    const QString summary = QStringLiteral("panel=%1 fields=%2")
        .arg(QString::fromStdString(result.panel))
        .arg(static_cast<unsigned>(result.fields.size()));

    if (result.error != 0) {
        const QString msg = QStringLiteral("Offline capture %1 returned error %2 (%3)")
            .arg(actQ).arg(result.error).arg(summary);
        if (errorOut) *errorOut = msg;
        setStatus(msg, result.error);
        appendHistory(QStringLiteral("capture-decode"), actQ, QStringLiteral("offline-json"),
                      msg, result.error);
        return result.error;
    }

    setStatus(QStringLiteral("Offline capture decoded: ") + actQ + QStringLiteral(" (") + summary + QStringLiteral(")"), 0);
    appendHistory(QStringLiteral("capture-decode"), actQ, QStringLiteral("offline-json"), summary, 0);
    return 0;
}

int R9D03RwDebugPanel::loadOfflineCaptureFile(const QString &filePath, QString *errorOut) {
    QString readErr;
    QString text;
    if (!r9ReadBoundedUtf8File(filePath, text, core::BoardPanelCaptureMaxBytes, &readErr)) {
        const QString msg = QStringLiteral("Failed to read capture file: ") + readErr;
        if (errorOut) *errorOut = msg;
        setStatus(msg, -EIO);
        appendHistory(QStringLiteral("capture-load"), filePath, QStringLiteral("file"), msg, -EIO);
        return -EIO;
    }
    return loadOfflineCaptureJson(text, errorOut);
}

QString R9D03RwDebugPanel::exportHistoryJson() const {
    return r9ExportTableToJson(historyTable_);
}

QString R9D03RwDebugPanel::exportHistoryCsv() const {
    return r9ExportTableToCsv(historyTable_);
}

bool R9D03RwDebugPanel::saveHistoryJson(const QString &filePath, QString *errorOut) {
    QString err;
    const bool ok = r9SaveTextFileOrPrompt(
        this,
        QStringLiteral("Export RW Debug History as JSON"),
        QStringLiteral("JSON Files (*.json);;All Files (*)"),
        exportHistoryJson(),
        filePath,
        ctx_.suppressDialogs,
        &err);
    if (errorOut) *errorOut = err;
    if (ok) {
        setStatus(QStringLiteral("Exported history log to JSON (%1 rows)")
                      .arg(historyTable_ ? historyTable_->rowCount() : 0), 0);
    } else if (!err.isEmpty()) {
        setStatus(QStringLiteral("Export JSON failed: ") + err, -EIO);
    }
    return ok;
}

bool R9D03RwDebugPanel::saveHistoryCsv(const QString &filePath, QString *errorOut) {
    QString err;
    const bool ok = r9SaveTextFileOrPrompt(
        this,
        QStringLiteral("Export RW Debug History as CSV"),
        QStringLiteral("CSV Files (*.csv);;All Files (*)"),
        exportHistoryCsv(),
        filePath,
        ctx_.suppressDialogs,
        &err);
    if (errorOut) *errorOut = err;
    if (ok) {
        setStatus(QStringLiteral("Exported history log to CSV (%1 rows)")
                      .arg(historyTable_ ? historyTable_->rowCount() : 0), 0);
    } else if (!err.isEmpty()) {
        setStatus(QStringLiteral("Export CSV failed: ") + err, -EIO);
    }
    return ok;
}

void R9D03RwDebugPanel::clearHistory() {
    if (historyTable_) {
        historyTable_->setRowCount(0);
    }
}

// ============================================================================
// Private Slots
// ============================================================================

void R9D03RwDebugPanel::onMsrReadClicked() {
    (void)executeMsrRead(false);
}

void R9D03RwDebugPanel::onMsrWriteClicked() {
    (void)executeMsrWrite();
}

void R9D03RwDebugPanel::onMsrCpuListEdited() {
    std::vector<unsigned> parsed;
    QString err;
    if (parseCoreCpuList(parsed, err)) {
        coreLogicalIds_ = parsed;
        rebuildCoreCombos();
    } else {
        setStatus(QStringLiteral("CPU list: ") + err, -EINVAL);
    }
}

void R9D03RwDebugPanel::onIoReadClicked() {
    (void)executeIoRead(false);
}

void R9D03RwDebugPanel::onIoWriteClicked() {
    (void)executeIoWrite();
}

void R9D03RwDebugPanel::onPciDeviceChanged(int index) {
    if (!pciDeviceCombo_ || index < 0 || index >= pciDeviceCombo_->count()) return;
    const int devIdx = pciDeviceCombo_->itemData(index).toInt();
    if (devIdx < 0 || static_cast<std::size_t>(devIdx) >= pciDevices_.size()) return;
    const core::R84PciDeviceEntry &d = pciDevices_[static_cast<std::size_t>(devIdx)];
    if (pciBusEdit_) pciBusEdit_->setText(QString::fromStdString(core::r84FormatHexUpper(d.bus, 2u)));
    if (pciDevEdit_) pciDevEdit_->setText(QString::fromStdString(core::r84FormatHexUpper(d.device, 2u)));
    if (pciFnEdit_) pciFnEdit_->setText(QString::fromStdString(core::r84FormatHexUpper(d.function, 1u)));
}

void R9D03RwDebugPanel::onPciReadClicked() {
    (void)executePciRead(false);
}

void R9D03RwDebugPanel::onPciWriteClicked() {
    (void)executePciWrite();
}

void R9D03RwDebugPanel::onMemReadClicked() {
    (void)executeMemRead(false);
}

void R9D03RwDebugPanel::onMemWriteClicked() {
    (void)executeMemWrite();
}

void R9D03RwDebugPanel::onEcRamReadClicked() {
    (void)executeEcRamRead(false);
}

void R9D03RwDebugPanel::onEcRamWriteClicked() {
    (void)executeEcRamWrite();
}

void R9D03RwDebugPanel::onOcmbVariantChanged(int index) {
    (void)index;
    rebuildOcmbPresets();
    updateOcmbEncodedPreview();
}

void R9D03RwDebugPanel::onOcmbGnrToggled(bool checked) {
    if (!ocmbVariantCombo_) return;
    const core::R84OcmbVariant cur = selectedOcmbVariant();
    const bool isGnr = core::r84IsGnrOrNvlOcmb(cur);
    if (checked == isGnr) return;
    const core::R84OcmbVariant target = checked
        ? core::R84OcmbVariant::GnrSp
        : core::R84OcmbVariant::Client;
    const int targetIdx = ocmbVariantCombo_->findData(static_cast<int>(target));
    if (targetIdx >= 0) {
        ocmbVariantCombo_->setCurrentIndex(targetIdx);
    }
}

void R9D03RwDebugPanel::onOcmbCmdPresetChanged(int index) {
    if (!ocmbCmdPresetCombo_ || !ocmbCmdEdit_ || index < 0) return;
    const QString hex = ocmbCmdPresetCombo_->itemData(index).toString();
    if (!hex.isEmpty()) ocmbCmdEdit_->setText(hex);
}

void R9D03RwDebugPanel::onOcmbDomainPresetChanged(int index) {
    if (!ocmbDomainPresetCombo_ || !ocmbParam1Edit_ || index < 0) return;
    const QString hex = ocmbDomainPresetCombo_->itemData(index).toString();
    if (!hex.isEmpty()) ocmbParam1Edit_->setText(hex);
}

void R9D03RwDebugPanel::onOcmbParam2PresetChanged(int index) {
    if (!ocmbParam2PresetCombo_ || !ocmbParam2Edit_ || index < 0) return;
    const QString hex = ocmbParam2PresetCombo_->itemData(index).toString();
    if (!hex.isEmpty()) ocmbParam2Edit_->setText(hex);
}

void R9D03RwDebugPanel::onOcmbFieldsChanged() {
    updateOcmbEncodedPreview();
}

void R9D03RwDebugPanel::onOcmbReadClicked() {
    (void)executeOcmbRead(false);
}

void R9D03RwDebugPanel::onOcmbWriteClicked() {
    (void)executeOcmbWrite();
}

void R9D03RwDebugPanel::onBiosMbTransportChanged(int index) {
    (void)index;
    updateBiosMbTransportFields();
}

void R9D03RwDebugPanel::onBiosMbNvlToggled(bool checked) {
    (void)checked;
    rebuildBiosMbParam2Presets();
}

void R9D03RwDebugPanel::onBiosMbCmdPresetChanged(int index) {
    if (!biosMbCmdPresetCombo_ || !biosMbCmdEdit_ || index < 0) return;
    const QString hex = biosMbCmdPresetCombo_->itemData(index).toString();
    if (!hex.isEmpty()) biosMbCmdEdit_->setText(hex);
}

void R9D03RwDebugPanel::onBiosMbSubcmdPresetChanged(int index) {
    if (!biosMbSubcmdPresetCombo_ || !biosMbParam1Edit_ || index < 0) return;
    const QString hex = biosMbSubcmdPresetCombo_->itemData(index).toString();
    if (!hex.isEmpty()) biosMbParam1Edit_->setText(hex);
}

void R9D03RwDebugPanel::onBiosMbParam2PresetChanged(int index) {
    if (!biosMbParam2PresetCombo_ || !biosMbParam2Edit_ || index < 0) return;
    const QString hex = biosMbParam2PresetCombo_->itemData(index).toString();
    if (!hex.isEmpty()) biosMbParam2Edit_->setText(hex);
}

void R9D03RwDebugPanel::onBiosMbReadClicked() {
    (void)executeBiosMbRead(false);
}

void R9D03RwDebugPanel::onBiosMbWriteClicked() {
    (void)executeBiosMbWrite();
}

void R9D03RwDebugPanel::onLoadCaptureFileClicked() {
    if (ctx_.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) {
        setStatus(QStringLiteral("No capture path provided while dialogs are suppressed"), -EINVAL);
        return;
    }
    const QString path = QFileDialog::getOpenFileName(
        this,
        QStringLiteral("Open S01 Offline Capture JSON"),
        QString(),
        QStringLiteral("JSON Files (*.json);;All Files (*)"));
    if (path.isEmpty()) return;
    if (tabs_) tabs_->setCurrentIndex(TabOfflineCapture);
    (void)loadOfflineCaptureFile(path);
}

void R9D03RwDebugPanel::onDecodeCaptureClicked() {
    if (!captureJsonEdit_) return;
    (void)loadOfflineCaptureJson(captureJsonEdit_->toPlainText());
}

void R9D03RwDebugPanel::onExportJsonClicked() {
    (void)saveHistoryJson();
}

void R9D03RwDebugPanel::onExportCsvClicked() {
    (void)saveHistoryCsv();
}

void R9D03RwDebugPanel::onClearHistoryClicked() {
    clearHistory();
    setStatus(QStringLiteral("Cleared transaction history log"), 0);
}

void R9D03RwDebugPanel::onPollToggled(bool checked) {
    if (!pollTimer_) return;
    if (checked) {
        pollTimer_->setInterval(pollIntervalSpin_ ? pollIntervalSpin_->value() : 1000);
        pollTimer_->start();
        setStatus(QStringLiteral("Auto-poll started (%1 ms, read-only)").arg(pollTimer_->interval()), 0);
    } else {
        pollTimer_->stop();
        setStatus(QStringLiteral("Auto-poll stopped"), 0);
    }
}

void R9D03RwDebugPanel::onPollIntervalChanged(int ms) {
    if (pollTimer_) {
        pollTimer_->setInterval(ms);
    }
}

void R9D03RwDebugPanel::onPollTick() {
    if (!tabs_) return;
    int rc = 0;
    switch (tabs_->currentIndex()) {
    case TabMsr:
        rc = executeMsrRead(true);
        break;
    case TabIoPort:
        rc = executeIoRead(true);
        break;
    case TabPci:
        rc = executePciRead(true);
        break;
    case TabMemory:
        rc = executeMemRead(true);
        break;
    case TabEcRam:
        rc = executeEcRamRead(true);
        break;
    case TabOcmb:
        rc = executeOcmbRead(true);
        break;
    case TabBiosMb:
        rc = executeBiosMbRead(true);
        break;
    case TabOfflineCapture:
    default:
        return;
    }
    if (rc == -ENODEV) {
        stopPollingInternal();
    }
}

} } // namespace octool::gui
