// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d07_intel_ctl_widget.h"

#include <QAbstractItemView>
#include <QCheckBox>
#include <QComboBox>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTabWidget>
#include <QtGlobal>
#include <QVBoxLayout>
#include <QVector>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#ifdef __linux__
#include <unistd.h>
#endif

namespace octool { namespace gui {

namespace {

bool d07DialogsSuppressed(bool suppressFlag) {
    return suppressFlag || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS");
}

using core::r84_s04a::ControlsLaunchContext;
using core::r84_s04a::ControlsLaunchDecision;
using core::r84_s04a::GnrVidTableModel;
using core::r84_s04a::IntelCtl2Controller;
using core::r84_s04a::IntelCtl2CsvProfile;
using core::r84_s04a::IntelCtl3Controller;
using core::r84_s04a::IntelCtl3CsvProfile;
using core::r84_s04a::IntelCtl5BinaryProfile;
using core::r84_s04a::IntelCtl5Controller;
using core::r84_s04a::IntelCtl6BinaryProfile;
using core::r84_s04a::IntelCtl6Controller;
using core::r84_s04a::IntelCtl6Deps;
using core::r84_s04a::IntelCtl6WaterPresetResult;
using core::r84_s04a::IntelVoltageMode;
using core::r84_s04a::NovaLakeCpu;
using core::r84_s04a::NovaLakeDllBwCb;
using core::r84_s04a::NovaLakeInitResult;
using core::r84_s04a::ProfileDecodeResult;
using core::r84_s04a::R84S04aMode;
using core::r84_s04a::R8CoreTopology;
using core::r84_s04a::R8PciSysfsController;
using core::r84_s04a::R8PlatformEnv;
using core::r84_s04a::R8ProfileStore;
using core::r84_s04a::S04aStatus;

constexpr std::size_t kMaxProfileReadBytes = 4u * 1024u * 1024u;

std::string readGuiCpuidVendor(core::R8LowLevelBus &bus) {
    const core::CpuIdReply r = bus.cpuid(0u, 0u, 0u);
    if (r.error != 0) return std::string();
    const std::uint32_t order[3] = {r.words[1], r.words[3], r.words[2]};
    std::string out;
    out.reserve(12u);
    for (int i = 0; i < 3; ++i) {
        for (int b = 0; b < 4; ++b) {
            const char ch = static_cast<char>((order[i] >> (b * 8)) & 0xffu);
            if (ch != '\0') out.push_back(ch);
        }
    }
    return out;
}

unsigned detectGuiLiveCoreCount(core::R8LowLevelBus &bus) {
    const core::CpuIdReply r0 = bus.cpuid(0u, 0u, 0u);
    if (r0.error == 0) {
        const std::uint32_t maxLeaf = r0.words[0];
        const std::uint32_t leaves[2] = {0x1Fu, 0x0Bu};
        for (int li = 0; li < 2; ++li) {
            const std::uint32_t leaf = leaves[li];
            if (maxLeaf < leaf) continue;
            unsigned smtWidth = 0u;
            unsigned maxLogical = 0u;
            for (std::uint32_t sub = 0u; sub < 16u; ++sub) {
                const core::CpuIdReply r = bus.cpuid(0u, leaf, sub);
                if (r.error != 0) break;
                const std::uint32_t levelType = (r.words[2] >> 8) & 0xffu;
                const std::uint32_t levelCount = r.words[1] & 0xffffu;
                if (levelType == 0u || levelCount == 0u) break;
                if (levelType == 1u) smtWidth = levelCount;
                if (levelCount > maxLogical) maxLogical = levelCount;
            }
            if (maxLogical > 0u) {
                const unsigned div = (smtWidth > 0u) ? smtWidth : 1u;
                const unsigned phys = maxLogical / div;
                return (phys > 0u) ? phys : maxLogical;
            }
        }
    }
#ifdef __linux__
    const long online = ::sysconf(_SC_NPROCESSORS_ONLN);
    if (online > 0 && online <= 512) {
        return static_cast<unsigned>(online);
    }
#endif
    return 0u;
}

R8CoreTopology makeDefaultTopology() {
    R8CoreTopology topo;
    topo.logicalCores = 12u;
    topo.physicalCores = 8u;
    topo.pCoreCount = 4u;
    topo.eCoreCount = 4u;
    topo.ccdCount = 2u;
    topo.overallSp = 128;
    topo.coreTypes.assign(8u, 1u);
    for (std::size_t i = 4u; i < 8u; ++i) topo.coreTypes[i] = 0u;
    topo.physIds.clear();
    topo.physIds.reserve(8u);
    for (unsigned i = 0u; i < 8u; ++i) topo.physIds.push_back(i);
    static const unsigned kCcdMap[8] = {0u, 0u, 1u, 1u, 0u, 0u, 1u, 1u};
    topo.ccdOfCore.assign(kCcdMap, kCcdMap + 8);
    static const int kRatios[8] = {55, 55, 54, 54, 44, 44, 43, 43};
    topo.fusedRatios.assign(kRatios, kRatios + 8);
    static const int kVids[8] = {1120, 1140, 1160, 1180, 1020, 1030, 1040, 1050};
    topo.fusedVidsMv.assign(kVids, kVids + 8);
    static const int kFavored[2] = {0, 1};
    topo.favoredIndices.assign(kFavored, kFavored + 2);
    return topo;
}

class QtFileProfileStore final : public R8ProfileStore {
public:
    int readBytes(const std::string &path, std::vector<std::uint8_t> &out) override {
        out.clear();
        if (path.empty()) return -EINVAL;
        QFile file(QString::fromUtf8(path.c_str()));
        if (!file.open(QIODevice::ReadOnly)) return -ENOENT;
        const qint64 sz = file.size();
        if (sz < 0 || static_cast<std::uint64_t>(sz) > static_cast<std::uint64_t>(kMaxProfileReadBytes)) {
            return -EFBIG;
        }
        const QByteArray bytes = file.read(static_cast<qint64>(kMaxProfileReadBytes) + 1);
        file.close();
        if (static_cast<std::size_t>(bytes.size()) > kMaxProfileReadBytes) {
            return -EFBIG;
        }
        const auto *begin = reinterpret_cast<const std::uint8_t *>(bytes.constData());
        out.assign(begin, begin + bytes.size());
        return 0;
    }

    int writeBytes(const std::string &path, const std::vector<std::uint8_t> &data) override {
        if (path.empty()) return -EINVAL;
        QFile file(QString::fromUtf8(path.c_str()));
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return -EIO;
        if (!data.empty()) {
            const qint64 written = file.write(
                reinterpret_cast<const char *>(data.data()),
                static_cast<qint64>(data.size()));
            if (written != static_cast<qint64>(data.size())) {
                file.close();
                return -EIO;
            }
        }
        file.close();
        return 0;
    }
};

class GuiPlatformEnv final : public R8PlatformEnv {
public:
    GuiPlatformEnv(std::string mobo, std::string brand)
        : mobo_(std::move(mobo)), brand_(std::move(brand)) {}
    std::string motherboardName() const override { return mobo_; }
    std::string cpuBrandString() const override { return brand_; }
    bool isProcessRunning(const std::string &) const override { return false; }

private:
    std::string mobo_;
    std::string brand_;
};

class SysfsToPciControllerAdapter final : public R8PciSysfsController {
public:
    explicit SysfsToPciControllerAdapter(core::R8SysfsTransport *sysfs) : sysfs_(sysfs) {}
    int setDeviceEnabled(std::uint16_t vendorId, std::uint16_t deviceId, bool enable) override {
        if (!sysfs_) return -ENODEV;
        const core::PciDeviceToggleResult res =
            core::disableEnablePciDevice(*sysfs_, vendorId, deviceId, enable);
        return res.error;
    }

private:
    core::R8SysfsTransport *sysfs_;
};

QString formatHex64(std::uint64_t val, int width = 8) {
    return QStringLiteral("0x%1").arg(static_cast<qulonglong>(val), width, 16, QLatin1Char('0'));
}

QString formatErrno(int err) {
    if (err == 0) return QStringLiteral("0 (OK)");
    const int absErr = err < 0 ? -err : err;
    const char *msg = std::strerror(absErr);
    return QStringLiteral("%1 (%2)")
        .arg(err)
        .arg(msg ? QString::fromLatin1(msg) : QStringLiteral("error"));
}

QStringList splitNonEmptyCsv(const QString &text) {
    QStringList out;
    const QStringList raw = text.split(QLatin1Char(','));
    for (int i = 0; i < raw.size(); ++i) {
        const QString item = raw.at(i).trimmed();
        if (!item.isEmpty()) out.push_back(item);
    }
    return out;
}

bool parseCsvDoubles(const QString &text, std::vector<double> &out) {
    out.clear();
    const QStringList parts = splitNonEmptyCsv(text);
    for (int i = 0; i < parts.size(); ++i) {
        bool ok = false;
        const double v = parts.at(i).toDouble(&ok);
        if (!ok || !std::isfinite(v)) return false;
        out.push_back(v);
    }
    return true;
}

bool parseCsvInts(const QString &text, std::vector<int> &out) {
    out.clear();
    const QStringList parts = splitNonEmptyCsv(text);
    for (int i = 0; i < parts.size(); ++i) {
        bool ok = false;
        const int v = parts.at(i).toInt(&ok, 10);
        if (!ok) return false;
        out.push_back(v);
    }
    return true;
}

bool parseCsvUint8Array8(const QString &text, std::array<std::uint8_t, 8> &out) {
    out.fill(0u);
    const QStringList parts = splitNonEmptyCsv(text);
    if (parts.size() != 8) return false;
    for (int i = 0; i < 8; ++i) {
        bool ok = false;
        const int v = parts.at(i).toInt(&ok, 10);
        if (!ok || v < 0 || v > 255) return false;
        out[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v);
    }
    return true;
}

bool parseCsvStringArray8(const QString &text, std::array<std::string, 8> &out) {
    const QStringList parts = splitNonEmptyCsv(text);
    if (parts.size() != 8) return false;
    for (int i = 0; i < 8; ++i) {
        out[static_cast<std::size_t>(i)] = parts.at(i).toStdString();
    }
    return true;
}

bool parseHexOrDecUint64(const QString &text, std::uint64_t &out) {
    out = 0u;
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty()) return false;
    bool ok = false;
    qulonglong val = 0u;
    if (trimmed.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)) {
        val = trimmed.mid(2).toULongLong(&ok, 16);
    } else {
        val = trimmed.toULongLong(&ok, 10);
    }
    if (!ok) return false;
    out = static_cast<std::uint64_t>(val);
    return true;
}

QTableWidget *makeReadOnlyTable(const QString &objectName,
                                const QStringList &headers,
                                QWidget *parent) {
    auto *table = new QTableWidget(0, headers.size(), parent);
    table->setObjectName(objectName);
    table->setHorizontalHeaderLabels(headers);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->verticalHeader()->hide();
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    table->horizontalHeader()->setStretchLastSection(true);
    return table;
}

void appendRow3(QTableWidget *table,
                const QString &c0,
                const QString &c1,
                const QString &c2) {
    if (!table) return;
    const int r = table->rowCount();
    table->insertRow(r);
    table->setItem(r, 0, new QTableWidgetItem(c0));
    table->setItem(r, 1, new QTableWidgetItem(c1));
    table->setItem(r, 2, new QTableWidgetItem(c2));
}

void appendRow4(QTableWidget *table,
                const QString &c0,
                const QString &c1,
                const QString &c2,
                const QString &c3) {
    if (!table) return;
    const int r = table->rowCount();
    table->insertRow(r);
    table->setItem(r, 0, new QTableWidgetItem(c0));
    table->setItem(r, 1, new QTableWidgetItem(c1));
    table->setItem(r, 2, new QTableWidgetItem(c2));
    table->setItem(r, 3, new QTableWidgetItem(c3));
}

QString formatOpsLog(const std::vector<std::string> &ops) {
    QStringList list;
    for (std::size_t i = 0u; i < ops.size(); ++i) {
        list.push_back(QString::fromUtf8(ops[i].c_str()));
    }
    return list.join(QStringLiteral(", "));
}

QString joinQuirks(const std::vector<std::string> &quirks) {
    QStringList list;
    for (std::size_t i = 0u; i < quirks.size(); ++i) {
        list.push_back(QString::fromUtf8(quirks[i].c_str()));
    }
    return list.join(QStringLiteral(", "));
}

double computeFabricCurveMv(double freqMhz) {
    const double raw = 0.43352328 * freqMhz - 327.2098889;
    if (raw < 700.0) return 700.0;
    if (raw > 1150.0) return 1150.0;
    return raw;
}

QString formatByteCsv(const std::vector<int> &vals) {
    QStringList parts;
    for (std::size_t i = 0u; i < vals.size(); ++i) {
        parts.push_back(QString::number(vals[i]));
    }
    return parts.join(QStringLiteral(", "));
}

} // namespace

// ============================================================================
// R9D07IntelCtlPanel Construction & Configuration (ZERO HW / File / Timer I/O)
// ============================================================================

R9D07IntelCtlPanel::R9D07IntelCtlPanel(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      suppressDialogs_(ctx.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")),
      executionMode_(R84S04aMode::SafeHardwareWrite),
      generation_(Generation::NovaLakeCtl6),
      topo_(makeDefaultTopology()),
      mchbarBase_(0xfed10000ULL),
      lastStatusWasError_(false),
      lastError_(0),
      genCombo_(nullptr),
      modeCombo_(nullptr),
      mchbarEdit_(nullptr),
      moboEdit_(nullptr),
      cpuBrandEdit_(nullptr),
      transportLabel_(nullptr),
      statusBanner_(nullptr),
      mainTabs_(nullptr),
      auditAmdCheck_(nullptr),
      auditNvlCheck_(nullptr),
      auditGnrCheck_(nullptr),
      auditArlCheck_(nullptr),
      auditAdlCheck_(nullptr),
      auditOcLockCheck_(nullptr),
      auditOcEnCheck_(nullptr),
      auditOcOptInCheck_(nullptr),
      auditCoreCountSpin_(nullptr),
      auditHedtIdSpin_(nullptr),
      gnrHostDidEdit_(nullptr),
      gnr3258CountSpin_(nullptr),
      auditTable_(nullptr),
      nvlLvrRawEdit_(nullptr),
      nvlLvrIdxSpin_(nullptr),
      nvlLvrResultLabel_(nullptr),
      nvlStatusTable_(nullptr),
      vidCoreVidsEdit_(nullptr),
      vidCoreRatiosEdit_(nullptr),
      vidRingVidsEdit_(nullptr),
      vidRingRatiosEdit_(nullptr),
      vidFavoredEdit_(nullptr),
      vidSubTabs_(nullptr),
      vidCoreTable_(nullptr),
      vidRingTable_(nullptr),
      vidCurveWidget_(nullptr),
      voltageDomainCombo_(nullptr),
      voltageModeCombo_(nullptr),
      voltageMvEdit_(nullptr),
      fivrRailsCheck_(nullptr),
      ccd0PRatiosEdit_(nullptr),
      ccd0PCountsEdit_(nullptr),
      ccd0ERatiosEdit_(nullptr),
      ccd0ECountsEdit_(nullptr),
      ccd1PRatiosEdit_(nullptr),
      ccd1ERatiosEdit_(nullptr),
      synchPEdit_(nullptr),
      synchEEdit_(nullptr),
      ringRatioEdit_(nullptr),
      voltageRuleCheck_(nullptr),
      prioritizeCcd0Check_(nullptr),
      sortCoresBtn_(nullptr),
      specificCoreTable_(nullptr),
      fabCcd0MinSpin_(nullptr),
      fabCcd0MaxSpin_(nullptr),
      fabCcd1MinSpin_(nullptr),
      fabCcd1MaxSpin_(nullptr),
      fabFreqEdit_(nullptr),
      fabPreviewLabel_(nullptr),
      npuRatioEdit_(nullptr),
      npuSysfsCheck_(nullptr),
      nguRatioEdit_(nullptr),
      gtRatioEdit_(nullptr),
      memssRatioEdit_(nullptr),
      bclkCpuEdit_(nullptr),
      bclkPcieEdit_(nullptr),
      settingCombo_(nullptr),
      settingValueEdit_(nullptr),
      waterSpSpin_(nullptr),
      waterSummaryLabel_(nullptr),
      profileFormatCombo_(nullptr),
      profilePathEdit_(nullptr),
      profCpuBclkEdit_(nullptr),
      profSocBclkEdit_(nullptr),
      profPcieBclkEdit_(nullptr),
      profCoreRatiosEdit_(nullptr),
      profNguSpin_(nullptr),
      profGtSpin_(nullptr),
      profMemssSpin_(nullptr),
      profNpuSpin_(nullptr),
      profileApplyLiveCheck_(nullptr),
      profileTable_(nullptr),
      w790RailCombo_(nullptr),
      w790MvEdit_(nullptr),
      w890RailCombo_(nullptr),
      w890MvEdit_(nullptr),
      w890ProbeB4Check_(nullptr),
      z790IsDdr5Check_(nullptr),
      z790Domain2Combo_(nullptr),
      z790Domain2ValEdit_(nullptr),
      z790Domain2AuxEdit_(nullptr),
      gapsTable_(nullptr) {
    setObjectName(QStringLiteral("r9D07IntelCtlPanel"));
    setWindowTitle(QStringLiteral("Intel Multi-Gen Controls & W790/W890/Z790 (D07)"));

    coreModel_.initialize(topo_.physicalCores, 0, &topo_);
    buildUi();
    refreshDomainCombosForGeneration();
    populateSpecificCoreTable();
    updateTransportStatusLabel();
    updateFabricVoltagePreview();
    setBanner(QStringLiteral("Ready (D07 Intel Controls). No hardware I/O performed on startup."), false, 0);
}

R9D07IntelCtlPanel::~R9D07IntelCtlPanel() {}

void R9D07IntelCtlPanel::setConfirmHook(R9ConfirmHook hook) {
    confirmHook_ = std::move(hook);
}

void R9D07IntelCtlPanel::setSuppressDialogs(bool suppress) {
    suppressDialogs_ = suppress;
}

void R9D07IntelCtlPanel::setExecutionMode(R84S04aMode mode) {
    executionMode_ = mode;
    if (modeCombo_) {
        const int idx = (mode == R84S04aMode::SafeHardwareWrite) ? 0 : 1;
        if (modeCombo_->currentIndex() != idx) modeCombo_->setCurrentIndex(idx);
    }
    refreshDomainCombosForGeneration();
}

void R9D07IntelCtlPanel::setGeneration(Generation gen) {
    generation_ = gen;
    if (genCombo_) {
        const int idx = static_cast<int>(gen);
        if (genCombo_->currentIndex() != idx) genCombo_->setCurrentIndex(idx);
    }
    refreshDomainCombosForGeneration();
}

void R9D07IntelCtlPanel::setTopology(const R8CoreTopology &topo) {
    topo_ = topo;
    coreModel_.initialize(topo_.physicalCores, 0, &topo_);
    populateSpecificCoreTable();
    if (waterSpSpin_) {
        waterSpSpin_->setValue(topo_.overallSp);
    }
}

void R9D07IntelCtlPanel::setMchbarBase(std::uint64_t mchbarBase) {
    mchbarBase_ = mchbarBase;
    if (mchbarEdit_) {
        mchbarEdit_->setText(formatHex64(mchbarBase_, 8));
    }
}

void R9D07IntelCtlPanel::setPlatformInfo(const QString &motherboardName, const QString &cpuBrandString) {
    if (moboEdit_) moboEdit_->setText(motherboardName);
    if (cpuBrandEdit_) cpuBrandEdit_->setText(cpuBrandString);
}

void R9D07IntelCtlPanel::setPciSysfsTransport(std::shared_ptr<core::R8SysfsTransport> sysfs) {
    pciSysfsOverride_ = std::move(sysfs);
    updateTransportStatusLabel();
}

void R9D07IntelCtlPanel::setClkgen9595(std::shared_ptr<core::r84_s04a::R8Clkgen9595> clkgen) {
    clkgen_ = std::move(clkgen);
}

void R9D07IntelCtlPanel::setDynamicFreqControl(std::shared_ptr<core::r84_s04a::R8DynamicFreqControl> dynFreq) {
    dynFreq_ = std::move(dynFreq);
}

QString R9D07IntelCtlPanel::statusText() const {
    return statusBanner_ ? statusBanner_->text() : QString();
}

// ============================================================================
// UI Construction
// ============================================================================

void R9D07IntelCtlPanel::buildUi() {
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(8, 8, 8, 8);
    root->setSpacing(6);

    // Top configuration & offline capture/export toolbar
    auto *topGroup = new QGroupBox(QStringLiteral("Intel Controls Workbench (r9-intel-ctl 1:1 Parity)"), this);
    auto *topGrid = new QGridLayout(topGroup);
    topGrid->setSpacing(6);

    genCombo_ = new QComboBox(topGroup);
    genCombo_->setObjectName(QStringLiteral("d07GenCombo"));
    genCombo_->addItem(QStringLiteral("Nova Lake (intel_ctl6)"));
    genCombo_->addItem(QStringLiteral("Granite Rapids-SP (intel_ctl5)"));
    genCombo_->addItem(QStringLiteral("Arrow Lake (intel_ctl3)"));
    genCombo_->addItem(QStringLiteral("HEDT / >24C (intel_ctl2)"));
    genCombo_->addItem(QStringLiteral("Alder/Raptor Lake Z790 (intel_ctl)"));

    modeCombo_ = new QComboBox(topGroup);
    modeCombo_->setObjectName(QStringLiteral("d07ModeCombo"));
    modeCombo_->addItem(QStringLiteral("SafeHardwareWrite (Default)"));
    modeCombo_->addItem(QStringLiteral("FaithfulElfReplay (Quirk Audit)"));

    mchbarEdit_ = new QLineEdit(formatHex64(mchbarBase_, 8), topGroup);
    mchbarEdit_->setObjectName(QStringLiteral("d07MchbarEdit"));

    moboEdit_ = new QLineEdit(QStringLiteral("Generic Workstation Board"), topGroup);
    moboEdit_->setObjectName(QStringLiteral("d07MoboEdit"));

    cpuBrandEdit_ = new QLineEdit(QStringLiteral("Intel Xeon 6980P"), topGroup);
    cpuBrandEdit_->setObjectName(QStringLiteral("d07CpuBrandEdit"));

    auto *loadCapBtn = new QPushButton(QStringLiteral("Load Capture JSON…"), topGroup);
    loadCapBtn->setObjectName(QStringLiteral("d07LoadCaptureBtn"));
    auto *exportJsonBtn = new QPushButton(QStringLiteral("Export JSON…"), topGroup);
    exportJsonBtn->setObjectName(QStringLiteral("d07ExportJsonBtn"));
    auto *exportCsvBtn = new QPushButton(QStringLiteral("Export CSV…"), topGroup);
    exportCsvBtn->setObjectName(QStringLiteral("d07ExportCsvBtn"));

    transportLabel_ = new QLabel(topGroup);
    transportLabel_->setObjectName(QStringLiteral("d07TransportLabel"));
    transportLabel_->setWordWrap(true);

    topGrid->addWidget(new QLabel(QStringLiteral("Generation:"), topGroup), 0, 0);
    topGrid->addWidget(genCombo_, 0, 1);
    topGrid->addWidget(new QLabel(QStringLiteral("Safety Mode:"), topGroup), 0, 2);
    topGrid->addWidget(modeCombo_, 0, 3);
    topGrid->addWidget(new QLabel(QStringLiteral("MCHBAR:"), topGroup), 0, 4);
    topGrid->addWidget(mchbarEdit_, 0, 5);

    topGrid->addWidget(new QLabel(QStringLiteral("Board:"), topGroup), 1, 0);
    topGrid->addWidget(moboEdit_, 1, 1);
    topGrid->addWidget(new QLabel(QStringLiteral("CPU Brand:"), topGroup), 1, 2);
    topGrid->addWidget(cpuBrandEdit_, 1, 3);

    auto *ioBtnRow = new QHBoxLayout();
    ioBtnRow->addWidget(loadCapBtn);
    ioBtnRow->addWidget(exportJsonBtn);
    ioBtnRow->addWidget(exportCsvBtn);
    topGrid->addLayout(ioBtnRow, 1, 4, 1, 2);

    topGrid->addWidget(transportLabel_, 2, 0, 1, 6);
    root->addWidget(topGroup);

    // Main tabbed workbench covering all 13 subcommands
    mainTabs_ = new QTabWidget(this);
    mainTabs_->setObjectName(QStringLiteral("d07MainTabs"));
    mainTabs_->addTab(buildAuditAndStatusTab(), QStringLiteral("Launch Audit && NVL Status"));
    mainTabs_->addTab(buildVidTableTab(), QStringLiteral("GNR VID Table"));
    mainTabs_->addTab(buildVoltageAndRatiosTab(), QStringLiteral("Voltage && Ratios"));
    mainTabs_->addTab(buildFabricNpuWaterTab(), QStringLiteral("Fabric / NPU / NGU / GT / Water"));
    mainTabs_->addTab(buildProfilesTab(), QStringLiteral("Profiles (Save / Load)"));
    mainTabs_->addTab(buildGapsAndCaptureTab(), QStringLiteral("W790 / W890 / Z790 && Capture"));
    root->addWidget(mainTabs_, 1);

    statusBanner_ = r9MakeStatusBanner(this, QStringLiteral("d07StatusBanner"));
    root->addWidget(statusBanner_);

    connect(genCombo_, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D07IntelCtlPanel::onGenerationComboChanged);
    connect(modeCombo_, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D07IntelCtlPanel::onModeComboChanged);
    connect(loadCapBtn, &QPushButton::clicked, this, [this]() { loadOfflineCaptureFromFile(); });
    connect(exportJsonBtn, &QPushButton::clicked, this, [this]() { exportCurrentViewJson(); });
    connect(exportCsvBtn, &QPushButton::clicked, this, [this]() { exportCurrentViewCsv(); });
}

QWidget *R9D07IntelCtlPanel::buildAuditAndStatusTab() {
    auto *tab = new QWidget(mainTabs_);
    tab->setObjectName(QStringLiteral("d07AuditStatusTab"));
    auto *layout = new QVBoxLayout(tab);

    // 1. launch-audit group
    auto *auditGroup = new QGroupBox(QStringLiteral("Controls Launch Audit (launch-audit) && GNR-SP PCI Detection"), tab);
    auto *auditLayout = new QVBoxLayout(auditGroup);

    auto *flagsRow = new QHBoxLayout();
    auditAmdCheck_ = new QCheckBox(QStringLiteral("AMD"), auditGroup);
    auditAmdCheck_->setObjectName(QStringLiteral("d07AuditAmdCheck"));
    auditNvlCheck_ = new QCheckBox(QStringLiteral("NVL"), auditGroup);
    auditNvlCheck_->setObjectName(QStringLiteral("d07AuditNvlCheck"));
    auditNvlCheck_->setChecked(true);
    auditGnrCheck_ = new QCheckBox(QStringLiteral("GNR-SP"), auditGroup);
    auditGnrCheck_->setObjectName(QStringLiteral("d07AuditGnrCheck"));
    auditArlCheck_ = new QCheckBox(QStringLiteral("ARL"), auditGroup);
    auditArlCheck_->setObjectName(QStringLiteral("d07AuditArlCheck"));
    auditAdlCheck_ = new QCheckBox(QStringLiteral("ADL"), auditGroup);
    auditAdlCheck_->setObjectName(QStringLiteral("d07AuditAdlCheck"));
    auditOcLockCheck_ = new QCheckBox(QStringLiteral("NVL OC Lock"), auditGroup);
    auditOcLockCheck_->setObjectName(QStringLiteral("d07AuditOcLockCheck"));
    auditOcEnCheck_ = new QCheckBox(QStringLiteral("NVL OC Enabled"), auditGroup);
    auditOcEnCheck_->setObjectName(QStringLiteral("d07AuditOcEnCheck"));
    auditOcEnCheck_->setChecked(true);
    auditOcOptInCheck_ = new QCheckBox(QStringLiteral("NVL OC OptIn"), auditGroup);
    auditOcOptInCheck_->setObjectName(QStringLiteral("d07AuditOcOptInCheck"));
    auditOcOptInCheck_->setChecked(true);

    flagsRow->addWidget(auditAmdCheck_);
    flagsRow->addWidget(auditNvlCheck_);
    flagsRow->addWidget(auditGnrCheck_);
    flagsRow->addWidget(auditArlCheck_);
    flagsRow->addWidget(auditAdlCheck_);
    flagsRow->addWidget(auditOcLockCheck_);
    flagsRow->addWidget(auditOcEnCheck_);
    flagsRow->addWidget(auditOcOptInCheck_);
    auditLayout->addLayout(flagsRow);

    auto *paramRow = new QHBoxLayout();
    auditCoreCountSpin_ = new QSpinBox(auditGroup);
    auditCoreCountSpin_->setObjectName(QStringLiteral("d07AuditCoreCountSpin"));
    auditCoreCountSpin_->setRange(1, 256);
    auditCoreCountSpin_->setValue(8);

    auditHedtIdSpin_ = new QSpinBox(auditGroup);
    auditHedtIdSpin_->setObjectName(QStringLiteral("d07AuditHedtIdSpin"));
    auditHedtIdSpin_->setRange(-1, 64);
    auditHedtIdSpin_->setValue(-1);

    auto *runAuditBtn = new QPushButton(QStringLiteral("Run Launch Audit"), auditGroup);
    runAuditBtn->setObjectName(QStringLiteral("d07LaunchAuditBtn"));
    auto *probeLiveBtn = new QPushButton(QStringLiteral("Probe Live Host"), auditGroup);
    probeLiveBtn->setObjectName(QStringLiteral("d07ProbeLiveAuditBtn"));

    gnrHostDidEdit_ = new QLineEdit(QStringLiteral("0x09a0"), auditGroup);
    gnrHostDidEdit_->setObjectName(QStringLiteral("d07GnrHostDidEdit"));
    gnr3258CountSpin_ = new QSpinBox(auditGroup);
    gnr3258CountSpin_->setObjectName(QStringLiteral("d07Gnr3258CountSpin"));
    gnr3258CountSpin_->setRange(0, 16);
    gnr3258CountSpin_->setValue(1);
    auto *detectGnrBtn = new QPushButton(QStringLiteral("Audit GNR-SP PCI"), auditGroup);
    detectGnrBtn->setObjectName(QStringLiteral("d07DetectGnrBtn"));

    paramRow->addWidget(new QLabel(QStringLiteral("Cores:"), auditGroup));
    paramRow->addWidget(auditCoreCountSpin_);
    paramRow->addWidget(new QLabel(QStringLiteral("HEDT ID:"), auditGroup));
    paramRow->addWidget(auditHedtIdSpin_);
    paramRow->addWidget(runAuditBtn);
    paramRow->addWidget(probeLiveBtn);
    paramRow->addWidget(new QLabel(QStringLiteral("Host DID:"), auditGroup));
    paramRow->addWidget(gnrHostDidEdit_);
    paramRow->addWidget(new QLabel(QStringLiteral("8086:3258 #:"), auditGroup));
    paramRow->addWidget(gnr3258CountSpin_);
    paramRow->addWidget(detectGnrBtn);
    auditLayout->addLayout(paramRow);

    QStringList auditHeaders;
    auditHeaders << QStringLiteral("Field") << QStringLiteral("Value") << QStringLiteral("Notes");
    auditTable_ = makeReadOnlyTable(QStringLiteral("d07LaunchAuditTable"), auditHeaders, auditGroup);
    auditLayout->addWidget(auditTable_);
    layout->addWidget(auditGroup, 1);

    // 2. nvl-status group
    auto *nvlGroup = new QGroupBox(QStringLiteral("Nova Lake Live Status && LVR Target (nvl-status)"), tab);
    auto *nvlLayout = new QVBoxLayout(nvlGroup);

    auto *nvlRow = new QHBoxLayout();
    auto *nvlReadBtn = new QPushButton(QStringLiteral("Read NVL Status (Live)"), nvlGroup);
    nvlReadBtn->setObjectName(QStringLiteral("d07NvlStatusBtn"));
    nvlLvrRawEdit_ = new QLineEdit(QStringLiteral("512"), nvlGroup);
    nvlLvrRawEdit_->setObjectName(QStringLiteral("d07NvlLvrRawEdit"));
    nvlLvrIdxSpin_ = new QSpinBox(nvlGroup);
    nvlLvrIdxSpin_->setObjectName(QStringLiteral("d07NvlLvrIdxSpin"));
    nvlLvrIdxSpin_->setRange(0, 7);
    nvlLvrIdxSpin_->setValue(1);
    auto *lvrBtn = new QPushButton(QStringLiteral("Compute LVR Target (Q13)"), nvlGroup);
    lvrBtn->setObjectName(QStringLiteral("d07NvlLvrBtn"));
    nvlLvrResultLabel_ = new QLabel(QStringLiteral("LVR: --"), nvlGroup);
    nvlLvrResultLabel_->setObjectName(QStringLiteral("d07NvlLvrResultLabel"));

    nvlRow->addWidget(nvlReadBtn);
    nvlRow->addWidget(new QLabel(QStringLiteral("LVR Raw:"), nvlGroup));
    nvlRow->addWidget(nvlLvrRawEdit_);
    nvlRow->addWidget(new QLabel(QStringLiteral("Index (0..3):"), nvlGroup));
    nvlRow->addWidget(nvlLvrIdxSpin_);
    nvlRow->addWidget(lvrBtn);
    nvlRow->addWidget(nvlLvrResultLabel_, 1);
    nvlLayout->addLayout(nvlRow);

    QStringList nvlHeaders;
    nvlHeaders << QStringLiteral("Telemetry Metric") << QStringLiteral("Value") << QStringLiteral("Source / Raw");
    nvlStatusTable_ = makeReadOnlyTable(QStringLiteral("d07NvlStatusTable"), nvlHeaders, nvlGroup);
    nvlLayout->addWidget(nvlStatusTable_);
    layout->addWidget(nvlGroup, 1);

    connect(runAuditBtn, &QPushButton::clicked, this, [this]() { runLaunchAudit(); });
    connect(probeLiveBtn, &QPushButton::clicked, this, [this]() {
        if (!ctx_.transports.lowLevel) {
            setBanner(QStringLiteral("Live host probe unavailable: no live low-level bus bound."), true, -ENODEV);
            return;
        }
        const std::string vendor = readGuiCpuidVendor(*ctx_.transports.lowLevel);
        std::uint32_t vidDid = 0u;
        const int pciRc = ctx_.transports.lowLevel->pciRead(0u, 0u, 0u, 0x00u, 4, vidDid);
        if (pciRc != 0) {
            setBanner(QStringLiteral("Live host probe failed reading PCI 00:00.0: %1").arg(formatErrno(pciRc)),
                      true, pciRc);
            return;
        }
        const std::uint16_t hv = static_cast<std::uint16_t>(vidDid & 0xffffu);
        const std::uint16_t hd = static_cast<std::uint16_t>((vidDid >> 16) & 0xffffu);
        const bool isAmd = (hv == 0x1022u || vendor == "AuthenticAMD");

        std::uint32_t leaf1Eax = 0u;
        std::uint32_t cpuFam = 0u;
        std::uint32_t cpuMod = 0u;
        std::vector<core::PciIdEntry> devs;
        devs.push_back(core::PciIdEntry(hv, hd));
        int count3258 = 0;
        bool sawHedt3251 = false;

        if (!isAmd) {
            const core::CpuIdReply r1 = ctx_.transports.lowLevel->cpuid(0u, 1u, 0u);
            if (r1.error == 0 && r1.words[0] != 0u) {
                leaf1Eax = r1.words[0];
                const std::uint32_t baseFam = (leaf1Eax >> 8) & 0x0Fu;
                const std::uint32_t extFam  = (leaf1Eax >> 20) & 0xFFu;
                const std::uint32_t baseMod = (leaf1Eax >> 4) & 0x0Fu;
                const std::uint32_t extMod  = (leaf1Eax >> 16) & 0x0Fu;
                cpuFam = (baseFam == 0x0Fu) ? (baseFam + extFam) : baseFam;
                cpuMod = (baseFam == 0x06u || baseFam == 0x0Fu) ? ((extMod << 4) | baseMod) : baseMod;
            }
            core::R8SysfsTransport *sysfs =
                pciSysfsOverride_ ? pciSysfsOverride_.get() : ctx_.transports.pciSysfs.get();
            if (leaf1Eax != 0u && sysfs) {
                std::vector<core::MockPciSysfsDevice> sysDevs;
                if (sysfs->listPciDevices(sysDevs) == 0) {
                    for (std::size_t i = 0u; i < sysDevs.size(); ++i) {
                        if (!sysDevs[i].readable) continue;
                        if (core::r84_s04a::matchPciSysfsIds(sysDevs[i].vendorText, sysDevs[i].deviceText,
                                                             0x8086u, 0x3251u, R84S04aMode::SafeHardwareWrite)) {
                            sawHedt3251 = true;
                        }
                        if (core::r84_s04a::matchPciSysfsIds(sysDevs[i].vendorText, sysDevs[i].deviceText,
                                                             0x8086u, 0x3258u, R84S04aMode::SafeHardwareWrite)) {
                            devs.push_back(core::PciIdEntry(0x8086u, 0x3258u));
                            ++count3258;
                        }
                    }
                }
            }
        }

        const bool isNvl = (!isAmd && hv == 0x8086u && hd >= 0xD700u && hd <= 0xD740u);
        const bool gnrSpR8 = (!isAmd && core::detectGnrSpR8(hv, hd, devs, leaf1Eax));
        const bool isArl = (!isAmd && !isNvl && !gnrSpR8 &&
                            ((hv == 0x8086u && hd >= 0x7D00u && hd <= 0x7FFFu) ||
                             (cpuFam == 6u && (cpuMod == 0xC5u || cpuMod == 0xC6u || cpuMod == 0xB5u))));
        const bool isAdl = (!isAmd && !isNvl && !gnrSpR8 && !isArl &&
                            ((hv == 0x8086u &&
                              (hd == 0x4648u || hd == 0x4660u || hd == 0x4668u ||
                               (hd >= 0xA700u && hd <= 0xA780u))) ||
                             (cpuFam == 6u &&
                              (cpuMod == 0x97u || cpuMod == 0x9Au || cpuMod == 0xBEu ||
                               cpuMod == 0xB7u || cpuMod == 0xBAu || cpuMod == 0xBFu))));
        const int hedtId = (!isAmd && ((cpuFam == 6u && (cpuMod == 0x8Fu || cpuMod == 0xCFu)) || sawHedt3251))
                               ? 0
                               : -1;

        if (auditAmdCheck_) auditAmdCheck_->setChecked(isAmd);
        if (auditNvlCheck_) auditNvlCheck_->setChecked(isNvl);
        if (auditGnrCheck_) auditGnrCheck_->setChecked(gnrSpR8);
        if (auditArlCheck_) auditArlCheck_->setChecked(isArl);
        if (auditAdlCheck_) auditAdlCheck_->setChecked(isAdl);
        if (auditHedtIdSpin_) auditHedtIdSpin_->setValue(hedtId);
        if (gnrHostDidEdit_) gnrHostDidEdit_->setText(formatHex64(hd, 4));
        if (gnr3258CountSpin_) gnr3258CountSpin_->setValue(count3258);
        if (!isAmd && leaf1Eax != 0u && auditCoreCountSpin_) {
            const unsigned liveCores = detectGuiLiveCoreCount(*ctx_.transports.lowLevel);
            if (liveCores > 0u) {
                auditCoreCountSpin_->setValue(static_cast<int>(liveCores));
            }
        }
        runLaunchAudit();
        if (auditTable_) {
            appendRow3(auditTable_, QStringLiteral("detectGnrSpR8"),
                       gnrSpR8 ? QStringLiteral("true") : QStringLiteral("false"),
                       QStringLiteral("Live PCI 00:00.0 + CPUID leaf 1 EAX=%1").arg(formatHex64(leaf1Eax, 8)));
        }
    });
    connect(detectGnrBtn, &QPushButton::clicked, this, [this]() { runGnrSpDetectAudit(); });
    connect(nvlReadBtn, &QPushButton::clicked, this, [this]() { refreshNvlStatus(); });
    connect(lvrBtn, &QPushButton::clicked, this, [this]() { computeNvlLvrTarget(); });
    return tab;
}

QWidget *R9D07IntelCtlPanel::buildVidTableTab() {
    auto *tab = new QWidget(mainTabs_);
    tab->setObjectName(QStringLiteral("d07VidTableTab"));
    auto *layout = new QVBoxLayout(tab);

    auto *inputGroup = new QGroupBox(QStringLiteral("GNR / NVL VID Table Inputs (gnr-vidtable)"), tab);
    auto *grid = new QGridLayout(inputGroup);

    vidCoreVidsEdit_ = new QLineEdit(QStringLiteral("1120, 1140, 1160, 1180, 1020, 1030, 1040, 1050"), inputGroup);
    vidCoreVidsEdit_->setObjectName(QStringLiteral("d07VidCoreVidsEdit"));
    vidCoreRatiosEdit_ = new QLineEdit(QStringLiteral("55, 55, 54, 54, 44, 44, 43, 43"), inputGroup);
    vidCoreRatiosEdit_->setObjectName(QStringLiteral("d07VidCoreRatiosEdit"));
    vidRingVidsEdit_ = new QLineEdit(QStringLiteral("950, 980"), inputGroup);
    vidRingVidsEdit_->setObjectName(QStringLiteral("d07VidRingVidsEdit"));
    vidRingRatiosEdit_ = new QLineEdit(QStringLiteral("40, 42"), inputGroup);
    vidRingRatiosEdit_->setObjectName(QStringLiteral("d07VidRingRatiosEdit"));
    vidFavoredEdit_ = new QLineEdit(QStringLiteral("0, 1"), inputGroup);
    vidFavoredEdit_->setObjectName(QStringLiteral("d07VidFavoredEdit"));

    auto *buildBtn = new QPushButton(QStringLiteral("Build VID Table"), inputGroup);
    buildBtn->setObjectName(QStringLiteral("d07BuildVidTableBtn"));
    auto *fromTopoBtn = new QPushButton(QStringLiteral("Load From Topology"), inputGroup);
    fromTopoBtn->setObjectName(QStringLiteral("d07LoadTopoVidBtn"));
    auto *liveVidBtn = new QPushButton(QStringLiteral("Read Live VID Table"), inputGroup);
    liveVidBtn->setObjectName(QStringLiteral("d07LiveVidTableBtn"));

    grid->addWidget(new QLabel(QStringLiteral("Core VIDs (mV):"), inputGroup), 0, 0);
    grid->addWidget(vidCoreVidsEdit_, 0, 1);
    grid->addWidget(new QLabel(QStringLiteral("Core Ratios:"), inputGroup), 0, 2);
    grid->addWidget(vidCoreRatiosEdit_, 0, 3);
    grid->addWidget(new QLabel(QStringLiteral("Ring VIDs (mV):"), inputGroup), 1, 0);
    grid->addWidget(vidRingVidsEdit_, 1, 1);
    grid->addWidget(new QLabel(QStringLiteral("Ring Ratios:"), inputGroup), 1, 2);
    grid->addWidget(vidRingRatiosEdit_, 1, 3);
    grid->addWidget(new QLabel(QStringLiteral("Favored Indices:"), inputGroup), 2, 0);
    grid->addWidget(vidFavoredEdit_, 2, 1);

    auto *btnBox = new QHBoxLayout();
    btnBox->addWidget(buildBtn);
    btnBox->addWidget(fromTopoBtn);
    btnBox->addWidget(liveVidBtn);
    grid->addLayout(btnBox, 2, 2, 1, 2);
    layout->addWidget(inputGroup);

    vidSubTabs_ = new QTabWidget(tab);
    vidSubTabs_->setObjectName(QStringLiteral("d07VidSubTabs"));

    QStringList coreHeaders;
    coreHeaders << QStringLiteral("Core") << QStringLiteral("Favored")
                << QStringLiteral("Ratio") << QStringLiteral("VID (mV)");
    vidCoreTable_ = makeReadOnlyTable(QStringLiteral("d07VidCoreTable"), coreHeaders, vidSubTabs_);

    QStringList ringHeaders;
    ringHeaders << QStringLiteral("Ring") << QStringLiteral("Ratio") << QStringLiteral("VID (mV)");
    vidRingTable_ = makeReadOnlyTable(QStringLiteral("d07VidRingTable"), ringHeaders, vidSubTabs_);

    vidSubTabs_->addTab(vidCoreTable_, QStringLiteral("Core"));
    vidSubTabs_->addTab(vidRingTable_, QStringLiteral("Ring"));
    layout->addWidget(vidSubTabs_, 1);

    vidCurveWidget_ = new R9SimpleCurveWidget(tab);
    vidCurveWidget_->setObjectName(QStringLiteral("d07VidCurveWidget"));
    vidCurveWidget_->setTitle(QStringLiteral("GNR / NVL Core VID Profile"));
    vidCurveWidget_->setAxisLabels(QStringLiteral("Core Index"), QStringLiteral("VID (mV)"));
    layout->addWidget(vidCurveWidget_);

    connect(buildBtn, &QPushButton::clicked, this, [this]() { rebuildGnrVidTable(); });
    connect(fromTopoBtn, &QPushButton::clicked, this, [this]() { loadVidTableFromTopology(); });
    connect(liveVidBtn, &QPushButton::clicked, this, [this]() {
        if (!requireIntelLiveBus(QStringLiteral("GNR VID table live read"))) {
            return;
        }
        const bool isNvl = (generation_ == Generation::NovaLakeCtl6);
        const std::uint32_t allowedMask = isNvl
                                              ? static_cast<std::uint32_t>(core::kIntelGenNvl)
                                              : static_cast<std::uint32_t>(core::kIntelGenGnr | core::kIntelGenNvl);
        std::string genDetail;
        const int genRc = core::r9RequireIntelLiveGen(ctx_.transports, allowedMask, &genDetail);
        if (genRc != 0) {
            const QString hostStr = genDetail.empty()
                                        ? QStringLiteral("unsupported Intel generation")
                                        : QString::fromUtf8(genDetail.c_str());
            const QString reqStr = isNvl ? QStringLiteral("Nova Lake")
                                         : QStringLiteral("Granite Rapids / Nova Lake");
            setBanner(QStringLiteral("GNR VID table live read refused: requires %1 (host: %2) [%3].")
                          .arg(reqStr)
                          .arg(hostStr)
                          .arg(formatErrno(genRc)),
                      true, -ENODEV);
            return;
        }
        std::vector<double> coreVids;
        std::vector<int> coreRatios;
        const unsigned n = topo_.physicalCores > 0u ? topo_.physicalCores : 1u;
        for (unsigned i = 0u; i < n; ++i) {
            std::uint8_t fusedRatio = 0u;
            int rc = core::r84_s04a::rdFusedPcRatio(*ctx_.transports.lowLevel, topo_, i, isNvl, fusedRatio);
            if (rc != 0) {
                setBanner(QStringLiteral("Live VID table failed reading fused ratio for core %1: %2")
                              .arg(i)
                              .arg(formatErrno(rc)),
                          true, rc);
                return;
            }
            double freqMhz = 0.0;
            int vidMv = 0;
            rc = core::r84_s04a::rdCorePllRatioVoltageNew(*ctx_.transports.lowLevel, i, freqMhz, vidMv);
            if (rc != 0) {
                setBanner(QStringLiteral("Live VID table failed reading MSR 0x196 for core %1: %2")
                              .arg(i)
                              .arg(formatErrno(rc)),
                          true, rc);
                return;
            }
            coreRatios.push_back(static_cast<int>(fusedRatio));
            coreVids.push_back(static_cast<double>(vidMv));
        }
        std::vector<double> ringVids;
        std::vector<int> ringRatios;
        std::uint64_t msr620 = 0u;
        if (ctx_.transports.lowLevel->msrRead(0u, 0x620u, msr620) == 0) {
            ringRatios.push_back(static_cast<int>(msr620 & 0x7fu));
            ringVids.push_back(950.0);
        }
        const GnrVidTableModel model =
            core::r84_s04a::buildGnrVidTable(coreVids, coreRatios, ringVids, ringRatios, topo_.favoredIndices);
        if (model.error != 0) {
            setBanner(QStringLiteral("Live VID table build failed: %1").arg(formatErrno(model.error)),
                      true, model.error);
            return;
        }
        populateVidTableUi(model);
        setBanner(QStringLiteral("Live GNR VID Table refreshed (%1 cores).").arg(static_cast<int>(model.coreRows.size())),
                  false, 0);
    });
    return tab;
}

QWidget *R9D07IntelCtlPanel::buildVoltageAndRatiosTab() {
    auto *tab = new QWidget(mainTabs_);
    tab->setObjectName(QStringLiteral("d07VoltageRatiosTab"));
    auto *layout = new QVBoxLayout(tab);

    // 4. apply-voltage group
    auto *voltGroup = new QGroupBox(QStringLiteral("Domain Voltage Control (apply-voltage, write-gated)"), tab);
    auto *voltRow = new QHBoxLayout(voltGroup);

    voltageDomainCombo_ = new QComboBox(voltGroup);
    voltageDomainCombo_->setObjectName(QStringLiteral("d07VoltageDomainCombo"));

    voltageModeCombo_ = new QComboBox(voltGroup);
    voltageModeCombo_->setObjectName(QStringLiteral("d07VoltageModeCombo"));
    voltageModeCombo_->addItem(QStringLiteral("Adaptive"));
    voltageModeCombo_->addItem(QStringLiteral("Manual"));
    voltageModeCombo_->addItem(QStringLiteral("Offset"));

    voltageMvEdit_ = new QLineEdit(QStringLiteral("1200"), voltGroup);
    voltageMvEdit_->setObjectName(QStringLiteral("d07VoltageMvEdit"));

    fivrRailsCheck_ = new QCheckBox(QStringLiteral("Additional FIVR Rails (10)"), voltGroup);
    fivrRailsCheck_->setObjectName(QStringLiteral("d07FivrRailsCheck"));

    auto *applyVoltBtn = new QPushButton(QStringLiteral("Apply Voltage…"), voltGroup);
    applyVoltBtn->setObjectName(QStringLiteral("d07ApplyVoltageBtn"));

    voltRow->addWidget(new QLabel(QStringLiteral("Domain:"), voltGroup));
    voltRow->addWidget(voltageDomainCombo_, 1);
    voltRow->addWidget(new QLabel(QStringLiteral("Mode:"), voltGroup));
    voltRow->addWidget(voltageModeCombo_);
    voltRow->addWidget(new QLabel(QStringLiteral("Value (mV):"), voltGroup));
    voltRow->addWidget(voltageMvEdit_);
    voltRow->addWidget(fivrRailsCheck_);
    voltRow->addWidget(applyVoltBtn);
    layout->addWidget(voltGroup);

    // 5. apply-ratios group
    auto *ratioGroup = new QGroupBox(QStringLiteral("Turbo Ratio Limits, Synch All P/E && Ring (apply-ratios, write-gated)"), tab);
    auto *ratioGrid = new QGridLayout(ratioGroup);

    ccd0PRatiosEdit_ = new QLineEdit(QStringLiteral("55, 55, 54, 54, 53, 53, 52, 52"), ratioGroup);
    ccd0PRatiosEdit_->setObjectName(QStringLiteral("d07Ccd0PRatiosEdit"));
    ccd0PCountsEdit_ = new QLineEdit(QStringLiteral("1, 2, 3, 4, 5, 6, 7, 8"), ratioGroup);
    ccd0PCountsEdit_->setObjectName(QStringLiteral("d07Ccd0PCountsEdit"));
    ccd0ERatiosEdit_ = new QLineEdit(QStringLiteral("44, 44, 43, 43, 42, 42, 41, 41"), ratioGroup);
    ccd0ERatiosEdit_->setObjectName(QStringLiteral("d07Ccd0ERatiosEdit"));
    ccd0ECountsEdit_ = new QLineEdit(QStringLiteral("1, 2, 3, 4, 5, 6, 7, 8"), ratioGroup);
    ccd0ECountsEdit_->setObjectName(QStringLiteral("d07Ccd0ECountsEdit"));
    ccd1PRatiosEdit_ = new QLineEdit(QStringLiteral("54, 54, 53, 53, 52, 52, 51, 51"), ratioGroup);
    ccd1PRatiosEdit_->setObjectName(QStringLiteral("d07Ccd1PRatiosEdit"));
    ccd1ERatiosEdit_ = new QLineEdit(QStringLiteral("43, 43, 42, 42, 41, 41, 40, 40"), ratioGroup);
    ccd1ERatiosEdit_->setObjectName(QStringLiteral("d07Ccd1ERatiosEdit"));

    auto *applyRatiosBtn = new QPushButton(QStringLiteral("Apply Ratio Limits…"), ratioGroup);
    applyRatiosBtn->setObjectName(QStringLiteral("d07ApplyRatiosBtn"));

    synchPEdit_ = new QLineEdit(QStringLiteral("54.5"), ratioGroup);
    synchPEdit_->setObjectName(QStringLiteral("d07SynchPEdit"));
    auto *synchPBtn = new QPushButton(QStringLiteral("Synch All P…"), ratioGroup);
    synchPBtn->setObjectName(QStringLiteral("d07SynchPBtn"));

    synchEEdit_ = new QLineEdit(QStringLiteral("43.5"), ratioGroup);
    synchEEdit_->setObjectName(QStringLiteral("d07SynchEEdit"));
    auto *synchEBtn = new QPushButton(QStringLiteral("Synch All E…"), ratioGroup);
    synchEBtn->setObjectName(QStringLiteral("d07SynchEBtn"));

    ringRatioEdit_ = new QLineEdit(QStringLiteral("42"), ratioGroup);
    ringRatioEdit_->setObjectName(QStringLiteral("d07RingRatioEdit"));
    auto *applyRingBtn = new QPushButton(QStringLiteral("Apply Ring…"), ratioGroup);
    applyRingBtn->setObjectName(QStringLiteral("d07ApplyRingBtn"));

    ratioGrid->addWidget(new QLabel(QStringLiteral("CCD0 P-TRL (8):"), ratioGroup), 0, 0);
    ratioGrid->addWidget(ccd0PRatiosEdit_, 0, 1);
    ratioGrid->addWidget(new QLabel(QStringLiteral("CCD0 P-Cnt (8):"), ratioGroup), 0, 2);
    ratioGrid->addWidget(ccd0PCountsEdit_, 0, 3);
    ratioGrid->addWidget(new QLabel(QStringLiteral("CCD0 E-TRL (8):"), ratioGroup), 1, 0);
    ratioGrid->addWidget(ccd0ERatiosEdit_, 1, 1);
    ratioGrid->addWidget(new QLabel(QStringLiteral("CCD0 E-Cnt (8):"), ratioGroup), 1, 2);
    ratioGrid->addWidget(ccd0ECountsEdit_, 1, 3);
    ratioGrid->addWidget(new QLabel(QStringLiteral("CCD1 P-TRL (8):"), ratioGroup), 2, 0);
    ratioGrid->addWidget(ccd1PRatiosEdit_, 2, 1);
    ratioGrid->addWidget(new QLabel(QStringLiteral("CCD1 E-TRL (8):"), ratioGroup), 2, 2);
    ratioGrid->addWidget(ccd1ERatiosEdit_, 2, 3);
    ratioGrid->addWidget(applyRatiosBtn, 2, 4);

    auto *quickRow = new QHBoxLayout();
    quickRow->addWidget(new QLabel(QStringLiteral("Synch All P:"), ratioGroup));
    quickRow->addWidget(synchPEdit_);
    quickRow->addWidget(synchPBtn);
    quickRow->addWidget(new QLabel(QStringLiteral("Synch All E:"), ratioGroup));
    quickRow->addWidget(synchEEdit_);
    quickRow->addWidget(synchEBtn);
    quickRow->addWidget(new QLabel(QStringLiteral("Ring:"), ratioGroup));
    quickRow->addWidget(ringRatioEdit_);
    quickRow->addWidget(applyRingBtn);
    ratioGrid->addLayout(quickRow, 3, 0, 1, 5);
    layout->addWidget(ratioGroup);

    // Specific Core Matrix (specific_core_widget + Q17 12345 suffix)
    auto *coreGroup = new QGroupBox(QStringLiteral("Specific Core Matrix (Per-Core Ratio / Granular Q17 / Voltage Rule)"), tab);
    auto *coreLayout = new QVBoxLayout(coreGroup);

    auto *coreToolRow = new QHBoxLayout();
    voltageRuleCheck_ = new QCheckBox(QStringLiteral("Voltage Rule"), coreGroup);
    voltageRuleCheck_->setObjectName(QStringLiteral("d07VoltageRuleCheck"));
    prioritizeCcd0Check_ = new QCheckBox(QStringLiteral("Prioritize CCD0"), coreGroup);
    prioritizeCcd0Check_->setObjectName(QStringLiteral("d07PrioritizeCcd0Check"));
    sortCoresBtn_ = new QPushButton(QStringLiteral("Sort by Rank"), coreGroup);
    sortCoresBtn_->setObjectName(QStringLiteral("d07SortCoresBtn"));
    auto *synchOvrBtn = new QPushButton(QStringLiteral("Synch All Overrides"), coreGroup);
    synchOvrBtn->setObjectName(QStringLiteral("d07SynchOverridesBtn"));
    auto *applyCoresBtn = new QPushButton(QStringLiteral("Apply Specific Cores…"), coreGroup);
    applyCoresBtn->setObjectName(QStringLiteral("d07ApplySpecificCoresBtn"));

    coreToolRow->addWidget(voltageRuleCheck_);
    coreToolRow->addWidget(prioritizeCcd0Check_);
    coreToolRow->addWidget(sortCoresBtn_);
    coreToolRow->addWidget(synchOvrBtn);
    coreToolRow->addStretch(1);
    coreToolRow->addWidget(applyCoresBtn);
    coreLayout->addLayout(coreToolRow);

    QStringList coreHeaders;
    coreHeaders << QStringLiteral("Core") << QStringLiteral("CCD")
                << QStringLiteral("Type") << QStringLiteral("Rank")
                << QStringLiteral("Fused Ratio") << QStringLiteral("Fused VID (mV)")
                << QStringLiteral("Target Ratio") << QStringLiteral("Override");
    specificCoreTable_ = new QTableWidget(0, coreHeaders.size(), coreGroup);
    specificCoreTable_->setObjectName(QStringLiteral("d07SpecificCoreTable"));
    specificCoreTable_->setHorizontalHeaderLabels(coreHeaders);
    specificCoreTable_->verticalHeader()->hide();
    specificCoreTable_->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    specificCoreTable_->horizontalHeader()->setStretchLastSection(true);
    coreLayout->addWidget(specificCoreTable_);
    layout->addWidget(coreGroup, 1);

    connect(fivrRailsCheck_, &QCheckBox::toggled, this, [this](bool) { refreshDomainCombosForGeneration(); });
    connect(applyVoltBtn, &QPushButton::clicked, this, [this]() { applyVoltage(); });
    connect(applyRatiosBtn, &QPushButton::clicked, this, [this]() { applyRatios(); });
    connect(synchPBtn, &QPushButton::clicked, this, [this]() { applySynchAllP(); });
    connect(synchEBtn, &QPushButton::clicked, this, [this]() { applySynchAllE(); });
    connect(applyRingBtn, &QPushButton::clicked, this, [this]() { applyRingRatio(); });
    connect(sortCoresBtn_, &QPushButton::clicked, this, &R9D07IntelCtlPanel::toggleSpecificCoreSort);
    connect(synchOvrBtn, &QPushButton::clicked, this, &R9D07IntelCtlPanel::synchSpecificCoreOverrides);
    connect(applyCoresBtn, &QPushButton::clicked, this, [this]() { applySpecificCores(); });
    return tab;
}

QWidget *R9D07IntelCtlPanel::buildFabricNpuWaterTab() {
    auto *tab = new QWidget(mainTabs_);
    tab->setObjectName(QStringLiteral("d07FabricNpuWaterTab"));
    auto *layout = new QVBoxLayout(tab);

    // 6. apply-fabric group
    auto *fabGroup = new QGroupBox(QStringLiteral("Fabric / UFS Ratio && Voltage Curve (apply-fabric, write-gated)"), tab);
    auto *fabRow = new QHBoxLayout(fabGroup);

    fabCcd0MinSpin_ = new QSpinBox(fabGroup);
    fabCcd0MinSpin_->setObjectName(QStringLiteral("d07FabCcd0MinSpin"));
    fabCcd0MinSpin_->setRange(1, 100);
    fabCcd0MinSpin_->setValue(24);
    fabCcd0MaxSpin_ = new QSpinBox(fabGroup);
    fabCcd0MaxSpin_->setObjectName(QStringLiteral("d07FabCcd0MaxSpin"));
    fabCcd0MaxSpin_->setRange(1, 100);
    fabCcd0MaxSpin_->setValue(42);
    fabCcd1MinSpin_ = new QSpinBox(fabGroup);
    fabCcd1MinSpin_->setObjectName(QStringLiteral("d07FabCcd1MinSpin"));
    fabCcd1MinSpin_->setRange(1, 100);
    fabCcd1MinSpin_->setValue(24);
    fabCcd1MaxSpin_ = new QSpinBox(fabGroup);
    fabCcd1MaxSpin_->setObjectName(QStringLiteral("d07FabCcd1MaxSpin"));
    fabCcd1MaxSpin_->setRange(1, 100);
    fabCcd1MaxSpin_->setValue(42);
    fabFreqEdit_ = new QLineEdit(QStringLiteral("2400"), fabGroup);
    fabFreqEdit_->setObjectName(QStringLiteral("d07FabFreqEdit"));
    fabPreviewLabel_ = new QLabel(fabGroup);
    fabPreviewLabel_->setObjectName(QStringLiteral("d07FabPreviewLabel"));
    auto *applyFabBtn = new QPushButton(QStringLiteral("Apply Fabric…"), fabGroup);
    applyFabBtn->setObjectName(QStringLiteral("d07ApplyFabricBtn"));

    fabRow->addWidget(new QLabel(QStringLiteral("CCD0 Min/Max:"), fabGroup));
    fabRow->addWidget(fabCcd0MinSpin_);
    fabRow->addWidget(fabCcd0MaxSpin_);
    fabRow->addWidget(new QLabel(QStringLiteral("CCD1 Min/Max:"), fabGroup));
    fabRow->addWidget(fabCcd1MinSpin_);
    fabRow->addWidget(fabCcd1MaxSpin_);
    fabRow->addWidget(new QLabel(QStringLiteral("Freq (MHz):"), fabGroup));
    fabRow->addWidget(fabFreqEdit_);
    fabRow->addWidget(fabPreviewLabel_);
    fabRow->addWidget(applyFabBtn);
    layout->addWidget(fabGroup);

    // 7, 8, 9: apply-npu, apply-ngu, apply-gt (+ ARL MemSS Q05 + BCLK Q03)
    auto *subDomGroup = new QGroupBox(QStringLiteral("Sub-Domain Ratios: NPU / NGU / GT / MemSS && BCLK (write-gated)"), tab);
    auto *subGrid = new QGridLayout(subDomGroup);

    npuRatioEdit_ = new QLineEdit(QStringLiteral("28"), subDomGroup);
    npuRatioEdit_->setObjectName(QStringLiteral("d07NpuRatioEdit"));
    npuSysfsCheck_ = new QCheckBox(QStringLiteral("PCI Sysfs Unbind/Rebind (0x8086:0xd71d)"), subDomGroup);
    npuSysfsCheck_->setObjectName(QStringLiteral("d07NpuSysfsCheck"));
    npuSysfsCheck_->setChecked(true);
    auto *applyNpuBtn = new QPushButton(QStringLiteral("Apply NPU…"), subDomGroup);
    applyNpuBtn->setObjectName(QStringLiteral("d07ApplyNpuBtn"));

    nguRatioEdit_ = new QLineEdit(QStringLiteral("32"), subDomGroup);
    nguRatioEdit_->setObjectName(QStringLiteral("d07NguRatioEdit"));
    auto *applyNguBtn = new QPushButton(QStringLiteral("Apply NGU…"), subDomGroup);
    applyNguBtn->setObjectName(QStringLiteral("d07ApplyNguBtn"));

    gtRatioEdit_ = new QLineEdit(QStringLiteral("40"), subDomGroup);
    gtRatioEdit_->setObjectName(QStringLiteral("d07GtRatioEdit"));
    auto *applyGtBtn = new QPushButton(QStringLiteral("Apply GT…"), subDomGroup);
    applyGtBtn->setObjectName(QStringLiteral("d07ApplyGtBtn"));

    memssRatioEdit_ = new QLineEdit(QStringLiteral("30"), subDomGroup);
    memssRatioEdit_->setObjectName(QStringLiteral("d07MemssRatioEdit"));
    auto *applyMemssBtn = new QPushButton(QStringLiteral("Apply ARL MemSS (Q05)…"), subDomGroup);
    applyMemssBtn->setObjectName(QStringLiteral("d07ApplyMemssBtn"));

    bclkCpuEdit_ = new QLineEdit(QStringLiteral("100.0"), subDomGroup);
    bclkCpuEdit_->setObjectName(QStringLiteral("d07BclkCpuEdit"));
    bclkPcieEdit_ = new QLineEdit(QStringLiteral("0"), subDomGroup);
    bclkPcieEdit_->setObjectName(QStringLiteral("d07BclkPcieEdit"));
    auto *applyBclkBtn = new QPushButton(QStringLiteral("Apply BCLK (Q03)…"), subDomGroup);
    applyBclkBtn->setObjectName(QStringLiteral("d07ApplyBclkBtn"));

    subGrid->addWidget(new QLabel(QStringLiteral("NPU Ratio (0..255):"), subDomGroup), 0, 0);
    subGrid->addWidget(npuRatioEdit_, 0, 1);
    subGrid->addWidget(npuSysfsCheck_, 0, 2, 1, 2);
    subGrid->addWidget(applyNpuBtn, 0, 4);

    subGrid->addWidget(new QLabel(QStringLiteral("NGU Ratio (Q10):"), subDomGroup), 1, 0);
    subGrid->addWidget(nguRatioEdit_, 1, 1);
    subGrid->addWidget(applyNguBtn, 1, 2);
    subGrid->addWidget(new QLabel(QStringLiteral("GT Ratio (0..255):"), subDomGroup), 1, 3);
    subGrid->addWidget(gtRatioEdit_, 1, 4);
    subGrid->addWidget(applyGtBtn, 1, 5);

    subGrid->addWidget(new QLabel(QStringLiteral("ARL MemSS Ratio:"), subDomGroup), 2, 0);
    subGrid->addWidget(memssRatioEdit_, 2, 1);
    subGrid->addWidget(applyMemssBtn, 2, 2);
    subGrid->addWidget(new QLabel(QStringLiteral("CPU / PCIe BCLK:"), subDomGroup), 2, 3);
    auto *bclkPair = new QHBoxLayout();
    bclkPair->addWidget(bclkCpuEdit_);
    bclkPair->addWidget(bclkPcieEdit_);
    subGrid->addLayout(bclkPair, 2, 4);
    subGrid->addWidget(applyBclkBtn, 2, 5);
    layout->addWidget(subDomGroup);

    // Domain2 Setting write (45 NVL / 180 GNR / 29 Z790)
    auto *settingGroup = new QGroupBox(QStringLiteral("Generation domain_2 Setting Write (NVL 45 / GNR 180 / Z790 29, write-gated)"), tab);
    auto *settingRow = new QHBoxLayout(settingGroup);
    settingCombo_ = new QComboBox(settingGroup);
    settingCombo_->setObjectName(QStringLiteral("d07SettingCombo"));
    settingValueEdit_ = new QLineEdit(QStringLiteral("0"), settingGroup);
    settingValueEdit_->setObjectName(QStringLiteral("d07SettingValueEdit"));
    auto *writeSettingBtn = new QPushButton(QStringLiteral("Write Setting…"), settingGroup);
    writeSettingBtn->setObjectName(QStringLiteral("d07WriteSettingBtn"));
    settingRow->addWidget(new QLabel(QStringLiteral("Setting:"), settingGroup));
    settingRow->addWidget(settingCombo_, 1);
    settingRow->addWidget(new QLabel(QStringLiteral("Value:"), settingGroup));
    settingRow->addWidget(settingValueEdit_);
    settingRow->addWidget(writeSettingBtn);
    layout->addWidget(settingGroup);

    // 10. water-preset group
    auto *waterGroup = new QGroupBox(QStringLiteral("Water-Cooled Preset (water-preset: 698/696/674/676/678, PL1/PL2=600W, write-gated)"), tab);
    auto *waterLayout = new QVBoxLayout(waterGroup);
    auto *waterRow = new QHBoxLayout();
    waterSpSpin_ = new QSpinBox(waterGroup);
    waterSpSpin_->setObjectName(QStringLiteral("d07WaterSpSpin"));
    waterSpSpin_->setRange(1, 255);
    waterSpSpin_->setValue(topo_.overallSp);
    auto *waterBtn = new QPushButton(QStringLiteral("Apply Water Preset…"), waterGroup);
    waterBtn->setObjectName(QStringLiteral("d07WaterPresetBtn"));
    waterSummaryLabel_ = new QLabel(QStringLiteral("Preset summary: not applied yet."), waterGroup);
    waterSummaryLabel_->setObjectName(QStringLiteral("d07WaterSummaryLabel"));
    waterSummaryLabel_->setWordWrap(true);

    waterRow->addWidget(new QLabel(QStringLiteral("Overall SP:"), waterGroup));
    waterRow->addWidget(waterSpSpin_);
    waterRow->addWidget(waterBtn);
    waterRow->addStretch(1);
    waterLayout->addLayout(waterRow);
    waterLayout->addWidget(waterSummaryLabel_);
    layout->addWidget(waterGroup);
    layout->addStretch(1);

    connect(fabFreqEdit_, &QLineEdit::textChanged, this, &R9D07IntelCtlPanel::onFabricFreqEdited);
    connect(applyFabBtn, &QPushButton::clicked, this, [this]() { applyFabric(); });
    connect(applyNpuBtn, &QPushButton::clicked, this, [this]() { applyNpu(); });
    connect(applyNguBtn, &QPushButton::clicked, this, [this]() { applyNgu(); });
    connect(applyGtBtn, &QPushButton::clicked, this, [this]() { applyGt(); });
    connect(applyMemssBtn, &QPushButton::clicked, this, [this]() { applyMemss(); });
    connect(applyBclkBtn, &QPushButton::clicked, this, [this]() { applyBclk(); });
    connect(writeSettingBtn, &QPushButton::clicked, this, [this]() { applyDomain2Setting(); });
    connect(waterBtn, &QPushButton::clicked, this, [this]() { applyWaterPreset(); });
    return tab;
}

QWidget *R9D07IntelCtlPanel::buildProfilesTab() {
    auto *tab = new QWidget(mainTabs_);
    tab->setObjectName(QStringLiteral("d07ProfilesTab"));
    auto *layout = new QVBoxLayout(tab);

    auto *profGroup = new QGroupBox(QStringLiteral("Profile Save && Load (profile-save / profile-load, Q18 exact-size guard)"), tab);
    auto *grid = new QGridLayout(profGroup);

    profileFormatCombo_ = new QComboBox(profGroup);
    profileFormatCombo_->setObjectName(QStringLiteral("d07ProfileFormatCombo"));
    profileFormatCombo_->addItem(QStringLiteral("NVL Binary .pro (6386B / 0x18f2)"));
    profileFormatCombo_->addItem(QStringLiteral("GNR-SP Binary .pro (1962B / 0x7aa)"));
    profileFormatCombo_->addItem(QStringLiteral("ARL CSV .pro (22 rows + OCTVB_ARL)"));
    profileFormatCombo_->addItem(QStringLiteral("HEDT / Z790 CSV .pro (16 rows)"));
    profileFormatCombo_->addItem(QStringLiteral("D07 Portable JSON (.json)"));

    profilePathEdit_ = new QLineEdit(profGroup);
    profilePathEdit_->setObjectName(QStringLiteral("d07ProfilePathEdit"));
    profilePathEdit_->setPlaceholderText(QStringLiteral("Path to .pro or .json profile file"));

    auto *browseSaveBtn = new QPushButton(QStringLiteral("Browse Save…"), profGroup);
    browseSaveBtn->setObjectName(QStringLiteral("d07BrowseSaveBtn"));
    auto *browseLoadBtn = new QPushButton(QStringLiteral("Browse Load…"), profGroup);
    browseLoadBtn->setObjectName(QStringLiteral("d07BrowseLoadBtn"));

    profCpuBclkEdit_ = new QLineEdit(QStringLiteral("100.0"), profGroup);
    profCpuBclkEdit_->setObjectName(QStringLiteral("d07ProfCpuBclkEdit"));
    profSocBclkEdit_ = new QLineEdit(QStringLiteral("100.0"), profGroup);
    profSocBclkEdit_->setObjectName(QStringLiteral("d07ProfSocBclkEdit"));
    profPcieBclkEdit_ = new QLineEdit(QStringLiteral("100.0"), profGroup);
    profPcieBclkEdit_->setObjectName(QStringLiteral("d07ProfPcieBclkEdit"));
    profCoreRatiosEdit_ = new QLineEdit(QStringLiteral("55, 55, 54, 54, 44, 44, 43, 43"), profGroup);
    profCoreRatiosEdit_->setObjectName(QStringLiteral("d07ProfCoreRatiosEdit"));

    profNguSpin_ = new QSpinBox(profGroup);
    profNguSpin_->setObjectName(QStringLiteral("d07ProfNguSpin"));
    profNguSpin_->setRange(0, 255);
    profNguSpin_->setValue(32);

    profGtSpin_ = new QSpinBox(profGroup);
    profGtSpin_->setObjectName(QStringLiteral("d07ProfGtSpin"));
    profGtSpin_->setRange(0, 255);
    profGtSpin_->setValue(40);

    profMemssSpin_ = new QSpinBox(profGroup);
    profMemssSpin_->setObjectName(QStringLiteral("d07ProfMemssSpin"));
    profMemssSpin_->setRange(0, 255);
    profMemssSpin_->setValue(30);

    profNpuSpin_ = new QSpinBox(profGroup);
    profNpuSpin_->setObjectName(QStringLiteral("d07ProfNpuSpin"));
    profNpuSpin_->setRange(0, 255);
    profNpuSpin_->setValue(28);

    profileApplyLiveCheck_ = new QCheckBox(QStringLiteral("Apply Loaded Profile to Live Hardware (write-gated)"), profGroup);
    profileApplyLiveCheck_->setObjectName(QStringLiteral("d07ProfileApplyLiveCheck"));
    profileApplyLiveCheck_->setChecked(false);

    auto *saveBtn = new QPushButton(QStringLiteral("Save Profile"), profGroup);
    saveBtn->setObjectName(QStringLiteral("d07ProfileSaveBtn"));
    auto *loadBtn = new QPushButton(QStringLiteral("Load Profile"), profGroup);
    loadBtn->setObjectName(QStringLiteral("d07ProfileLoadBtn"));

    grid->addWidget(new QLabel(QStringLiteral("Format:"), profGroup), 0, 0);
    grid->addWidget(profileFormatCombo_, 0, 1, 1, 2);
    grid->addWidget(new QLabel(QStringLiteral("File Path:"), profGroup), 0, 3);
    grid->addWidget(profilePathEdit_, 0, 4);
    grid->addWidget(browseSaveBtn, 0, 5);
    grid->addWidget(browseLoadBtn, 0, 6);

    grid->addWidget(new QLabel(QStringLiteral("CPU / SoC / PCIe BCLK:"), profGroup), 1, 0);
    grid->addWidget(profCpuBclkEdit_, 1, 1);
    grid->addWidget(profSocBclkEdit_, 1, 2);
    grid->addWidget(profPcieBclkEdit_, 1, 3);
    grid->addWidget(new QLabel(QStringLiteral("Core Ratios CSV:"), profGroup), 1, 4);
    grid->addWidget(profCoreRatiosEdit_, 1, 5, 1, 2);

    auto *domRow = new QHBoxLayout();
    domRow->addWidget(new QLabel(QStringLiteral("NGU:"), profGroup));
    domRow->addWidget(profNguSpin_);
    domRow->addWidget(new QLabel(QStringLiteral("GT:"), profGroup));
    domRow->addWidget(profGtSpin_);
    domRow->addWidget(new QLabel(QStringLiteral("MemSS:"), profGroup));
    domRow->addWidget(profMemssSpin_);
    domRow->addWidget(new QLabel(QStringLiteral("NPU:"), profGroup));
    domRow->addWidget(profNpuSpin_);
    domRow->addWidget(profileApplyLiveCheck_);
    domRow->addStretch(1);
    domRow->addWidget(saveBtn);
    domRow->addWidget(loadBtn);
    grid->addLayout(domRow, 2, 0, 1, 7);
    layout->addWidget(profGroup);

    QStringList profHeaders;
    profHeaders << QStringLiteral("Profile Field") << QStringLiteral("Value") << QStringLiteral("Notes");
    profileTable_ = makeReadOnlyTable(QStringLiteral("d07ProfileTable"), profHeaders, tab);
    layout->addWidget(profileTable_, 1);

    connect(browseSaveBtn, &QPushButton::clicked, this, &R9D07IntelCtlPanel::onBrowseProfileSaveClicked);
    connect(browseLoadBtn, &QPushButton::clicked, this, &R9D07IntelCtlPanel::onBrowseProfileLoadClicked);
    connect(saveBtn, &QPushButton::clicked, this, [this]() { saveProfileToPath(); });
    connect(loadBtn, &QPushButton::clicked, this, [this]() { loadProfileFromPath(); });
    return tab;
}

QWidget *R9D07IntelCtlPanel::buildGapsAndCaptureTab() {
    auto *tab = new QWidget(mainTabs_);
    tab->setObjectName(QStringLiteral("d07GapsCaptureTab"));
    auto *layout = new QVBoxLayout(tab);

    // W790 row
    auto *w790Group = new QGroupBox(QStringLiteral("W790 (w790_mb EC Rail Encoding, Refresh && First Apply)"), tab);
    auto *w790Row = new QHBoxLayout(w790Group);
    w790RailCombo_ = new QComboBox(w790Group);
    w790RailCombo_->setObjectName(QStringLiteral("d07W790RailCombo"));
    w790RailCombo_->addItem(QStringLiteral("0: PCH_V082 (base 820 mV, 0x22:0x01)"));
    w790RailCombo_->addItem(QStringLiteral("1: PCH_V105 (base 1050 mV, 0x22:0x02)"));
    w790RailCombo_->addItem(QStringLiteral("2: VNN Main (base 1020 mV, 0x22:0x03)"));
    w790MvEdit_ = new QLineEdit(QStringLiteral("850"), w790Group);
    w790MvEdit_->setObjectName(QStringLiteral("d07W790MvEdit"));
    auto *w790EncBtn = new QPushButton(QStringLiteral("Encode W790 EC"), w790Group);
    w790EncBtn->setObjectName(QStringLiteral("d07W790EncodeBtn"));
    auto *w790RefBtn = new QPushButton(QStringLiteral("W790 Refresh (Live)"), w790Group);
    w790RefBtn->setObjectName(QStringLiteral("d07W790RefreshBtn"));
    auto *w790AppBtn = new QPushButton(QStringLiteral("W790 Apply…"), w790Group);
    w790AppBtn->setObjectName(QStringLiteral("d07W790ApplyBtn"));

    w790Row->addWidget(w790RailCombo_, 1);
    w790Row->addWidget(new QLabel(QStringLiteral("mV:"), w790Group));
    w790Row->addWidget(w790MvEdit_);
    w790Row->addWidget(w790EncBtn);
    w790Row->addWidget(w790RefBtn);
    w790Row->addWidget(w790AppBtn);
    layout->addWidget(w790Group);

    // W890 row
    auto *w890Group = new QGroupBox(QStringLiteral("W890 (w890_mb 5 EC Rails, Hidden Clock Audit, Refresh, Apply && DisOCP)"), tab);
    auto *w890Row = new QHBoxLayout(w890Group);
    w890RailCombo_ = new QComboBox(w890Group);
    w890RailCombo_->setObjectName(QStringLiteral("d07W890RailCombo"));
    const auto &w890Specs = core::w890EcRailSpecs();
    for (std::size_t i = 0u; i < w890Specs.size(); ++i) {
        w890RailCombo_->addItem(QStringLiteral("%1: %2 (base %3 mV, max %4)")
                                    .arg(static_cast<int>(i))
                                    .arg(QString::fromLatin1(w890Specs[i].name))
                                    .arg(w890Specs[i].baseMv)
                                    .arg(w890Specs[i].maxClampMv));
    }
    w890MvEdit_ = new QLineEdit(QStringLiteral("1050"), w890Group);
    w890MvEdit_->setObjectName(QStringLiteral("d07W890MvEdit"));
    w890ProbeB4Check_ = new QCheckBox(QStringLiteral("0xB4 Present"), w890Group);
    w890ProbeB4Check_->setObjectName(QStringLiteral("d07W890ProbeB4Check"));
    auto *w890EncBtn = new QPushButton(QStringLiteral("Encode W890 EC"), w890Group);
    w890EncBtn->setObjectName(QStringLiteral("d07W890EncodeBtn"));
    auto *w890ClkBtn = new QPushButton(QStringLiteral("Hidden Clock Audit"), w890Group);
    w890ClkBtn->setObjectName(QStringLiteral("d07W890HiddenClockBtn"));
    auto *w890RefBtn = new QPushButton(QStringLiteral("W890 Refresh"), w890Group);
    w890RefBtn->setObjectName(QStringLiteral("d07W890RefreshBtn"));
    auto *w890AppBtn = new QPushButton(QStringLiteral("W890 Apply…"), w890Group);
    w890AppBtn->setObjectName(QStringLiteral("d07W890ApplyBtn"));
    auto *w890OcpBtn = new QPushButton(QStringLiteral("W890 DisOCP…"), w890Group);
    w890OcpBtn->setObjectName(QStringLiteral("d07W890DisOcpBtn"));

    w890Row->addWidget(w890RailCombo_, 1);
    w890Row->addWidget(w890MvEdit_);
    w890Row->addWidget(w890ProbeB4Check_);
    w890Row->addWidget(w890EncBtn);
    w890Row->addWidget(w890ClkBtn);
    w890Row->addWidget(w890RefBtn);
    w890Row->addWidget(w890AppBtn);
    w890Row->addWidget(w890OcpBtn);
    layout->addWidget(w890Group);

    // Z790 + Catalog row
    auto *z790Group = new QGroupBox(QStringLiteral("Z790 (timings_adl 109 Rows, adl_timings Boundary, intel_ctl domain_2) && 117-Item Partial Catalog"), tab);
    auto *z790Row = new QHBoxLayout(z790Group);
    z790IsDdr5Check_ = new QCheckBox(QStringLiteral("DDR5"), z790Group);
    z790IsDdr5Check_->setObjectName(QStringLiteral("d07Z790IsDdr5Check"));
    z790IsDdr5Check_->setChecked(true);
    auto *z790TimingsBtn = new QPushButton(QStringLiteral("Read Z790 Timings"), z790Group);
    z790TimingsBtn->setObjectName(QStringLiteral("d07Z790TimingsBtn"));
    auto *z790BoundBtn = new QPushButton(QStringLiteral("Boundary Audit"), z790Group);
    z790BoundBtn->setObjectName(QStringLiteral("d07Z790BoundaryBtn"));

    z790Domain2Combo_ = new QComboBox(z790Group);
    z790Domain2Combo_->setObjectName(QStringLiteral("d07Z790Domain2Combo"));
    const auto &z790Names = core::z790IntelCtlDomain2Names();
    for (std::size_t i = 0u; i < z790Names.size(); ++i) {
        z790Domain2Combo_->addItem(QStringLiteral("%1: %2")
                                       .arg(static_cast<int>(i))
                                       .arg(QString::fromLatin1(z790Names[i])));
    }
    z790Domain2ValEdit_ = new QLineEdit(QStringLiteral("253"), z790Group);
    z790Domain2ValEdit_->setObjectName(QStringLiteral("d07Z790Domain2ValEdit"));
    z790Domain2AuxEdit_ = new QLineEdit(QStringLiteral("0"), z790Group);
    z790Domain2AuxEdit_->setObjectName(QStringLiteral("d07Z790Domain2AuxEdit"));
    z790Domain2AuxEdit_->setPlaceholderText(QStringLiteral("Aux core (idx 5)"));
    z790Domain2AuxEdit_->setVisible(core::z790IntelCtlDomain2ShowsAuxCoreEdit(0u));
    auto *z790DomBtn = new QPushButton(QStringLiteral("Write Z790 Setting…"), z790Group);
    z790DomBtn->setObjectName(QStringLiteral("d07Z790Domain2Btn"));
    auto *catBtn = new QPushButton(QStringLiteral("Show 117 Partials"), z790Group);
    catBtn->setObjectName(QStringLiteral("d07ShowCatalogBtn"));

    z790Row->addWidget(z790IsDdr5Check_);
    z790Row->addWidget(z790TimingsBtn);
    z790Row->addWidget(z790BoundBtn);
    z790Row->addWidget(z790Domain2Combo_, 1);
    z790Row->addWidget(z790Domain2ValEdit_);
    z790Row->addWidget(z790Domain2AuxEdit_);
    z790Row->addWidget(z790DomBtn);
    z790Row->addWidget(catBtn);
    layout->addWidget(z790Group);

    QStringList gapsHeaders;
    gapsHeaders << QStringLiteral("Control / ID") << QStringLiteral("Label / Platform")
                << QStringLiteral("Value / Raw") << QStringLiteral("Details / Provenance");
    gapsTable_ = makeReadOnlyTable(QStringLiteral("d07GapsTable"), gapsHeaders, tab);
    layout->addWidget(gapsTable_, 1);

    connect(w790EncBtn, &QPushButton::clicked, this, [this]() { encodeW790Rail(); });
    connect(w790RefBtn, &QPushButton::clicked, this, [this]() { refreshW790Live(); });
    connect(w790AppBtn, &QPushButton::clicked, this, [this]() { applyW790FirstLive(); });
    connect(w890EncBtn, &QPushButton::clicked, this, [this]() { encodeW890Rail(); });
    connect(w890ClkBtn, &QPushButton::clicked, this, [this]() { auditW890HiddenClocks(); });
    connect(w890RefBtn, &QPushButton::clicked, this, [this]() { refreshW890Live(); });
    connect(w890AppBtn, &QPushButton::clicked, this, [this]() { applyW890PrimaryLive(); });
    connect(w890OcpBtn, &QPushButton::clicked, this, [this]() { applyW890DisOcpLive(); });
    connect(z790TimingsBtn, &QPushButton::clicked, this, [this]() { readZ790TimingsLive(); });
    connect(z790BoundBtn, &QPushButton::clicked, this, [this]() { auditZ790Boundary(); });
    connect(z790Domain2Combo_, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this, &R9D07IntelCtlPanel::onZ790Domain2ComboChanged);
    connect(z790DomBtn, &QPushButton::clicked, this, [this]() { applyZ790Domain2Live(); });
    connect(catBtn, &QPushButton::clicked, this, [this]() { showIntelPartialCatalog(); });
    return tab;
}

// ============================================================================
// Internal UI Synchronization Helpers
// ============================================================================

void R9D07IntelCtlPanel::refreshDomainCombosForGeneration() {
    if (voltageDomainCombo_) {
        const int prev = voltageDomainCombo_->currentIndex();
        voltageDomainCombo_->clear();
        const bool fivr = fivrRailsCheck_ && fivrRailsCheck_->isChecked();
        const std::vector<const char *> *domains = nullptr;
        switch (generation_) {
        case Generation::NovaLakeCtl6:
            domains = &core::r84_s04a::intelCtl6VoltageDomains();
            break;
        case Generation::GraniteRapidsCtl5:
            domains = &core::r84_s04a::intelCtl5VoltageDomains();
            break;
        case Generation::ArrowLakeCtl3:
            domains = &core::r84_s04a::intelCtl3VoltageDomains(executionMode_);
            break;
        case Generation::HedtCtl2:
            domains = &core::r84_s04a::intelCtl2VoltageDomains(fivr);
            break;
        case Generation::AlderRaptorZ790Ctl:
            domains = &core::z790IntelCtlVoltageDomains(fivr);
            break;
        }
        if (domains) {
            for (std::size_t i = 0u; i < domains->size(); ++i) {
                voltageDomainCombo_->addItem(QString::fromLatin1((*domains)[i]));
            }
        }
        if (prev >= 0 && prev < voltageDomainCombo_->count()) {
            voltageDomainCombo_->setCurrentIndex(prev);
        }
    }

    if (settingCombo_) {
        const int prev = settingCombo_->currentIndex();
        settingCombo_->clear();
        if (generation_ == Generation::GraniteRapidsCtl5) {
            const auto &cat = core::r84_s04a::intelCtl5Domain2Catalog();
            for (std::size_t i = 0u; i < cat.size(); ++i) {
                settingCombo_->addItem(QStringLiteral("%1: %2")
                                           .arg(static_cast<int>(cat[i].index))
                                           .arg(QString::fromLatin1(cat[i].name)));
            }
        } else if (generation_ == Generation::AlderRaptorZ790Ctl ||
                   generation_ == Generation::HedtCtl2) {
            const auto &names = core::z790IntelCtlDomain2Names();
            for (std::size_t i = 0u; i < names.size(); ++i) {
                settingCombo_->addItem(QStringLiteral("%1: %2")
                                           .arg(static_cast<int>(i))
                                           .arg(QString::fromLatin1(names[i])));
            }
        } else {
            const auto &cat = core::r84_s04a::intelCtl6Domain2Catalog();
            for (std::size_t i = 0u; i < cat.size(); ++i) {
                settingCombo_->addItem(QStringLiteral("%1: %2")
                                           .arg(static_cast<int>(cat[i].index))
                                           .arg(QString::fromLatin1(cat[i].name)));
            }
        }
        if (prev >= 0 && prev < settingCombo_->count()) {
            settingCombo_->setCurrentIndex(prev);
        }
    }
}

void R9D07IntelCtlPanel::populateSpecificCoreTable() {
    if (!specificCoreTable_) return;
    const auto &rows = coreModel_.rows();
    specificCoreTable_->setRowCount(static_cast<int>(rows.size()));
    for (std::size_t i = 0u; i < rows.size(); ++i) {
        const int r = static_cast<int>(i);
        const auto &row = rows[i];

        auto makeRo = [](const QString &txt) -> QTableWidgetItem * {
            auto *it = new QTableWidgetItem(txt);
            it->setFlags(it->flags() & ~Qt::ItemIsEditable);
            return it;
        };
        specificCoreTable_->setItem(r, 0, makeRo(QString::fromUtf8(row.coreLabel.c_str())));
        specificCoreTable_->setItem(r, 1, makeRo(QString::number(row.ccdIndex)));
        specificCoreTable_->setItem(r, 2, makeRo(row.isECore ? QStringLiteral("E-Core") : QStringLiteral("P-Core")));
        specificCoreTable_->setItem(r, 3, makeRo(QString::number(row.vidRank)));
        specificCoreTable_->setItem(r, 4, makeRo(QString::number(row.fusedRatio)));
        specificCoreTable_->setItem(r, 5, makeRo(QString::number(row.fusedVidMv)));

        const QString ratioTxt = row.ratioText.empty()
                                     ? QString::number(row.fusedRatio)
                                     : QString::fromUtf8(row.ratioText.c_str());
        specificCoreTable_->setItem(r, 6, new QTableWidgetItem(ratioTxt));

        auto *ovrItem = new QTableWidgetItem(row.overrideChecked ? QStringLiteral("1") : QStringLiteral("0"));
        ovrItem->setFlags((ovrItem->flags() | Qt::ItemIsUserCheckable) & ~Qt::ItemIsEditable);
        ovrItem->setCheckState(row.overrideChecked ? Qt::Checked : Qt::Unchecked);
        specificCoreTable_->setItem(r, 7, ovrItem);
    }
    if (sortCoresBtn_) {
        sortCoresBtn_->setText(QString::fromUtf8(coreModel_.sortButtonLabel().c_str()));
    }
}

void R9D07IntelCtlPanel::syncSpecificCoreModelFromTable() {
    if (!specificCoreTable_) return;
    auto &rows = coreModel_.rows();
    const int count = std::min<int>(specificCoreTable_->rowCount(), static_cast<int>(rows.size()));
    for (int r = 0; r < count; ++r) {
        const std::size_t idx = static_cast<std::size_t>(r);
        const QTableWidgetItem *ratioItem = specificCoreTable_->item(r, 6);
        rows[idx].ratioText = ratioItem ? ratioItem->text().trimmed().toStdString() : std::string();
        const QTableWidgetItem *ovrItem = specificCoreTable_->item(r, 7);
        rows[idx].overrideChecked = (ovrItem && ovrItem->checkState() == Qt::Checked);
    }
}

void R9D07IntelCtlPanel::updateTransportStatusLabel() {
    if (!transportLabel_) return;
    const bool hasLl = static_cast<bool>(ctx_.transports.lowLevel);
    const bool hasEc = static_cast<bool>(ctx_.transports.ec);
    const bool hasSmb = (activeBoardSmbus() != nullptr);
    const bool hasSysfs = static_cast<bool>(pciSysfsOverride_) || static_cast<bool>(ctx_.transports.pciSysfs);
    transportLabel_->setText(
        QStringLiteral("Transports: LowLevel=%1 | EC=%2 | SMBus=%3 | PCI-Sysfs=%4 | CPU=%5")
            .arg(hasLl ? QStringLiteral("LIVE") : QStringLiteral("OFFLINE"))
            .arg(hasEc ? QStringLiteral("LIVE") : QStringLiteral("OFFLINE"))
            .arg(hasSmb ? QStringLiteral("LIVE") : QStringLiteral("OFFLINE"))
            .arg(hasSysfs ? QStringLiteral("LIVE") : QStringLiteral("NONE"))
            .arg(ctx_.initialCpu));
}

void R9D07IntelCtlPanel::updateFabricVoltagePreview() {
    if (!fabPreviewLabel_ || !fabFreqEdit_) return;
    bool ok = false;
    const double freq = fabFreqEdit_->text().trimmed().toDouble(&ok);
    if (!ok || !std::isfinite(freq)) {
        fabPreviewLabel_->setText(QStringLiteral("Curve VID: invalid freq"));
        return;
    }
    const double mv = computeFabricCurveMv(freq);
    fabPreviewLabel_->setText(QStringLiteral("Curve VID: %1 mV").arg(mv, 0, 'f', 1));
}

void R9D07IntelCtlPanel::populateVidTableUi(const GnrVidTableModel &model) {
    lastVidTable_ = model;
    if (vidCoreTable_) {
        vidCoreTable_->setRowCount(0);
        for (std::size_t i = 0u; i < model.coreRows.size(); ++i) {
            const auto &row = model.coreRows[i];
            appendRow4(vidCoreTable_,
                       QString::fromUtf8(row.label.c_str()),
                       row.favored ? QStringLiteral("Yes") : QStringLiteral("No"),
                       QString::number(row.ratio),
                       QString::number(row.vidMv, 'f', 1));
        }
    }
    if (vidRingTable_) {
        vidRingTable_->setRowCount(0);
        for (std::size_t i = 0u; i < model.ringRows.size(); ++i) {
            const auto &row = model.ringRows[i];
            appendRow3(vidRingTable_,
                       QString::fromUtf8(row.label.c_str()),
                       QString::number(row.ratio),
                       QString::number(row.vidMv, 'f', 1));
        }
    }
    if (vidCurveWidget_) {
        vidCurveWidget_->clearSeries();
        QVector<QPointF> pts;
        pts.reserve(static_cast<int>(model.coreRows.size()));
        for (std::size_t i = 0u; i < model.coreRows.size(); ++i) {
            pts.push_back(QPointF(static_cast<double>(model.coreRows[i].index),
                                  model.coreRows[i].vidMv));
        }
        vidCurveWidget_->addSeries(
            R9SimpleCurveWidget::Series(QStringLiteral("Core VID (mV)"),
                                        QColor(0x4f, 0xc3, 0xf7),
                                        pts,
                                        true));
    }
}

void R9D07IntelCtlPanel::setBanner(const QString &text, bool isError, int errCode) {
    lastStatusWasError_ = isError;
    lastError_ = errCode;
    r9SetStatusBanner(statusBanner_, text, isError);
}

bool R9D07IntelCtlPanel::confirmWrite(const QString &title, const QString &details) {
    const bool ok = r9ConfirmHardwareWrite(this, title, details, suppressDialogs_, true, confirmHook_);
    if (!ok) {
        setBanner(QStringLiteral("Hardware write cancelled by user (%1). Zero registers modified.").arg(title),
                  true, -ECANCELED);
    }
    return ok;
}

bool R9D07IntelCtlPanel::requireIntelLiveBus(const QString &actionLabel, bool requireLowLevel) {
    if (requireLowLevel && !ctx_.transports.lowLevel) {
        setBanner(QStringLiteral("%1 unavailable: no live low-level bus bound.").arg(actionLabel),
                  true, -ENODEV);
        return false;
    }
    std::string vendor;
    const int rc = core::r9RequireIntelLiveHost(ctx_.transports, &vendor);
    if (rc != 0) {
        const QString vendorStr = vendor.empty()
                                      ? QStringLiteral("unknown")
                                      : QString::fromUtf8(vendor.c_str());
        setBanner(QStringLiteral("%1 refused: Intel-only live operation on non-Intel host (%2) [%3].")
                      .arg(actionLabel)
                      .arg(vendorStr)
                      .arg(formatErrno(rc)),
                  true, -ENODEV);
        return false;
    }
    return true;
}

bool R9D07IntelCtlPanel::parseMchbarFromEdit(std::uint64_t &out) const {
    if (!mchbarEdit_) {
        out = mchbarBase_;
        return true;
    }
    return parseHexOrDecUint64(mchbarEdit_->text(), out);
}

core::R8IntelExecutionMode R9D07IntelCtlPanel::intelGapsMode() const {
    return (executionMode_ == R84S04aMode::SafeHardwareWrite)
               ? core::R8IntelExecutionMode::SafeHardwareWrite
               : core::R8IntelExecutionMode::FaithfulElfReplay;
}

core::R8SmbusI2cTransport *R9D07IntelCtlPanel::activeBoardSmbus() const {
    if (ctx_.transports.ecSmbus) return ctx_.transports.ecSmbus.get();
    if (ctx_.transports.mbSmb) return ctx_.transports.mbSmb.get();
    return nullptr;
}

QTableWidget *R9D07IntelCtlPanel::activeExportTable() const {
    if (!mainTabs_) return auditTable_;
    switch (mainTabs_->currentIndex()) {
    case 0:
        return (nvlStatusTable_ && nvlStatusTable_->rowCount() > 0) ? nvlStatusTable_ : auditTable_;
    case 1:
        return (vidSubTabs_ && vidSubTabs_->currentIndex() == 1) ? vidRingTable_ : vidCoreTable_;
    case 2:
        return specificCoreTable_;
    case 4:
        return profileTable_;
    case 5:
        return gapsTable_;
    default:
        return (nvlStatusTable_ && nvlStatusTable_->rowCount() > 0) ? nvlStatusTable_ : auditTable_;
    }
}

void R9D07IntelCtlPanel::onGenerationComboChanged(int index) {
    if (index < 0 || index > static_cast<int>(Generation::AlderRaptorZ790Ctl)) return;
    generation_ = static_cast<Generation>(index);
    refreshDomainCombosForGeneration();
}

void R9D07IntelCtlPanel::onModeComboChanged(int index) {
    executionMode_ = (index == 1) ? R84S04aMode::FaithfulElfReplay : R84S04aMode::SafeHardwareWrite;
    refreshDomainCombosForGeneration();
}

void R9D07IntelCtlPanel::onFabricFreqEdited() {
    updateFabricVoltagePreview();
}

void R9D07IntelCtlPanel::onZ790Domain2ComboChanged(int index) {
    if (!z790Domain2AuxEdit_) return;
    const unsigned idx = index < 0 ? 0u : static_cast<unsigned>(index);
    z790Domain2AuxEdit_->setVisible(core::z790IntelCtlDomain2ShowsAuxCoreEdit(idx));
}

void R9D07IntelCtlPanel::onBrowseProfileSaveClicked() {
    if (d07DialogsSuppressed(suppressDialogs_)) return;
    const QString path = QFileDialog::getSaveFileName(
        this,
        QStringLiteral("Save Intel Controls Profile"),
        profilePathEdit_ ? profilePathEdit_->text() : QString(),
        QStringLiteral("Profile Files (*.pro *.json);;All Files (*)"));
    if (!path.isEmpty() && profilePathEdit_) {
        profilePathEdit_->setText(path);
    }
}

void R9D07IntelCtlPanel::onBrowseProfileLoadClicked() {
    if (d07DialogsSuppressed(suppressDialogs_)) return;
    const QString path = QFileDialog::getOpenFileName(
        this,
        QStringLiteral("Load Intel Controls Profile"),
        profilePathEdit_ ? profilePathEdit_->text() : QString(),
        QStringLiteral("Profile Files (*.pro *.json);;All Files (*)"));
    if (!path.isEmpty() && profilePathEdit_) {
        profilePathEdit_->setText(path);
    }
}

// ============================================================================
// Subcommand #1: launch-audit (+ GNR-SP PCI Detection Audit)
// ============================================================================

bool R9D07IntelCtlPanel::runLaunchAudit() {
    ControlsLaunchContext lctx;
    lctx.isAmd = auditAmdCheck_ && auditAmdCheck_->isChecked();
    lctx.isNvl = auditNvlCheck_ && auditNvlCheck_->isChecked();
    lctx.isGnrSp = auditGnrCheck_ && auditGnrCheck_->isChecked();
    lctx.isArl = auditArlCheck_ && auditArlCheck_->isChecked();
    lctx.isAdl = auditAdlCheck_ && auditAdlCheck_->isChecked();
    lctx.nvlOcLock = auditOcLockCheck_ && auditOcLockCheck_->isChecked();
    lctx.nvlOcEnabled = auditOcEnCheck_ && auditOcEnCheck_->isChecked();
    lctx.nvlOcOptIn = auditOcOptInCheck_ && auditOcOptInCheck_->isChecked();
    lctx.coreCount = auditCoreCountSpin_ ? static_cast<unsigned>(auditCoreCountSpin_->value()) : 8u;
    lctx.intelHedtId = auditHedtIdSpin_ ? auditHedtIdSpin_->value() : -1;

    lastLaunchDecision_ = core::r84_s04a::resolveControlsLaunch(lctx);

    if (auditTable_) {
        auditTable_->setRowCount(0);
        appendRow3(auditTable_, QStringLiteral("launched"),
                   lastLaunchDecision_.launched ? QStringLiteral("true") : QStringLiteral("false"),
                   QStringLiteral("MainWindow::on_actionControls_triggered"));
        appendRow3(auditTable_, QStringLiteral("targetClass"),
                   lastLaunchDecision_.targetClass.empty()
                       ? QStringLiteral("(none)")
                       : QString::fromUtf8(lastLaunchDecision_.targetClass.c_str()),
                   QStringLiteral("Selected Intel Controls controller class"));
        appendRow3(auditTable_, QStringLiteral("restrictedReadOnly"),
                   lastLaunchDecision_.restrictedReadOnly ? QStringLiteral("true") : QStringLiteral("false"),
                   QStringLiteral("NVL get_oc_ok gate (!oc_ok -> read-only)"));
        appendRow3(auditTable_, QStringLiteral("warningShown"),
                   lastLaunchDecision_.warningShown ? QStringLiteral("true") : QStringLiteral("false"),
                   QString::fromUtf8(lastLaunchDecision_.warningBody.c_str()));
        appendRow3(auditTable_, QStringLiteral("windowFlags"),
                   QStringLiteral("QuitOnClose=%1, DeleteOnClose=%2")
                       .arg(lastLaunchDecision_.quitOnClose ? 1 : 0)
                       .arg(lastLaunchDecision_.deleteOnClose ? 1 : 0),
                   QStringLiteral("Qt::WA_QuitOnClose / Qt::WA_DeleteOnClose"));
        appendRow3(auditTable_, QStringLiteral("error"),
                   formatErrno(lastLaunchDecision_.error),
                   QStringLiteral("0 on supported Intel host; -ENOTSUP on AMD"));
    }

    if (lastLaunchDecision_.error != 0) {
        setBanner(QStringLiteral("Launch audit rejected: %1 (%2)")
                      .arg(QString::fromUtf8(lastLaunchDecision_.warningBody.c_str()))
                      .arg(formatErrno(lastLaunchDecision_.error)),
                  true, lastLaunchDecision_.error);
        return false;
    }

    const QString msg = lastLaunchDecision_.restrictedReadOnly
                            ? QStringLiteral("Launch audit: %1 (RESTRICTED READ-ONLY: %2)")
                                  .arg(QString::fromUtf8(lastLaunchDecision_.targetClass.c_str()))
                                  .arg(QString::fromUtf8(lastLaunchDecision_.warningBody.c_str()).trimmed())
                            : QStringLiteral("Launch audit: %1 (OC writable)")
                                  .arg(QString::fromUtf8(lastLaunchDecision_.targetClass.c_str()));
    setBanner(msg, false, 0);
    return true;
}

bool R9D07IntelCtlPanel::runGnrSpDetectAudit() {
    std::uint64_t did64 = 0u;
    if (!gnrHostDidEdit_ || !parseHexOrDecUint64(gnrHostDidEdit_->text(), did64) || did64 > 0xffffu) {
        setBanner(QStringLiteral("Invalid host bridge device ID (expected 0x0000..0xffff)."), true, -EINVAL);
        return false;
    }
    const std::uint16_t hostDid = static_cast<std::uint16_t>(did64);
    const int count3258 = gnr3258CountSpin_ ? gnr3258CountSpin_->value() : 0;
    std::vector<core::PciIdEntry> devs;
    for (int i = 0; i < count3258; ++i) {
        devs.push_back(core::PciIdEntry(0x8086u, 0x3258u));
    }
    const bool r8Match = core::detectGnrSpR8(0x8086u, hostDid, devs);
    const bool legacyMatch = core::detectGnrSpLegacy(devs);

    if (auditTable_) {
        auditTable_->setRowCount(0);
        appendRow3(auditTable_, QStringLiteral("hostBridge"),
                   QStringLiteral("0x8086:%1").arg(formatHex64(hostDid, 4)),
                   QStringLiteral("R8 checks [0x09a0, 0x09b0] or count(8086:3258) > 1"));
        appendRow3(auditTable_, QStringLiteral("pci_8086_3258_count"),
                   QString::number(count3258),
                   QStringLiteral("Matched PCI devices"));
        appendRow3(auditTable_, QStringLiteral("detectGnrSpR8"),
                   r8Match ? QStringLiteral("true") : QStringLiteral("false"),
                   QStringLiteral("New Linux R8 ELF predicate"));
        appendRow3(auditTable_, QStringLiteral("detectGnrSpLegacy"),
                   legacyMatch ? QStringLiteral("true") : QStringLiteral("false"),
                   QStringLiteral("Legacy ELF predicate (count > 1 only)"));
    }
    setBanner(QStringLiteral("GNR-SP PCI audit complete: R8=%1, Legacy=%2.")
                  .arg(r8Match ? QStringLiteral("true") : QStringLiteral("false"))
                  .arg(legacyMatch ? QStringLiteral("true") : QStringLiteral("false")),
              false, 0);
    return true;
}

// ============================================================================
// Subcommand #2: nvl-status (Live Read-Only Telemetry via ctx.transports.lowLevel)
// ============================================================================

bool R9D07IntelCtlPanel::refreshNvlStatus() {
    if (!requireIntelLiveBus(QStringLiteral("NVL status read"))) {
        return false;
    }
    std::string genDetail;
    const int genRc = core::r9RequireIntelLiveGen(ctx_.transports, core::kIntelGenNvl, &genDetail);
    if (genRc != 0) {
        const QString hostStr = genDetail.empty()
                                    ? QStringLiteral("unsupported Intel generation")
                                    : QString::fromUtf8(genDetail.c_str());
        setBanner(QStringLiteral("NVL status read refused: requires Nova Lake (host: %1) [%2].")
                      .arg(hostStr)
                      .arg(formatErrno(genRc)),
                  true, -ENODEV);
        return false;
    }
    std::uint64_t cfgMchbar = mchbarBase_;
    if (!parseMchbarFromEdit(cfgMchbar)) {
        setBanner(QStringLiteral("Invalid MCHBAR base address."), true, -EINVAL);
        return false;
    }
    mchbarBase_ = cfgMchbar;

    NovaLakeCpu cpu(mchbarBase_);
    const NovaLakeInitResult initRes = cpu.init(*ctx_.transports.lowLevel, executionMode_);
    if (initRes.error != 0) {
        setBanner(QStringLiteral("NovaLakeCpu::init failed: %1").arg(formatErrno(initRes.error)),
                  true, initRes.error);
        return false;
    }
    mchbarBase_ = cpu.mchbarBase();
    if (mchbarEdit_) mchbarEdit_->setText(formatHex64(mchbarBase_, 8));

    std::uint64_t saPerf = 0u;
    std::uint32_t ipuRatio = 0u;
    std::uint32_t savVidMv = 0u;
    std::uint64_t saPll = 0u;
    std::uint32_t bgBypass = 0u;
    std::uint32_t memssQclk = 0u;
    std::uint32_t geardown = 0u;
    NovaLakeDllBwCb dll;
    double corePllMhz = 0.0;
    int corePllVidMv = 0;

    int firstErr = 0;
    const int rcSaPerf = cpu.getSaPerfStatus(*ctx_.transports.lowLevel, saPerf);
    if (rcSaPerf != 0 && firstErr == 0) firstErr = rcSaPerf;
    const int rcIpu = cpu.getIpuRatio(*ctx_.transports.lowLevel, ipuRatio);
    if (rcIpu != 0 && firstErr == 0) firstErr = rcIpu;
    const int rcSav = cpu.getSavVid(*ctx_.transports.lowLevel, savVidMv);
    if (rcSav != 0 && firstErr == 0) firstErr = rcSav;
    const int rcSaPll = cpu.getSaPllStatus(*ctx_.transports.lowLevel, saPll);
    if (rcSaPll != 0 && firstErr == 0) firstErr = rcSaPll;
    const int rcBg = cpu.bandgapBypass(*ctx_.transports.lowLevel, bgBypass);
    if (rcBg != 0 && firstErr == 0) firstErr = rcBg;
    const int rcQclk = cpu.getMemssQclkRatio(*ctx_.transports.lowLevel, memssQclk);
    if (rcQclk != 0 && firstErr == 0) firstErr = rcQclk;
    const int rcGd = cpu.getGeardown(*ctx_.transports.lowLevel, geardown);
    if (rcGd != 0 && firstErr == 0) firstErr = rcGd;
    const int rcDll = cpu.getDllBwCb(*ctx_.transports.lowLevel, dll);
    if (rcDll != 0 && firstErr == 0) firstErr = rcDll;
    const int rcPll = core::r84_s04a::rdCorePllRatioVoltageNew(
        *ctx_.transports.lowLevel, ctx_.initialCpu, corePllMhz, corePllVidMv);
    if (rcPll != 0 && firstErr == 0) firstErr = rcPll;

    if (nvlStatusTable_) {
        nvlStatusTable_->setRowCount(0);
        appendRow3(nvlStatusTable_, QStringLiteral("MCHBAR Base"),
                   formatHex64(initRes.mchbarBase, 8),
                   QStringLiteral("PCI 00:00.0 0x48/0x4c"));
        appendRow3(nvlStatusTable_, QStringLiteral("PCI 0x8086:0x461d"),
                   initRes.pci461dFound ? QStringLiteral("Present") : QStringLiteral("Absent"),
                   QStringLiteral("PCI 00:04.0 thermal/DPTF probe"));
        appendRow3(nvlStatusTable_, QStringLiteral("OCMB 0x80000005 / 0x80000205"),
                   QStringLiteral("%1 / %2")
                       .arg(formatHex64(initRes.ocmb0005Data, 8))
                       .arg(formatHex64(initRes.ocmb0205Data, 8)),
                   QStringLiteral("MSR 0x150 init readback"));
        appendRow3(nvlStatusTable_, QStringLiteral("SA Perf Status"),
                   rcSaPerf == 0 ? formatHex64(saPerf, 16) : formatErrno(rcSaPerf),
                   QStringLiteral("MCHBAR + 0x5918"));
        appendRow3(nvlStatusTable_, QStringLiteral("IPU Ratio"),
                   rcIpu == 0 ? QString::number(ipuRatio) : formatErrno(rcIpu),
                   QStringLiteral("SA Perf bits [34:27]"));
        appendRow3(nvlStatusTable_, QStringLiteral("SAV VID"),
                   rcSav == 0 ? QStringLiteral("%1 mV").arg(savVidMv) : formatErrno(rcSav),
                   QStringLiteral("SA Perf VID decoder"));
        const unsigned safByte = static_cast<unsigned>((saPll >> 56) & 0xffu);
        const unsigned safRatio = (safByte == 0u) ? 48u : safByte;
        const unsigned saRatio = static_cast<unsigned>((static_cast<std::uint32_t>(saPll) >> 24) & 0xffu);
        appendRow3(nvlStatusTable_, QStringLiteral("SA PLL Status (R8 #3)"),
                   rcSaPll == 0 ? QStringLiteral("%1 (SAF=%2, SA=%3)")
                                      .arg(formatHex64(saPll, 16))
                                      .arg(safRatio)
                                      .arg(saRatio)
                                : formatErrno(rcSaPll),
                   QStringLiteral("MCHBAR + 0x5848"));
        appendRow3(nvlStatusTable_, QStringLiteral("Bandgap Bypass"),
                   rcBg == 0 ? QString::number(bgBypass) : formatErrno(rcBg),
                   QStringLiteral("REGBAR + 0x1f64 bit 1 (restored)"));
        appendRow3(nvlStatusTable_, QStringLiteral("MemSS QCLK Ratio"),
                   rcQclk == 0 ? QString::number(memssQclk) : formatErrno(rcQclk),
                   QStringLiteral("MCHBAR + 0x12908 [7:0]"));
        appendRow3(nvlStatusTable_, QStringLiteral("Geardown Mode"),
                   rcGd == 0 ? QString::number(geardown) : formatErrno(rcGd),
                   QStringLiteral("MCHBAR + 0xe088 bit 0"));
        appendRow3(nvlStatusTable_, QStringLiteral("DLL BW / CB1 / CB2"),
                   rcDll == 0 ? QStringLiteral("%1 / %2 / %3").arg(dll.bw).arg(dll.cb1).arg(dll.cb2)
                              : formatErrno(rcDll),
                   QStringLiteral("MCHBAR + 0x2804"));
        appendRow3(nvlStatusTable_, QStringLiteral("Core PLL Freq / VID"),
                   rcPll == 0 ? QStringLiteral("%1 MHz / %2 mV")
                                    .arg(corePllMhz, 0, 'f', 2)
                                    .arg(corePllVidMv)
                              : formatErrno(rcPll),
                   QStringLiteral("MSR 0x196 (16.67 MHz / 2.5 mV)"));
    }

    if (firstErr != 0) {
        setBanner(QStringLiteral("NVL status read completed with partial errors: %1").arg(formatErrno(firstErr)),
                  true, firstErr);
        return false;
    }
    setBanner(QStringLiteral("NVL status refreshed (MCHBAR=%1, IPU=%2, SAV=%3 mV, QCLK=%4).")
                  .arg(formatHex64(initRes.mchbarBase, 8))
                  .arg(ipuRatio)
                  .arg(savVidMv)
                  .arg(memssQclk),
              false, 0);
    return true;
}

bool R9D07IntelCtlPanel::computeNvlLvrTarget() {
    std::uint64_t raw64 = 0u;
    if (!nvlLvrRawEdit_ || !parseHexOrDecUint64(nvlLvrRawEdit_->text(), raw64) || raw64 > 0xffffffffu) {
        setBanner(QStringLiteral("Invalid LVR raw value."), true, -EINVAL);
        return false;
    }
    const std::uint32_t idx = nvlLvrIdxSpin_ ? static_cast<std::uint32_t>(nvlLvrIdxSpin_->value()) : 0u;
    NovaLakeCpu cpu(mchbarBase_);
    std::uint32_t outMv = 0u;
    bool q13Oob = false;
    const int rc = cpu.getLvrTarget(static_cast<std::uint32_t>(raw64), idx, outMv, executionMode_, &q13Oob);
    if (rc != 0) {
        const QString msg = q13Oob
                                ? QStringLiteral("LVR index %1 rejected (Q13 OOB guarded): %2")
                                      .arg(idx)
                                      .arg(formatErrno(rc))
                                : QStringLiteral("LVR index %1 out of range [0..3]: %2")
                                      .arg(idx)
                                      .arg(formatErrno(rc));
        if (nvlLvrResultLabel_) nvlLvrResultLabel_->setText(QStringLiteral("LVR: ERR"));
        setBanner(msg, true, rc);
        return false;
    }
    if (nvlLvrResultLabel_) {
        nvlLvrResultLabel_->setText(QStringLiteral("LVR[%1] = %2 mV").arg(idx).arg(outMv));
    }
    setBanner(QStringLiteral("NovaLakeCpu::getLvrTarget(raw=%1, idx=%2) = %3 mV.")
                  .arg(static_cast<qulonglong>(raw64))
                  .arg(idx)
                  .arg(outMv),
              false, 0);
    return true;
}

// ============================================================================
// Subcommand #3: gnr-vidtable
// ============================================================================

bool R9D07IntelCtlPanel::rebuildGnrVidTable() {
    std::vector<double> coreVids;
    std::vector<int> coreRatios;
    std::vector<double> ringVids;
    std::vector<int> ringRatios;
    std::vector<int> favored;

    if (!parseCsvDoubles(vidCoreVidsEdit_ ? vidCoreVidsEdit_->text() : QString(), coreVids) ||
        !parseCsvInts(vidCoreRatiosEdit_ ? vidCoreRatiosEdit_->text() : QString(), coreRatios) ||
        !parseCsvDoubles(vidRingVidsEdit_ ? vidRingVidsEdit_->text() : QString(), ringVids) ||
        !parseCsvInts(vidRingRatiosEdit_ ? vidRingRatiosEdit_->text() : QString(), ringRatios) ||
        !parseCsvInts(vidFavoredEdit_ ? vidFavoredEdit_->text() : QString(), favored)) {
        setBanner(QStringLiteral("Invalid numeric list in GNR VID Table inputs."), true, -EINVAL);
        return false;
    }

    const GnrVidTableModel model =
        core::r84_s04a::buildGnrVidTable(coreVids, coreRatios, ringVids, ringRatios, favored);
    if (model.error != 0) {
        setBanner(QStringLiteral("GNR VID Table build failed (mismatched VID/Ratio lengths): %1")
                      .arg(formatErrno(model.error)),
                  true, model.error);
        return false;
    }
    populateVidTableUi(model);
    setBanner(QStringLiteral("GNR VID Table built: %1 core rows, %2 ring rows.")
                  .arg(static_cast<int>(model.coreRows.size()))
                  .arg(static_cast<int>(model.ringRows.size())),
              false, 0);
    return true;
}

bool R9D07IntelCtlPanel::loadVidTableFromTopology() {
    GnrVidTableModel model;
    if (generation_ == Generation::GraniteRapidsCtl5) {
        IntelCtl5Controller ctl5(topo_, mchbarBase_);
        model = ctl5.buildVidTable();
    } else {
        IntelCtl6Controller ctl6(topo_, mchbarBase_);
        model = ctl6.buildVidTable();
    }
    if (model.error != 0) {
        setBanner(QStringLiteral("Failed to build topology VID table: %1").arg(formatErrno(model.error)),
                  true, model.error);
        return false;
    }
    if (vidCoreVidsEdit_) vidCoreVidsEdit_->setText(formatByteCsv(topo_.fusedVidsMv));
    if (vidCoreRatiosEdit_) vidCoreRatiosEdit_->setText(formatByteCsv(topo_.fusedRatios));
    if (vidFavoredEdit_) vidFavoredEdit_->setText(formatByteCsv(topo_.favoredIndices));
    populateVidTableUi(model);
    setBanner(QStringLiteral("Loaded GNR VID Table from topology (%1 cores).")
                  .arg(static_cast<int>(model.coreRows.size())),
              false, 0);
    return true;
}

// ============================================================================
// Subcommand #4: apply-voltage (Write-Gated)
// ============================================================================

bool R9D07IntelCtlPanel::applyVoltage() {
    const unsigned domainIdx = voltageDomainCombo_ && voltageDomainCombo_->currentIndex() >= 0
                                   ? static_cast<unsigned>(voltageDomainCombo_->currentIndex())
                                   : 0u;
    const QString domainLabel = voltageDomainCombo_ ? voltageDomainCombo_->currentText() : QStringLiteral("0");
    const int modeIdx = voltageModeCombo_ ? voltageModeCombo_->currentIndex() : 0;
    const QString mvText = voltageMvEdit_ ? voltageMvEdit_->text().trimmed() : QString();

    if (!confirmWrite(QStringLiteral("Confirm Voltage Write"),
                      QStringLiteral("Write voltage %1 mV (mode=%2) to domain '%3' via MSR 0x150 OCMB?")
                          .arg(mvText)
                          .arg(voltageModeCombo_ ? voltageModeCombo_->currentText() : QStringLiteral("Adaptive"))
                          .arg(domainLabel))) {
        return false;
    }
    if (!requireIntelLiveBus(QStringLiteral("Voltage write"))) {
        return false;
    }

    const IntelVoltageMode vmode = (modeIdx == 1)
                                       ? IntelVoltageMode::Manual
                                       : ((modeIdx == 2) ? IntelVoltageMode::Offset : IntelVoltageMode::Adaptive);

    if (generation_ == Generation::AlderRaptorZ790Ctl) {
        core::Z790IntelCtlPlatformState plat;
        plat.hasAdditionalFivrRails = fivrRailsCheck_ && fivrRailsCheck_->isChecked();
        plat.physCores = topo_.physicalCores;
        plat.pCores = topo_.pCoreCount;
        plat.eCores = topo_.eCoreCount;
        plat.logicalCores = topo_.logicalCores;

        core::Z790IntelCtlButtonInputs in;
        in.voltageDomainIndex = domainIdx;
        in.voltageMode = (modeIdx == 1)
                             ? core::Z790VoltageMode::Manual
                             : ((modeIdx == 2) ? core::Z790VoltageMode::Offset : core::Z790VoltageMode::Adaptive);
        in.voltageText = mvText.toStdString();

        const core::Z790IntelCtlButtonResult res = core::executeZ790IntelCtlButton(
            *ctx_.transports.lowLevel,
            ctx_.transports.ec.get(),
            activeBoardSmbus(),
            plat,
            core::Z790IntelCtlButton::PushButton1,
            in,
            intelGapsMode());
        if (res.error != 0) {
            setBanner(QStringLiteral("Z790 apply-voltage failed: %1").arg(formatErrno(res.error)),
                      true, res.error);
            return false;
        }
        setBanner(QStringLiteral("Z790 voltage applied to %1 (%2 mV).").arg(domainLabel).arg(mvText), false, 0);
        return true;
    }

    if (generation_ == Generation::HedtCtl2) {
        IntelCtl2Controller ctl2(topo_, fivrRailsCheck_ && fivrRailsCheck_->isChecked());
        const S04aStatus st = ctl2.onApplyVoltage(*ctx_.transports.lowLevel, domainIdx, vmode, mvText.toStdString());
        if (st.error != 0) {
            setBanner(QStringLiteral("HEDT apply-voltage failed: %1").arg(formatErrno(st.error)),
                      true, st.error);
            return false;
        }
        setBanner(QStringLiteral("HEDT voltage applied to %1 (%2 mV).").arg(domainLabel).arg(mvText), false, 0);
        return true;
    }

    if (generation_ == Generation::GraniteRapidsCtl5) {
        IntelCtl5Controller ctl5(topo_, mchbarBase_);
        const S04aStatus st = ctl5.onApplyVoltage(*ctx_.transports.lowLevel, domainIdx, vmode,
                                                  mvText.toStdString(), executionMode_);
        if (st.error != 0) {
            setBanner(QStringLiteral("GNR-SP apply-voltage failed: %1").arg(formatErrno(st.error)),
                      true, st.error);
            return false;
        }
        setBanner(QStringLiteral("GNR-SP voltage applied to %1 (%2 mV) [%3].")
                      .arg(domainLabel)
                      .arg(mvText)
                      .arg(formatOpsLog(st.opsLog)),
                  false, 0);
        return true;
    }

    if (generation_ == Generation::ArrowLakeCtl3) {
        IntelCtl3Controller ctl3(topo_, mchbarBase_);
        const S04aStatus st = ctl3.onApplyVoltage(*ctx_.transports.lowLevel, domainIdx, vmode,
                                                  mvText.toStdString(), executionMode_);
        if (st.error != 0) {
            setBanner(QStringLiteral("ARL apply-voltage failed: %1").arg(formatErrno(st.error)),
                      true, st.error);
            return false;
        }
        setBanner(QStringLiteral("ARL voltage applied to %1 (%2 mV) [%3].")
                      .arg(domainLabel)
                      .arg(mvText)
                      .arg(formatOpsLog(st.opsLog)),
                  false, 0);
        return true;
    }

    // NVL path via IntelCtl6Controller (domain 0=P-cores, 1=E-cores per-core / 0x80000033 offset, 2+=domains)
    IntelCtl6Controller ctl6(topo_, mchbarBase_);
    IntelCtl6Deps deps;
    deps.bus = ctx_.transports.lowLevel.get();
    const S04aStatus st = ctl6.onApplyVoltage(deps, domainIdx, vmode, mvText.toStdString(), executionMode_);
    if (st.error != 0) {
        setBanner(QStringLiteral("apply-voltage failed: %1").arg(formatErrno(st.error)), true, st.error);
        return false;
    }
    setBanner(QStringLiteral("Voltage applied to %1 (%2 mV) [%3].")
                  .arg(domainLabel)
                  .arg(mvText)
                  .arg(formatOpsLog(st.opsLog)),
              false, 0);
    return true;
}

// ============================================================================
// Subcommand #5: apply-ratios + Synch All P/E, Ring & Specific Core Matrix
// ============================================================================

bool R9D07IntelCtlPanel::applyRatios() {
    if (!confirmWrite(QStringLiteral("Confirm Ratio Limits Write"),
                      QStringLiteral("Program Turbo Ratio Limits (MSR 0x1AD/0x1AE/0x650/0x651 + OCMB TRL)?"))) {
        return false;
    }
    if (!requireIntelLiveBus(QStringLiteral("Ratio limits write"))) {
        return false;
    }

    if (generation_ == Generation::AlderRaptorZ790Ctl) {
        core::Z790IntelCtlPlatformState plat;
        plat.physCores = topo_.physicalCores;
        plat.pCores = topo_.pCoreCount;
        plat.eCores = topo_.eCoreCount;
        plat.logicalCores = topo_.logicalCores;

        core::Z790IntelCtlButtonInputs in;
        if (!parseCsvStringArray8(ccd0PRatiosEdit_ ? ccd0PRatiosEdit_->text() : QString(), in.pRatios) ||
            !parseCsvStringArray8(ccd0PCountsEdit_ ? ccd0PCountsEdit_->text() : QString(), in.pCounts) ||
            !parseCsvStringArray8(ccd0ERatiosEdit_ ? ccd0ERatiosEdit_->text() : QString(), in.eRatios) ||
            !parseCsvStringArray8(ccd0ECountsEdit_ ? ccd0ECountsEdit_->text() : QString(), in.eCounts)) {
            setBanner(QStringLiteral("Expected 8 comma-separated values for each TRL ratio/count list."),
                      true, -EINVAL);
            return false;
        }
        const core::Z790IntelCtlButtonResult res = core::executeZ790IntelCtlButton(
            *ctx_.transports.lowLevel,
            ctx_.transports.ec.get(),
            activeBoardSmbus(),
            plat,
            core::Z790IntelCtlButton::PushButton2,
            in,
            intelGapsMode());
        if (res.error != 0) {
            setBanner(QStringLiteral("Z790 apply-ratios failed: %1").arg(formatErrno(res.error)),
                      true, res.error);
            return false;
        }
        setBanner(QStringLiteral("Z790 Turbo Ratio Limits applied (%1).").arg(formatOpsLog(res.opsLog)), false, 0);
        return true;
    }

    std::array<std::uint8_t, 8> ccd0P{}, ccd0PCnt{}, ccd0E{}, ccd0ECnt{}, ccd1P{}, ccd1E{};
    if (!parseCsvUint8Array8(ccd0PRatiosEdit_ ? ccd0PRatiosEdit_->text() : QString(), ccd0P) ||
        !parseCsvUint8Array8(ccd0PCountsEdit_ ? ccd0PCountsEdit_->text() : QString(), ccd0PCnt) ||
        !parseCsvUint8Array8(ccd0ERatiosEdit_ ? ccd0ERatiosEdit_->text() : QString(), ccd0E) ||
        !parseCsvUint8Array8(ccd0ECountsEdit_ ? ccd0ECountsEdit_->text() : QString(), ccd0ECnt) ||
        !parseCsvUint8Array8(ccd1PRatiosEdit_ ? ccd1PRatiosEdit_->text() : QString(), ccd1P) ||
        !parseCsvUint8Array8(ccd1ERatiosEdit_ ? ccd1ERatiosEdit_->text() : QString(), ccd1E)) {
        setBanner(QStringLiteral("Invalid TRL inputs: expected 8 integers (0..255) per field."), true, -EINVAL);
        return false;
    }

    IntelCtl6Controller ctl6(topo_, mchbarBase_);
    IntelCtl6Deps deps;
    deps.bus = ctx_.transports.lowLevel.get();
    const S04aStatus st = ctl6.onApplyRatioLimits(deps, ccd0P, ccd0PCnt, ccd0E, ccd0ECnt, ccd1P, ccd1E);
    if (st.error != 0) {
        setBanner(QStringLiteral("apply-ratios failed: %1").arg(formatErrno(st.error)), true, st.error);
        return false;
    }
    setBanner(QStringLiteral("Turbo Ratio Limits applied (%1).").arg(formatOpsLog(st.opsLog)), false, 0);
    return true;
}

bool R9D07IntelCtlPanel::applySynchAllP() {
    const QString txt = synchPEdit_ ? synchPEdit_->text().trimmed() : QString();
    if (!confirmWrite(QStringLiteral("Confirm Synch All P-Cores"),
                      QStringLiteral("Program all P-cores to ratio %1 (with fractional granular support)?").arg(txt))) {
        return false;
    }
    if (!requireIntelLiveBus(QStringLiteral("Synch All P"))) {
        return false;
    }
    IntelCtl6Controller ctl6(topo_, mchbarBase_);
    IntelCtl6Deps deps;
    deps.bus = ctx_.transports.lowLevel.get();
    const S04aStatus st = ctl6.onSynchAllP(deps, txt.toStdString(), executionMode_);
    if (st.error != 0) {
        setBanner(QStringLiteral("Synch All P failed: %1").arg(formatErrno(st.error)), true, st.error);
        return false;
    }
    setBanner(QStringLiteral("Synch All P applied: %1.").arg(formatOpsLog(st.opsLog)), false, 0);
    return true;
}

bool R9D07IntelCtlPanel::applySynchAllE() {
    const QString txt = synchEEdit_ ? synchEEdit_->text().trimmed() : QString();
    if (!confirmWrite(QStringLiteral("Confirm Synch All E-Cores"),
                      QStringLiteral("Program all E-cores to ratio %1 (with fractional granular support)?").arg(txt))) {
        return false;
    }
    if (!requireIntelLiveBus(QStringLiteral("Synch All E"))) {
        return false;
    }
    IntelCtl6Controller ctl6(topo_, mchbarBase_);
    IntelCtl6Deps deps;
    deps.bus = ctx_.transports.lowLevel.get();
    const S04aStatus st = ctl6.onSynchAllE(deps, txt.toStdString(), executionMode_);
    if (st.error != 0) {
        setBanner(QStringLiteral("Synch All E failed: %1").arg(formatErrno(st.error)), true, st.error);
        return false;
    }
    setBanner(QStringLiteral("Synch All E applied: %1.").arg(formatOpsLog(st.opsLog)), false, 0);
    return true;
}

bool R9D07IntelCtlPanel::applyRingRatio() {
    const QString txt = ringRatioEdit_ ? ringRatioEdit_->text().trimmed() : QString();
    if (!confirmWrite(QStringLiteral("Confirm Ring Ratio Write"),
                      QStringLiteral("Program Ring ratio %1 (OCMB 0x80000210/11 + MSR 0x620)?").arg(txt))) {
        return false;
    }
    if (!requireIntelLiveBus(QStringLiteral("Ring write"))) {
        return false;
    }
    if (generation_ == Generation::HedtCtl2) {
        IntelCtl2Controller ctl2(topo_, fivrRailsCheck_ && fivrRailsCheck_->isChecked());
        const S04aStatus st = ctl2.onApplyRing(*ctx_.transports.lowLevel, nullptr, false, 1250u, txt.toStdString());
        if (st.error != 0) {
            setBanner(QStringLiteral("HEDT ring write failed: %1").arg(formatErrno(st.error)), true, st.error);
            return false;
        }
        setBanner(QStringLiteral("HEDT Ring ratio %1 applied.").arg(txt), false, 0);
        return true;
    }

    IntelCtl6Controller ctl6(topo_, mchbarBase_);
    IntelCtl6Deps deps;
    deps.bus = ctx_.transports.lowLevel.get();
    const S04aStatus st = ctl6.onApplyRing(deps, txt.toStdString(), executionMode_);
    if (st.error != 0) {
        setBanner(QStringLiteral("Ring ratio write failed: %1").arg(formatErrno(st.error)), true, st.error);
        return false;
    }
    setBanner(QStringLiteral("Ring ratio %1 applied (%2).").arg(txt).arg(formatOpsLog(st.opsLog)), false, 0);
    return true;
}

bool R9D07IntelCtlPanel::applySpecificCores() {
    syncSpecificCoreModelFromTable();
    if (!confirmWrite(QStringLiteral("Confirm Per-Core Matrix Write"),
                      QStringLiteral("Program per-core ratios/granular deltas for %1 cores via OCMB?")
                          .arg(static_cast<int>(coreModel_.rowCount())))) {
        return false;
    }
    if (!requireIntelLiveBus(QStringLiteral("Specific cores write"))) {
        return false;
    }

    IntelCtl6Controller ctl6(topo_, mchbarBase_);
    ctl6.coreWidget() = coreModel_;
    IntelCtl6Deps deps;
    deps.bus = ctx_.transports.lowLevel.get();
    const bool vRule = voltageRuleCheck_ && voltageRuleCheck_->isChecked();
    const bool prioCcd0 = prioritizeCcd0Check_ && prioritizeCcd0Check_->isChecked();
    const S04aStatus st = ctl6.onApplySpecificCores(deps, vRule, prioCcd0, executionMode_);
    if (st.error != 0) {
        setBanner(QStringLiteral("Specific cores write failed: %1").arg(formatErrno(st.error)), true, st.error);
        return false;
    }
    const QString quirks = joinQuirks(st.quirksTriggered);
    setBanner(quirks.isEmpty()
                  ? QStringLiteral("Per-core matrix applied (%1 cores).").arg(static_cast<int>(coreModel_.rowCount()))
                  : QStringLiteral("Per-core matrix applied (quirks: %1).").arg(quirks),
              false, 0);
    return true;
}

void R9D07IntelCtlPanel::toggleSpecificCoreSort() {
    syncSpecificCoreModelFromTable();
    coreModel_.toggleSortOrder();
    populateSpecificCoreTable();
    setBanner(QStringLiteral("Specific core table sorted by %1.")
                  .arg(coreModel_.sortedByRank() ? QStringLiteral("VID Rank") : QStringLiteral("Core Index")),
              false, 0);
}

void R9D07IntelCtlPanel::synchSpecificCoreOverrides() {
    syncSpecificCoreModelFromTable();
    const std::size_t n = coreModel_.synchAllOverridesFromCore0();
    populateSpecificCoreTable();
    setBanner(QStringLiteral("Synchronized Override flag from Core0 across %1 rows (0 HW writes).")
                  .arg(static_cast<int>(n)),
              false, 0);
}

// ============================================================================
// Subcommands #6..#10: apply-fabric, apply-npu, apply-ngu, apply-gt, water-preset
// ============================================================================

bool R9D07IntelCtlPanel::applyFabric() {
    const unsigned c0Min = fabCcd0MinSpin_ ? static_cast<unsigned>(fabCcd0MinSpin_->value()) : 24u;
    const unsigned c0Max = fabCcd0MaxSpin_ ? static_cast<unsigned>(fabCcd0MaxSpin_->value()) : 42u;
    const unsigned c1Min = fabCcd1MinSpin_ ? static_cast<unsigned>(fabCcd1MinSpin_->value()) : 24u;
    const unsigned c1Max = fabCcd1MaxSpin_ ? static_cast<unsigned>(fabCcd1MaxSpin_->value()) : 42u;
    const QString freqTxt = fabFreqEdit_ ? fabFreqEdit_->text().trimmed() : QString();

    if (!confirmWrite(QStringLiteral("Confirm Fabric Write"),
                      QStringLiteral("Apply Fabric/UFS CCD0 [%1..%2], CCD1 [%3..%4], Freq=%5 MHz?")
                          .arg(c0Min).arg(c0Max).arg(c1Min).arg(c1Max).arg(freqTxt))) {
        return false;
    }
    if (!requireIntelLiveBus(QStringLiteral("apply-fabric"))) {
        return false;
    }
    bool ok = false;
    const double freqMhz = freqTxt.toDouble(&ok);
    if (!ok || !std::isfinite(freqMhz) || freqMhz <= 0.0) {
        setBanner(QStringLiteral("Invalid Fabric frequency MHz."), true, -EINVAL);
        return false;
    }

    IntelCtl6Controller ctl6(topo_, mchbarBase_);
    IntelCtl6Deps deps;
    deps.bus = ctx_.transports.lowLevel.get();
    const S04aStatus st = ctl6.onApplyFabric(deps, c0Min, c0Max, c1Min, c1Max, freqMhz, executionMode_);
    if (st.error != 0) {
        setBanner(QStringLiteral("apply-fabric failed: %1").arg(formatErrno(st.error)), true, st.error);
        return false;
    }
    setBanner(QStringLiteral("Fabric applied (%1).").arg(formatOpsLog(st.opsLog)), false, 0);
    return true;
}

bool R9D07IntelCtlPanel::applyNpu() {
    const QString ratioTxt = npuRatioEdit_ ? npuRatioEdit_->text().trimmed() : QString();
    const bool useSysfs = npuSysfsCheck_ && npuSysfsCheck_->isChecked();
    if (!confirmWrite(QStringLiteral("Confirm NPU Ratio Write"),
                      QStringLiteral("Apply NPU Ratio=%1 via OCMB 0x80000810/0x80000811%2?")
                          .arg(ratioTxt)
                          .arg(useSysfs ? QStringLiteral(" + PCI 0x8086:0xd71d unbind/rebind")
                                        : QString()))) {
        return false;
    }
    if (!requireIntelLiveBus(QStringLiteral("apply-npu"))) {
        return false;
    }

    core::R8SysfsTransport *sysfs = pciSysfsOverride_ ? pciSysfsOverride_.get() : ctx_.transports.pciSysfs.get();
    if (useSysfs && sysfs != nullptr) {
        core::NpuApplyConfig cfg;
        cfg.cpu = ctx_.initialCpu;
        cfg.requireApplyConfirmation = true;
        cfg.applyConfirmed = true;
        lastNpuApplyResult_ = core::executeNpuRatioApply(
            ratioTxt.toStdString(), *ctx_.transports.lowLevel, *sysfs, cfg);
        if (lastNpuApplyResult_.error != 0 || !lastNpuApplyResult_.applied) {
            setBanner(QStringLiteral("apply-npu failed (%1): %2")
                          .arg(formatErrno(lastNpuApplyResult_.error))
                          .arg(QString::fromUtf8(lastNpuApplyResult_.feedbackMessage.c_str())),
                      true, lastNpuApplyResult_.error ? lastNpuApplyResult_.error : -EIO);
            return false;
        }
        setBanner(QStringLiteral("NPU ratio %1 applied via fixed PCI unbind/rebind (payload=%2).")
                      .arg(lastNpuApplyResult_.requestedRatio)
                      .arg(formatHex64(lastNpuApplyResult_.setPayloadLow, 8)),
                  false, 0);
        return true;
    }

    IntelCtl6Controller ctl6(topo_, mchbarBase_);
    SysfsToPciControllerAdapter adapter(sysfs);
    IntelCtl6Deps deps;
    deps.bus = ctx_.transports.lowLevel.get();
    deps.pciSysfs = (useSysfs && sysfs != nullptr) ? &adapter : nullptr;
    const S04aStatus st = ctl6.onApplyNpu(deps, ratioTxt.toStdString(), executionMode_);
    if (st.error != 0) {
        setBanner(QStringLiteral("apply-npu failed: %1").arg(formatErrno(st.error)), true, st.error);
        return false;
    }
    setBanner(QStringLiteral("NPU ratio %1 applied (%2).").arg(ratioTxt).arg(formatOpsLog(st.opsLog)), false, 0);
    return true;
}

bool R9D07IntelCtlPanel::applyNgu() {
    const QString ratioTxt = nguRatioEdit_ ? nguRatioEdit_->text().trimmed() : QString();
    if (!confirmWrite(QStringLiteral("Confirm NGU Ratio Write"),
                      QStringLiteral("Apply NGU Ratio=%1 (OCMB 0x80000710/11 + MSR 0x607/608 + MMIO 0x5DA0/5DA4)?")
                          .arg(ratioTxt))) {
        return false;
    }
    if (!requireIntelLiveBus(QStringLiteral("apply-ngu"))) {
        return false;
    }
    std::uint64_t cfgMchbar = mchbarBase_;
    if (!parseMchbarFromEdit(cfgMchbar)) {
        setBanner(QStringLiteral("Invalid MCHBAR base address."), true, -EINVAL);
        return false;
    }
    mchbarBase_ = cfgMchbar;

    S04aStatus st;
    if (generation_ == Generation::ArrowLakeCtl3) {
        IntelCtl3Controller ctl3(topo_, mchbarBase_);
        st = ctl3.onApplyNgu(*ctx_.transports.lowLevel, ratioTxt.toStdString(), executionMode_);
    } else {
        IntelCtl6Controller ctl6(topo_, mchbarBase_);
        IntelCtl6Deps deps;
        deps.bus = ctx_.transports.lowLevel.get();
        st = ctl6.onApplyNgu(deps, ratioTxt.toStdString(), executionMode_);
    }
    if (st.error != 0) {
        setBanner(QStringLiteral("apply-ngu failed: %1").arg(formatErrno(st.error)), true, st.error);
        return false;
    }
    setBanner(QStringLiteral("NGU ratio %1 applied (%2).").arg(ratioTxt).arg(formatOpsLog(st.opsLog)), false, 0);
    return true;
}

bool R9D07IntelCtlPanel::applyGt() {
    const QString ratioTxt = gtRatioEdit_ ? gtRatioEdit_->text().trimmed() : QString();
    if (!confirmWrite(QStringLiteral("Confirm GT Ratio Write"),
                      QStringLiteral("Apply GT Ratio=%1 via OCMB 0x80000110/0x80000111?").arg(ratioTxt))) {
        return false;
    }
    if (!requireIntelLiveBus(QStringLiteral("apply-gt"))) {
        return false;
    }
    IntelCtl6Controller ctl6(topo_, mchbarBase_);
    IntelCtl6Deps deps;
    deps.bus = ctx_.transports.lowLevel.get();
    const S04aStatus st = ctl6.onApplyGt(deps, ratioTxt.toStdString(), executionMode_);
    if (st.error != 0) {
        setBanner(QStringLiteral("apply-gt failed: %1").arg(formatErrno(st.error)), true, st.error);
        return false;
    }
    setBanner(QStringLiteral("GT ratio %1 applied (%2).").arg(ratioTxt).arg(formatOpsLog(st.opsLog)), false, 0);
    return true;
}

bool R9D07IntelCtlPanel::applyMemss() {
    const QString ratioTxt = memssRatioEdit_ ? memssRatioEdit_->text().trimmed() : QString();
    if (!confirmWrite(QStringLiteral("Confirm ARL MemSS Write"),
                      QStringLiteral("Apply ARL MemSS Ratio=%1 (Q05 RUN_BUSY 0x80000610/0x80000611)?").arg(ratioTxt))) {
        return false;
    }
    if (!requireIntelLiveBus(QStringLiteral("apply-memss"))) {
        return false;
    }
    IntelCtl3Controller ctl3(topo_, mchbarBase_);
    const S04aStatus st = ctl3.onApplyMemss(*ctx_.transports.lowLevel, ratioTxt.toStdString(), executionMode_);
    if (st.error != 0) {
        setBanner(QStringLiteral("ARL MemSS write failed: %1").arg(formatErrno(st.error)), true, st.error);
        return false;
    }
    setBanner(QStringLiteral("ARL MemSS ratio %1 applied (%2).").arg(ratioTxt).arg(formatOpsLog(st.opsLog)), false, 0);
    return true;
}

bool R9D07IntelCtlPanel::applyBclk() {
    const QString cpuTxt = bclkCpuEdit_ ? bclkCpuEdit_->text().trimmed() : QString();
    const QString pcieTxt = bclkPcieEdit_ ? bclkPcieEdit_->text().trimmed() : QString();
    if (!confirmWrite(QStringLiteral("Confirm BCLK Write"),
                      QStringLiteral("Apply CPU BCLK=%1 MHz, PCIe BCLK=%2 MHz (Q03 null-clkgen guarded)?")
                          .arg(cpuTxt)
                          .arg(pcieTxt))) {
        return false;
    }
    if (!requireIntelLiveBus(QStringLiteral("BCLK write"))) {
        return false;
    }
    IntelCtl6Controller ctl6(topo_, mchbarBase_);
    IntelCtl6Deps deps;
    deps.bus = ctx_.transports.lowLevel.get();
    deps.clkgen = clkgen_.get();
    const S04aStatus st = ctl6.onApplyBclk(deps, cpuTxt.toStdString(), pcieTxt.toStdString(), executionMode_);
    if (st.error != 0) {
        setBanner(QStringLiteral("BCLK write failed (%1): %2")
                      .arg(formatErrno(st.error))
                      .arg(QString::fromUtf8(st.dialogBody.c_str())),
                  true, st.error);
        return false;
    }
    setBanner(QStringLiteral("BCLK applied (%1).").arg(formatOpsLog(st.opsLog)), false, 0);
    return true;
}

bool R9D07IntelCtlPanel::applyDomain2Setting() {
    const unsigned idx = settingCombo_ && settingCombo_->currentIndex() >= 0
                             ? static_cast<unsigned>(settingCombo_->currentIndex())
                             : 0u;
    const QString label = settingCombo_ ? settingCombo_->currentText() : QStringLiteral("0");
    const QString valTxt = settingValueEdit_ ? settingValueEdit_->text().trimmed() : QString();
    if (!confirmWrite(QStringLiteral("Confirm Setting Write"),
                      QStringLiteral("Write value '%1' to setting '%2'?").arg(valTxt).arg(label))) {
        return false;
    }
    if (!requireIntelLiveBus(QStringLiteral("Setting write"))) {
        return false;
    }
    if (generation_ == Generation::GraniteRapidsCtl5) {
        IntelCtl5Controller ctl5(topo_, mchbarBase_);
        const S04aStatus st = ctl5.onWriteSetting(*ctx_.transports.lowLevel, idx, valTxt.toStdString());
        if (st.error != 0) {
            setBanner(QStringLiteral("GNR-SP setting write failed: %1").arg(formatErrno(st.error)), true, st.error);
            return false;
        }
        setBanner(QStringLiteral("GNR-SP setting applied: %1.").arg(formatOpsLog(st.opsLog)), false, 0);
        return true;
    }
    if (generation_ == Generation::AlderRaptorZ790Ctl || generation_ == Generation::HedtCtl2) {
        core::Z790IntelCtlPlatformState plat;
        plat.physCores = topo_.physicalCores;
        plat.pCores = topo_.pCoreCount;
        plat.eCores = topo_.eCoreCount;
        plat.logicalCores = topo_.logicalCores;
        core::Z790IntelCtlDomain2Request req;
        req.domain2Index = idx;
        req.valueText = valTxt.toStdString();
        const core::Z790IntelCtlDomain2Result res =
            core::executeZ790IntelCtlDomain2(*ctx_.transports.lowLevel, plat, req, intelGapsMode());
        if (res.error != 0) {
            setBanner(QStringLiteral("Z790 setting write failed: %1").arg(formatErrno(res.error)), true, res.error);
            return false;
        }
        setBanner(QStringLiteral("Z790 setting '%1' applied.").arg(QString::fromUtf8(res.settingName.c_str())),
                  false, 0);
        return true;
    }

    IntelCtl6Controller ctl6(topo_, mchbarBase_);
    IntelCtl6Deps deps;
    deps.bus = ctx_.transports.lowLevel.get();
    const S04aStatus st = ctl6.onWriteSetting(deps, idx, valTxt.toStdString());
    if (st.error != 0) {
        setBanner(QStringLiteral("NVL setting write failed: %1").arg(formatErrno(st.error)), true, st.error);
        return false;
    }
    setBanner(QStringLiteral("NVL setting applied: %1.").arg(formatOpsLog(st.opsLog)), false, 0);
    return true;
}

bool R9D07IntelCtlPanel::applyWaterPreset() {
    const int sp = waterSpSpin_ ? waterSpSpin_->value() : topo_.overallSp;
    const QString brand = cpuBrandEdit_ ? cpuBrandEdit_->text().trimmed() : QString();
    const QString mobo = moboEdit_ ? moboEdit_->text().trimmed() : QString();
    if (!confirmWrite(QStringLiteral("Confirm Water-Cooled Preset"),
                      QStringLiteral("Apply Water-Cooled Preset for CPU '%1' (SP=%2, PL1/PL2=600W)?")
                          .arg(brand)
                          .arg(sp))) {
        return false;
    }
    if (!requireIntelLiveBus(QStringLiteral("water-preset"))) {
        return false;
    }

    topo_.overallSp = sp;
    GuiPlatformEnv env(mobo.toStdString(), brand.toStdString());
    if (generation_ == Generation::GraniteRapidsCtl5) {
        IntelCtl5Controller ctl5(topo_, mchbarBase_);
        lastWaterPreset_ = ctl5.onWaterPreset(*ctx_.transports.lowLevel, env);
    } else {
        IntelCtl6Controller ctl6(topo_, mchbarBase_);
        IntelCtl6Deps deps;
        deps.bus = ctx_.transports.lowLevel.get();
        deps.env = &env;
        lastWaterPreset_ = ctl6.onWaterPreset(deps, executionMode_);
    }

    if (lastWaterPreset_.error != 0) {
        if (waterSummaryLabel_) {
            waterSummaryLabel_->setText(
                QStringLiteral("Water preset rejected: %1").arg(formatErrno(lastWaterPreset_.error)));
        }
        setBanner(QStringLiteral("water-preset failed: %1").arg(formatErrno(lastWaterPreset_.error)),
                  true, lastWaterPreset_.error);
        return false;
    }

    const QString summary =
        QStringLiteral("BaseSP=%1 | Delta=%2 MHz | 2C=%3 MHz (%4 mV) | 4C=%5 MHz (%6 mV) | AllC=%7 MHz (%8 mV) | PL1/PL2=%9 W")
            .arg(lastWaterPreset_.baseSp)
            .arg(lastWaterPreset_.deltaSpMhz, 0, 'f', 1)
            .arg(lastWaterPreset_.target2CoreMhz, 0, 'f', 1)
            .arg(lastWaterPreset_.voltage2CoreMv, 0, 'f', 1)
            .arg(lastWaterPreset_.target4CoreMhz, 0, 'f', 1)
            .arg(lastWaterPreset_.voltage4CoreMv, 0, 'f', 1)
            .arg(lastWaterPreset_.targetAllCoreMhz, 0, 'f', 1)
            .arg(lastWaterPreset_.voltageAllCoreMv, 0, 'f', 1)
            .arg(lastWaterPreset_.pl1Pl2Watts);
    if (waterSummaryLabel_) waterSummaryLabel_->setText(summary);
    setBanner(QStringLiteral("Water preset applied: %1").arg(summary), false, 0);
    return true;
}

// ============================================================================
// Subcommands #11 & #12: profile-save & profile-load
// ============================================================================

IntelCtl6BinaryProfile R9D07IntelCtlPanel::buildNvlProfileFromUi() const {
    IntelCtl6BinaryProfile p;
    bool ok = false;
    if (profCpuBclkEdit_) {
        const double v = profCpuBclkEdit_->text().trimmed().toDouble(&ok);
        if (ok && std::isfinite(v)) p.cpuBclkMhz = static_cast<float>(v);
    }
    if (profSocBclkEdit_) {
        const double v = profSocBclkEdit_->text().trimmed().toDouble(&ok);
        if (ok && std::isfinite(v)) p.socBclkMhz = static_cast<float>(v);
    }
    if (profPcieBclkEdit_) {
        const double v = profPcieBclkEdit_->text().trimmed().toDouble(&ok);
        if (ok && std::isfinite(v)) p.pcieBclkMhz = static_cast<float>(v);
    }
    std::vector<int> ratios;
    if (profCoreRatiosEdit_ && parseCsvInts(profCoreRatiosEdit_->text(), ratios)) {
        const std::size_t n = std::min<std::size_t>(ratios.size(), p.perCoreRatios.size());
        for (std::size_t i = 0u; i < n; ++i) {
            const int r = ratios[i] < 0 ? 0 : (ratios[i] > 255 ? 255 : ratios[i]);
            p.perCoreRatios[i] = static_cast<std::uint8_t>(r);
        }
    }
    p.nguRatio = static_cast<std::uint8_t>(profNguSpin_ ? profNguSpin_->value() : 0);
    p.gtRatio = static_cast<std::uint8_t>(profGtSpin_ ? profGtSpin_->value() : 0);
    p.memssRatio = static_cast<std::uint8_t>(profMemssSpin_ ? profMemssSpin_->value() : 0);
    p.npuRatio = static_cast<std::uint8_t>(profNpuSpin_ ? profNpuSpin_->value() : 0);
    p.ufsCcd0Min = static_cast<std::uint8_t>(fabCcd0MinSpin_ ? fabCcd0MinSpin_->value() : 24);
    p.ufsCcd0Max = static_cast<std::uint8_t>(fabCcd0MaxSpin_ ? fabCcd0MaxSpin_->value() : 42);
    p.ufsCcd1Min = static_cast<std::uint8_t>(fabCcd1MinSpin_ ? fabCcd1MinSpin_->value() : 24);
    p.ufsCcd1Max = static_cast<std::uint8_t>(fabCcd1MaxSpin_ ? fabCcd1MaxSpin_->value() : 42);
    (void)parseCsvUint8Array8(ccd0PRatiosEdit_ ? ccd0PRatiosEdit_->text() : QString(), p.ccd0PTrl);
    (void)parseCsvUint8Array8(ccd0ERatiosEdit_ ? ccd0ERatiosEdit_->text() : QString(), p.ccd0ETrl);
    (void)parseCsvUint8Array8(ccd1PRatiosEdit_ ? ccd1PRatiosEdit_->text() : QString(), p.ccd1PTrl);
    (void)parseCsvUint8Array8(ccd1ERatiosEdit_ ? ccd1ERatiosEdit_->text() : QString(), p.ccd1ETrl);
    return p;
}

IntelCtl5BinaryProfile R9D07IntelCtlPanel::buildGnrProfileFromUi() const {
    IntelCtl5BinaryProfile p;
    bool ok = false;
    if (profCpuBclkEdit_) {
        const double v = profCpuBclkEdit_->text().trimmed().toDouble(&ok);
        if (ok && std::isfinite(v)) p.cpuBclkMhz = static_cast<float>(v);
    }
    if (profSocBclkEdit_) {
        const double v = profSocBclkEdit_->text().trimmed().toDouble(&ok);
        if (ok && std::isfinite(v)) p.socBclkMhz = static_cast<float>(v);
    }
    std::vector<int> ratios;
    if (profCoreRatiosEdit_ && parseCsvInts(profCoreRatiosEdit_->text(), ratios)) {
        const std::size_t n = std::min<std::size_t>(ratios.size(), p.perCoreRatios.size());
        for (std::size_t i = 0u; i < n; ++i) {
            const int r = ratios[i] < 0 ? 0 : (ratios[i] > 255 ? 255 : ratios[i]);
            p.perCoreRatios[i] = static_cast<std::uint8_t>(r);
        }
    }
    (void)parseCsvUint8Array8(ccd0PRatiosEdit_ ? ccd0PRatiosEdit_->text() : QString(), p.trlRatios);
    (void)parseCsvUint8Array8(ccd0PCountsEdit_ ? ccd0PCountsEdit_->text() : QString(), p.trlCounts);
    p.ufsCu0Min = static_cast<std::uint8_t>(fabCcd0MinSpin_ ? fabCcd0MinSpin_->value() : 24);
    p.ufsCu0Max = static_cast<std::uint8_t>(fabCcd0MaxSpin_ ? fabCcd0MaxSpin_->value() : 42);
    p.ufsCu1Min = static_cast<std::uint8_t>(fabCcd1MinSpin_ ? fabCcd1MinSpin_->value() : 24);
    p.ufsCu1Max = static_cast<std::uint8_t>(fabCcd1MaxSpin_ ? fabCcd1MaxSpin_->value() : 42);
    return p;
}

IntelCtl2CsvProfile R9D07IntelCtlPanel::buildHedtProfileFromUi() const {
    IntelCtl2CsvProfile p;
    bool ok = false;
    if (profCpuBclkEdit_) {
        const double v = profCpuBclkEdit_->text().trimmed().toDouble(&ok);
        if (ok && std::isfinite(v)) p.bclkMhz = v;
    }
    if (profPcieBclkEdit_) {
        const double v = profPcieBclkEdit_->text().trimmed().toDouble(&ok);
        if (ok && std::isfinite(v)) p.pcieMhz = v;
    }
    std::array<std::uint8_t, 8> arr{};
    if (parseCsvUint8Array8(ccd0PRatiosEdit_ ? ccd0PRatiosEdit_->text() : QString(), arr)) {
        for (std::size_t i = 0u; i < 8u; ++i) p.pCoreRatios[i] = static_cast<double>(arr[i]);
    }
    if (parseCsvUint8Array8(ccd0PCountsEdit_ ? ccd0PCountsEdit_->text() : QString(), arr)) {
        for (std::size_t i = 0u; i < 8u; ++i) p.pCoreCounts[i] = static_cast<double>(arr[i]);
    }
    if (parseCsvUint8Array8(ccd0ERatiosEdit_ ? ccd0ERatiosEdit_->text() : QString(), arr)) {
        for (std::size_t i = 0u; i < 8u; ++i) p.eCoreRatios[i] = static_cast<double>(arr[i]);
    }
    if (parseCsvUint8Array8(ccd0ECountsEdit_ ? ccd0ECountsEdit_->text() : QString(), arr)) {
        for (std::size_t i = 0u; i < 8u; ++i) p.eCoreCounts[i] = static_cast<double>(arr[i]);
    }
    std::vector<double> cr;
    if (profCoreRatiosEdit_ && parseCsvDoubles(profCoreRatiosEdit_->text(), cr)) {
        p.perCoreRatios = cr;
    }
    p.cacheRatio620[0] = 42.0;
    p.cacheRatio620[1] = 24.0;
    return p;
}

IntelCtl3CsvProfile R9D07IntelCtlPanel::buildArlProfileFromUi() const {
    IntelCtl3CsvProfile p;
    p.base = buildHedtProfileFromUi();
    p.vLimitsMv = {{1450.0, 1250.0, 1300.0, 1200.0, 1150.0, 1150.0, 1350.0}};
    p.subDomainRatios[0] = 30u;
    p.subDomainRatios[1] = 32u;
    p.subDomainRatios[2] = static_cast<std::uint8_t>(profMemssSpin_ ? profMemssSpin_->value() : 30);
    p.subDomainRatios[3] = static_cast<std::uint8_t>(profNguSpin_ ? profNguSpin_->value() : 32);
    p.subDomainRatios[4] = static_cast<std::uint8_t>(profNpuSpin_ ? profNpuSpin_->value() : 28);
    return p;
}

void R9D07IntelCtlPanel::applyProfileSummaryToTable(const QString &formatName,
                                                    std::size_t byteCount,
                                                    const QString &statusNote,
                                                    const QStringList &keys,
                                                    const QStringList &values) {
    if (!profileTable_) return;
    profileTable_->setRowCount(0);
    appendRow3(profileTable_, QStringLiteral("format"), formatName, statusNote);
    appendRow3(profileTable_, QStringLiteral("size_bytes"), QString::number(static_cast<qulonglong>(byteCount)),
               QStringLiteral("Exact wire/file length"));
    const int n = std::min(keys.size(), values.size());
    for (int i = 0; i < n; ++i) {
        appendRow3(profileTable_, keys.at(i), values.at(i), QString());
    }
}

bool R9D07IntelCtlPanel::saveProfileToPath(const QString &directPath) {
    QString path = directPath.isEmpty() && profilePathEdit_ ? profilePathEdit_->text().trimmed() : directPath;
    if (path.isEmpty() && !d07DialogsSuppressed(suppressDialogs_)) {
        path = QFileDialog::getSaveFileName(
            this,
            QStringLiteral("Save Intel Controls Profile"),
            QString(),
            QStringLiteral("Profile Files (*.pro *.json);;All Files (*)"));
    }
    if (path.isEmpty()) {
        setBanner(QStringLiteral("Profile save cancelled: no destination path provided."), true, -EINVAL);
        return false;
    }
    if (profilePathEdit_) profilePathEdit_->setText(path);

    const ProfileFormat fmt = static_cast<ProfileFormat>(
        profileFormatCombo_ && profileFormatCombo_->currentIndex() >= 0
            ? profileFormatCombo_->currentIndex()
            : 0);

    QtFileProfileStore store;
    const std::string pathUtf8 = path.toStdString();
    QStringList keys;
    QStringList vals;

    if (fmt == ProfileFormat::PortableJson) {
        QJsonObject obj;
        obj.insert(QStringLiteral("schema"), QStringLiteral("octool.r9.d07.profile.v1"));
        obj.insert(QStringLiteral("cpu_bclk_mhz"), profCpuBclkEdit_ ? profCpuBclkEdit_->text().trimmed() : QStringLiteral("100.0"));
        obj.insert(QStringLiteral("soc_bclk_mhz"), profSocBclkEdit_ ? profSocBclkEdit_->text().trimmed() : QStringLiteral("100.0"));
        obj.insert(QStringLiteral("pcie_bclk_mhz"), profPcieBclkEdit_ ? profPcieBclkEdit_->text().trimmed() : QStringLiteral("100.0"));
        obj.insert(QStringLiteral("core_ratios"), profCoreRatiosEdit_ ? profCoreRatiosEdit_->text().trimmed() : QString());
        obj.insert(QStringLiteral("ngu_ratio"), profNguSpin_ ? profNguSpin_->value() : 0);
        obj.insert(QStringLiteral("gt_ratio"), profGtSpin_ ? profGtSpin_->value() : 0);
        obj.insert(QStringLiteral("memss_ratio"), profMemssSpin_ ? profMemssSpin_->value() : 0);
        obj.insert(QStringLiteral("npu_ratio"), profNpuSpin_ ? profNpuSpin_->value() : 0);
        const QByteArray json = QJsonDocument(obj).toJson(QJsonDocument::Indented);
        const auto *ptr = reinterpret_cast<const std::uint8_t *>(json.constData());
        const std::vector<std::uint8_t> bytes(ptr, ptr + json.size());
        const int rc = store.writeBytes(pathUtf8, bytes);
        if (rc != 0) {
            setBanner(QStringLiteral("JSON profile save failed: %1").arg(formatErrno(rc)), true, rc);
            return false;
        }
        keys << QStringLiteral("path") << QStringLiteral("ngu/gt/memss/npu");
        vals << path << QStringLiteral("%1 / %2 / %3 / %4")
                            .arg(profNguSpin_ ? profNguSpin_->value() : 0)
                            .arg(profGtSpin_ ? profGtSpin_->value() : 0)
                            .arg(profMemssSpin_ ? profMemssSpin_->value() : 0)
                            .arg(profNpuSpin_ ? profNpuSpin_->value() : 0);
        applyProfileSummaryToTable(QStringLiteral("D07 Portable JSON"), bytes.size(), QStringLiteral("Saved"), keys, vals);
        setBanner(QStringLiteral("Saved JSON profile (%1 bytes) to %2.")
                      .arg(static_cast<qulonglong>(bytes.size()))
                      .arg(path),
                  false, 0);
        return true;
    }

    if (fmt == ProfileFormat::NvlBinaryPro) {
        const IntelCtl6BinaryProfile prof = buildNvlProfileFromUi();
        IntelCtl6Controller ctl6(topo_, mchbarBase_);
        IntelCtl6Deps deps;
        deps.profileStore = &store;
        const S04aStatus st = ctl6.onSaveProfile(deps, pathUtf8, prof);
        if (st.error != 0) {
            setBanner(QStringLiteral("NVL .pro save failed: %1").arg(formatErrno(st.error)), true, st.error);
            return false;
        }
        keys << QStringLiteral("cpu_bclk_mhz") << QStringLiteral("ngu_ratio") << QStringLiteral("gt/memss/npu");
        vals << QString::number(static_cast<double>(prof.cpuBclkMhz), 'f', 2)
             << QString::number(prof.nguRatio)
             << QStringLiteral("%1 / %2 / %3").arg(prof.gtRatio).arg(prof.memssRatio).arg(prof.npuRatio);
        applyProfileSummaryToTable(QStringLiteral("NVL Binary .pro (0x18f2)"),
                                   static_cast<std::size_t>(core::r84_s04a::kIntelCtl6ProfileBytes),
                                   QStringLiteral("Saved"), keys, vals);
        setBanner(QStringLiteral("Saved NVL binary profile (6386 bytes) to %1.").arg(path), false, 0);
        return true;
    }

    if (fmt == ProfileFormat::GnrBinaryPro) {
        const IntelCtl5BinaryProfile prof = buildGnrProfileFromUi();
        IntelCtl5Controller ctl5(topo_, mchbarBase_);
        const S04aStatus st = ctl5.onSaveProfile(store, pathUtf8, prof);
        if (st.error != 0) {
            setBanner(QStringLiteral("GNR-SP .pro save failed: %1").arg(formatErrno(st.error)), true, st.error);
            return false;
        }
        keys << QStringLiteral("cpu_bclk_mhz") << QStringLiteral("soc_bclk_mhz");
        vals << QString::number(static_cast<double>(prof.cpuBclkMhz), 'f', 2)
             << QString::number(static_cast<double>(prof.socBclkMhz), 'f', 2);
        applyProfileSummaryToTable(QStringLiteral("GNR-SP Binary .pro (0x7aa)"),
                                   static_cast<std::size_t>(core::r84_s04a::kIntelCtl5ProfileBytes),
                                   QStringLiteral("Saved"), keys, vals);
        setBanner(QStringLiteral("Saved GNR-SP binary profile (1962 bytes) to %1.").arg(path), false, 0);
        return true;
    }

    if (fmt == ProfileFormat::ArlCsvPro) {
        const IntelCtl3CsvProfile prof = buildArlProfileFromUi();
        IntelCtl3Controller ctl3(topo_, mchbarBase_);
        const S04aStatus st = ctl3.onSaveProfile(store, pathUtf8, prof);
        if (st.error != 0) {
            setBanner(QStringLiteral("ARL CSV .pro save failed: %1").arg(formatErrno(st.error)), true, st.error);
            return false;
        }
        const std::string csv = core::r84_s04a::serializeIntelCtl3CsvProfile(prof);
        keys << QStringLiteral("bclk_mhz") << QStringLiteral("sub_domains");
        vals << QString::number(prof.base.bclkMhz, 'f', 2)
             << QStringLiteral("MemSS=%1 NGU=%2 NPU=%3")
                    .arg(prof.subDomainRatios[2])
                    .arg(prof.subDomainRatios[3])
                    .arg(prof.subDomainRatios[4]);
        applyProfileSummaryToTable(QStringLiteral("ARL CSV .pro (26 rows)"), csv.size(), QStringLiteral("Saved"), keys, vals);
        setBanner(QStringLiteral("Saved ARL CSV profile (%1 bytes) to %2.")
                      .arg(static_cast<qulonglong>(csv.size()))
                      .arg(path),
                  false, 0);
        return true;
    }

    const IntelCtl2CsvProfile prof = buildHedtProfileFromUi();
    IntelCtl2Controller ctl2(topo_);
    const S04aStatus st = ctl2.onSaveProfile(store, pathUtf8, prof);
    if (st.error != 0) {
        setBanner(QStringLiteral("HEDT CSV .pro save failed: %1").arg(formatErrno(st.error)), true, st.error);
        return false;
    }
    const std::string csv = core::r84_s04a::serializeIntelCtl2CsvProfile(prof);
    keys << QStringLiteral("bclk_mhz") << QStringLiteral("pcie_mhz");
    vals << QString::number(prof.bclkMhz, 'f', 2) << QString::number(prof.pcieMhz, 'f', 2);
    applyProfileSummaryToTable(QStringLiteral("HEDT / Z790 CSV .pro (16 rows)"), csv.size(), QStringLiteral("Saved"), keys, vals);
    setBanner(QStringLiteral("Saved HEDT/Z790 CSV profile (%1 bytes) to %2.")
                  .arg(static_cast<qulonglong>(csv.size()))
                  .arg(path),
              false, 0);
    return true;
}

bool R9D07IntelCtlPanel::loadProfileFromPath(const QString &directPath, bool forceApplyLive) {
    QString path = directPath.isEmpty() && profilePathEdit_ ? profilePathEdit_->text().trimmed() : directPath;
    if (path.isEmpty() && !d07DialogsSuppressed(suppressDialogs_)) {
        path = QFileDialog::getOpenFileName(
            this,
            QStringLiteral("Load Intel Controls Profile"),
            QString(),
            QStringLiteral("Profile Files (*.pro *.json);;All Files (*)"));
    }
    if (path.isEmpty()) {
        setBanner(QStringLiteral("Profile load cancelled: no source path provided."), true, -EINVAL);
        return false;
    }
    if (profilePathEdit_) profilePathEdit_->setText(path);

    const bool applyLive = forceApplyLive || (profileApplyLiveCheck_ && profileApplyLiveCheck_->isChecked());
    if (applyLive) {
        if (!confirmWrite(QStringLiteral("Confirm Live Profile Load"),
                          QStringLiteral("Load profile '%1' and apply all ratios/voltages/OCTVB to live hardware?")
                              .arg(path))) {
            return false;
        }
        if (!requireIntelLiveBus(QStringLiteral("Live profile load"))) {
            return false;
        }
    }

    const ProfileFormat fmt = static_cast<ProfileFormat>(
        profileFormatCombo_ && profileFormatCombo_->currentIndex() >= 0
            ? profileFormatCombo_->currentIndex()
            : 0);

    QtFileProfileStore store;
    const std::string pathUtf8 = path.toStdString();
    std::vector<std::uint8_t> raw;
    const int readRc = store.readBytes(pathUtf8, raw);
    if (readRc != 0) {
        setBanner(QStringLiteral("Profile read failed: %1").arg(formatErrno(readRc)), true, readRc);
        return false;
    }

    QStringList keys;
    QStringList vals;

    if (fmt == ProfileFormat::PortableJson) {
        const QByteArray ba = raw.empty()
                                  ? QByteArray()
                                  : QByteArray(reinterpret_cast<const char *>(raw.data()),
                                               static_cast<int>(raw.size()));
        QJsonParseError parseErr;
        const QJsonDocument doc = QJsonDocument::fromJson(ba, &parseErr);
        if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
            setBanner(QStringLiteral("Invalid JSON profile: %1").arg(parseErr.errorString()), true, -EINVAL);
            return false;
        }
        const QJsonObject obj = doc.object();
        if (profCpuBclkEdit_ && obj.contains(QStringLiteral("cpu_bclk_mhz"))) {
            profCpuBclkEdit_->setText(obj.value(QStringLiteral("cpu_bclk_mhz")).toString());
        }
        if (profSocBclkEdit_ && obj.contains(QStringLiteral("soc_bclk_mhz"))) {
            profSocBclkEdit_->setText(obj.value(QStringLiteral("soc_bclk_mhz")).toString());
        }
        if (profPcieBclkEdit_ && obj.contains(QStringLiteral("pcie_bclk_mhz"))) {
            profPcieBclkEdit_->setText(obj.value(QStringLiteral("pcie_bclk_mhz")).toString());
        }
        if (profCoreRatiosEdit_ && obj.contains(QStringLiteral("core_ratios"))) {
            profCoreRatiosEdit_->setText(obj.value(QStringLiteral("core_ratios")).toString());
        }
        if (profNguSpin_ && obj.contains(QStringLiteral("ngu_ratio"))) {
            profNguSpin_->setValue(obj.value(QStringLiteral("ngu_ratio")).toInt());
        }
        if (profGtSpin_ && obj.contains(QStringLiteral("gt_ratio"))) {
            profGtSpin_->setValue(obj.value(QStringLiteral("gt_ratio")).toInt());
        }
        if (profMemssSpin_ && obj.contains(QStringLiteral("memss_ratio"))) {
            profMemssSpin_->setValue(obj.value(QStringLiteral("memss_ratio")).toInt());
        }
        if (profNpuSpin_ && obj.contains(QStringLiteral("npu_ratio"))) {
            profNpuSpin_->setValue(obj.value(QStringLiteral("npu_ratio")).toInt());
        }
        keys << QStringLiteral("schema") << QStringLiteral("core_ratios") << QStringLiteral("ngu/gt/memss/npu");
        vals << obj.value(QStringLiteral("schema")).toString()
             << obj.value(QStringLiteral("core_ratios")).toString()
             << QStringLiteral("%1 / %2 / %3 / %4")
                    .arg(profNguSpin_ ? profNguSpin_->value() : 0)
                    .arg(profGtSpin_ ? profGtSpin_->value() : 0)
                    .arg(profMemssSpin_ ? profMemssSpin_->value() : 0)
                    .arg(profNpuSpin_ ? profNpuSpin_->value() : 0);
        applyProfileSummaryToTable(QStringLiteral("D07 Portable JSON"), raw.size(),
                                   QStringLiteral("Loaded offline"), keys, vals);
        setBanner(QStringLiteral("Loaded JSON profile from %1.").arg(path), false, 0);
        return true;
    }

    if (fmt == ProfileFormat::NvlBinaryPro) {
        IntelCtl6BinaryProfile loaded;
        if (applyLive) {
            IntelCtl6Controller ctl6(topo_, mchbarBase_);
            IntelCtl6Deps deps;
            deps.bus = ctx_.transports.lowLevel.get();
            deps.profileStore = &store;
            deps.clkgen = clkgen_.get();
            const S04aStatus st = ctl6.onLoadProfile(deps, pathUtf8, loaded, executionMode_);
            if (st.error != 0) {
                setBanner(QStringLiteral("NVL live profile load failed (%1): %2")
                              .arg(formatErrno(st.error))
                              .arg(QString::fromUtf8(st.dialogBody.c_str())),
                          true, st.error);
                return false;
            }
        } else {
            const ProfileDecodeResult dec =
                core::r84_s04a::deserializeIntelCtl6Profile(raw, loaded, executionMode_);
            if (dec.error != 0) {
                setBanner(QStringLiteral("NVL .pro decode rejected (%1, Q18 guard): %2")
                              .arg(formatErrno(dec.error))
                              .arg(QString::fromUtf8(dec.dialogBody.c_str())),
                          true, dec.error);
                return false;
            }
        }
        if (profCpuBclkEdit_) profCpuBclkEdit_->setText(QString::number(static_cast<double>(loaded.cpuBclkMhz), 'f', 2));
        if (profSocBclkEdit_) profSocBclkEdit_->setText(QString::number(static_cast<double>(loaded.socBclkMhz), 'f', 2));
        if (profPcieBclkEdit_) profPcieBclkEdit_->setText(QString::number(static_cast<double>(loaded.pcieBclkMhz), 'f', 2));
        if (profNguSpin_) profNguSpin_->setValue(loaded.nguRatio);
        if (profGtSpin_) profGtSpin_->setValue(loaded.gtRatio);
        if (profMemssSpin_) profMemssSpin_->setValue(loaded.memssRatio);
        if (profNpuSpin_) profNpuSpin_->setValue(loaded.npuRatio);

        keys << QStringLiteral("cpu_bclk_mhz") << QStringLiteral("ngu_ratio")
             << QStringLiteral("gt/memss/npu") << QStringLiteral("core0_ratio");
        vals << QString::number(static_cast<double>(loaded.cpuBclkMhz), 'f', 2)
             << QString::number(loaded.nguRatio)
             << QStringLiteral("%1 / %2 / %3").arg(loaded.gtRatio).arg(loaded.memssRatio).arg(loaded.npuRatio)
             << QString::number(loaded.perCoreRatios[0]);
        applyProfileSummaryToTable(QStringLiteral("NVL Binary .pro (0x18f2)"), raw.size(),
                                   applyLive ? QStringLiteral("Loaded & Applied Live") : QStringLiteral("Loaded Offline"),
                                   keys, vals);
        setBanner(applyLive
                      ? QStringLiteral("NVL binary profile loaded and applied to hardware.")
                      : QStringLiteral("NVL binary profile decoded offline (6386 bytes, 0 HW writes)."),
                  false, 0);
        return true;
    }

    if (fmt == ProfileFormat::GnrBinaryPro) {
        IntelCtl5BinaryProfile loaded;
        if (applyLive) {
            IntelCtl5Controller ctl5(topo_, mchbarBase_);
            const S04aStatus st = ctl5.onLoadProfile(*ctx_.transports.lowLevel, store, pathUtf8, loaded, executionMode_);
            if (st.error != 0) {
                setBanner(QStringLiteral("GNR-SP live profile load failed (%1): %2")
                              .arg(formatErrno(st.error))
                              .arg(QString::fromUtf8(st.dialogBody.c_str())),
                          true, st.error);
                return false;
            }
        } else {
            const ProfileDecodeResult dec =
                core::r84_s04a::deserializeIntelCtl5Profile(raw, loaded, executionMode_);
            if (dec.error != 0) {
                setBanner(QStringLiteral("GNR-SP .pro decode rejected (%1, Q18 guard): %2")
                              .arg(formatErrno(dec.error))
                              .arg(QString::fromUtf8(dec.dialogBody.c_str())),
                          true, dec.error);
                return false;
            }
        }
        if (profCpuBclkEdit_) profCpuBclkEdit_->setText(QString::number(static_cast<double>(loaded.cpuBclkMhz), 'f', 2));
        if (profSocBclkEdit_) profSocBclkEdit_->setText(QString::number(static_cast<double>(loaded.socBclkMhz), 'f', 2));
        keys << QStringLiteral("cpu_bclk_mhz") << QStringLiteral("soc_bclk_mhz") << QStringLiteral("core0_ratio");
        vals << QString::number(static_cast<double>(loaded.cpuBclkMhz), 'f', 2)
             << QString::number(static_cast<double>(loaded.socBclkMhz), 'f', 2)
             << QString::number(loaded.perCoreRatios[0]);
        applyProfileSummaryToTable(QStringLiteral("GNR-SP Binary .pro (0x7aa)"), raw.size(),
                                   applyLive ? QStringLiteral("Loaded & Applied Live") : QStringLiteral("Loaded Offline"),
                                   keys, vals);
        setBanner(applyLive
                      ? QStringLiteral("GNR-SP binary profile loaded and applied to hardware.")
                      : QStringLiteral("GNR-SP binary profile decoded offline (1962 bytes, 0 HW writes)."),
                  false, 0);
        return true;
    }

    if (fmt == ProfileFormat::ArlCsvPro) {
        IntelCtl3CsvProfile loaded;
        if (applyLive) {
            IntelCtl3Controller ctl3(topo_, mchbarBase_);
            const S04aStatus st = ctl3.onLoadProfile(*ctx_.transports.lowLevel, store, pathUtf8, loaded, executionMode_);
            if (st.error != 0) {
                setBanner(QStringLiteral("ARL live profile load failed: %1").arg(formatErrno(st.error)), true, st.error);
                return false;
            }
        } else {
            const std::string csv(raw.begin(), raw.end());
            const int rc = core::r84_s04a::parseIntelCtl3CsvProfile(csv, loaded);
            if (rc != 0) {
                setBanner(QStringLiteral("ARL CSV profile parse failed: %1").arg(formatErrno(rc)), true, rc);
                return false;
            }
        }
        if (profCpuBclkEdit_) profCpuBclkEdit_->setText(QString::number(loaded.base.bclkMhz, 'f', 2));
        if (profMemssSpin_) profMemssSpin_->setValue(loaded.subDomainRatios[2]);
        if (profNguSpin_) profNguSpin_->setValue(loaded.subDomainRatios[3]);
        if (profNpuSpin_) profNpuSpin_->setValue(loaded.subDomainRatios[4]);
        keys << QStringLiteral("bclk_mhz") << QStringLiteral("memss/ngu/npu");
        vals << QString::number(loaded.base.bclkMhz, 'f', 2)
             << QStringLiteral("%1 / %2 / %3")
                    .arg(loaded.subDomainRatios[2])
                    .arg(loaded.subDomainRatios[3])
                    .arg(loaded.subDomainRatios[4]);
        applyProfileSummaryToTable(QStringLiteral("ARL CSV .pro (22 rows)"), raw.size(),
                                   applyLive ? QStringLiteral("Loaded & Applied Live") : QStringLiteral("Loaded Offline"),
                                   keys, vals);
        setBanner(applyLive ? QStringLiteral("ARL CSV profile loaded and applied live.")
                            : QStringLiteral("ARL CSV profile decoded offline (0 HW writes)."),
                  false, 0);
        return true;
    }

    IntelCtl2CsvProfile loaded;
    if (applyLive) {
        IntelCtl2Controller ctl2(topo_);
        const S04aStatus st = ctl2.onLoadProfile(*ctx_.transports.lowLevel, store, pathUtf8, loaded);
        if (st.error != 0) {
            setBanner(QStringLiteral("HEDT CSV live profile load failed: %1").arg(formatErrno(st.error)), true, st.error);
            return false;
        }
    } else {
        const std::string csv(raw.begin(), raw.end());
        const int rc = core::r84_s04a::parseIntelCtl2CsvProfile(csv, loaded);
        if (rc != 0) {
            setBanner(QStringLiteral("HEDT CSV profile parse failed: %1").arg(formatErrno(rc)), true, rc);
            return false;
        }
    }
    if (profCpuBclkEdit_) profCpuBclkEdit_->setText(QString::number(loaded.bclkMhz, 'f', 2));
    if (profPcieBclkEdit_) profPcieBclkEdit_->setText(QString::number(loaded.pcieMhz, 'f', 2));
    keys << QStringLiteral("bclk_mhz") << QStringLiteral("pcie_mhz");
    vals << QString::number(loaded.bclkMhz, 'f', 2) << QString::number(loaded.pcieMhz, 'f', 2);
    applyProfileSummaryToTable(QStringLiteral("HEDT / Z790 CSV .pro (16 rows)"), raw.size(),
                               applyLive ? QStringLiteral("Loaded & Applied Live") : QStringLiteral("Loaded Offline"),
                               keys, vals);
    setBanner(applyLive ? QStringLiteral("HEDT/Z790 CSV profile loaded and applied live.")
                        : QStringLiteral("HEDT/Z790 CSV profile decoded offline (0 HW writes)."),
              false, 0);
    return true;
}

// ============================================================================
// Subcommand #13: w790-w890-z790 (W790, W890, Z790 & 117-Item Catalog)
// ============================================================================

bool R9D07IntelCtlPanel::encodeW790Rail() {
    const unsigned railIdx = w790RailCombo_ && w790RailCombo_->currentIndex() >= 0
                                 ? static_cast<unsigned>(w790RailCombo_->currentIndex())
                                 : 0u;
    const QString mvTxt = w790MvEdit_ ? w790MvEdit_->text().trimmed() : QString();
    const core::W790EcEncodeResult enc =
        core::encodeW790BoardEcRail(railIdx, mvTxt.toStdString(), intelGapsMode());

    if (gapsTable_) {
        gapsTable_->setRowCount(0);
        appendRow4(gapsTable_, QStringLiteral("w790_ec_rail_%1").arg(railIdx),
                   w790RailCombo_ ? w790RailCombo_->currentText() : QString(),
                   QStringLiteral("wire=0x%1 (decoded=%2 mV)")
                       .arg(enc.wireByte, 2, 16, QLatin1Char('0'))
                       .arg(enc.decodedBackMv),
                   enc.polarityFlipHazard ? QStringLiteral("POLARITY FLIP HAZARD")
                                          : QStringLiteral("addr=0x%1 cmd=0x%2 base=%3 mV")
                                                .arg(enc.smbusAddr, 2, 16, QLatin1Char('0'))
                                                .arg(enc.command, 2, 16, QLatin1Char('0'))
                                                .arg(enc.baseMv));
    }
    if (enc.error != 0) {
        setBanner(QStringLiteral("W790 EC encode rejected (%1)%2.")
                      .arg(formatErrno(enc.error))
                      .arg(enc.polarityFlipHazard ? QStringLiteral(" [polarity flip hazard]") : QString()),
                  true, enc.error);
        return false;
    }
    setBanner(QStringLiteral("W790 EC rail %1 encoded: %2 mV -> 0x%3 (decoded %4 mV).")
                  .arg(railIdx)
                  .arg(enc.parsedMv)
                  .arg(enc.wireByte, 2, 16, QLatin1Char('0'))
                  .arg(enc.decodedBackMv),
              false, 0);
    return true;
}

bool R9D07IntelCtlPanel::refreshW790Live() {
    if (!requireIntelLiveBus(QStringLiteral("W790 refresh"), false)) {
        return false;
    }
    core::R8SmbusI2cTransport *smbus = activeBoardSmbus();
    if (!ctx_.transports.ec || !smbus) {
        setBanner(QStringLiteral("W790 refresh unavailable: requires live EC + SMBus transport."), true, -ENODEV);
        return false;
    }
    const core::W790RefreshResult res =
        core::executeW790Refresh(*ctx_.transports.ec, *smbus, intelGapsMode());
    if (gapsTable_) {
        gapsTable_->setRowCount(0);
        for (std::size_t i = 0u; i < res.labels.size(); ++i) {
            appendRow4(gapsTable_,
                       QString::fromUtf8(res.labels[i].control.c_str()),
                       QString::fromUtf8(res.labels[i].name.c_str()),
                       QString::fromUtf8(res.labels[i].display.c_str()),
                       res.labels[i].available
                           ? QStringLiteral("W790 live readback")
                           : QStringLiteral("Not populated (optional 0xc4 NACK)"));
        }
    }
    if (res.error != 0) {
        setBanner(QStringLiteral("W790 refresh failed: %1").arg(formatErrno(res.error)), true, res.error);
        return false;
    }
    const QString mcNote = res.mcVccdPresent
                               ? QStringLiteral("MC_VCCD present")
                               : QStringLiteral("MC_VCCD N/A (0xc4 absent)");
    setBanner(QStringLiteral("W790 refresh completed (%1 labels read; %2).")
                  .arg(static_cast<int>(res.labelsUpdated))
                  .arg(mcNote),
              false, 0);
    return true;
}

bool R9D07IntelCtlPanel::applyW790FirstLive() {
    const unsigned railIdx = w790RailCombo_ && w790RailCombo_->currentIndex() >= 0
                                 ? static_cast<unsigned>(w790RailCombo_->currentIndex())
                                 : 0u;
    const QString mvTxt = w790MvEdit_ ? w790MvEdit_->text().trimmed() : QString();
    if (!confirmWrite(QStringLiteral("Confirm W790 EC/VRM Apply"),
                      QStringLiteral("Apply W790 rail %1 = %2 mV via live EC/SMBus?").arg(railIdx).arg(mvTxt))) {
        return false;
    }
    if (!requireIntelLiveBus(QStringLiteral("W790 apply"), false)) {
        return false;
    }
    core::R8SmbusI2cTransport *smbus = activeBoardSmbus();
    if (!ctx_.transports.ec || !smbus) {
        setBanner(QStringLiteral("W790 apply unavailable: requires live EC + SMBus transport."), true, -ENODEV);
        return false;
    }
    core::W790FirstApplyEdits edits;
    if (railIdx == 0u) edits.lineEdit_6 = mvTxt.toStdString();
    else if (railIdx == 1u) edits.lineEdit_7 = mvTxt.toStdString();
    else edits.lineEdit_8 = mvTxt.toStdString();

    const core::W790FirstApplyResult res =
        core::executeW790FirstApply(*ctx_.transports.ec, *smbus, w790State_, edits, intelGapsMode());
    if (gapsTable_) {
        gapsTable_->setRowCount(0);
        for (std::size_t i = 0u; i < res.wireLog.size(); ++i) {
            appendRow4(gapsTable_,
                       QStringLiteral("wire_%1").arg(static_cast<int>(i)),
                       QStringLiteral("W790 First Apply"),
                       QString::fromUtf8(res.wireLog[i].c_str()),
                       res.ecGateLeaked ? QStringLiteral("EC gate leaked") : QStringLiteral("EC gate clean"));
        }
    }
    if (res.error != 0) {
        setBanner(QStringLiteral("W790 apply failed: %1").arg(formatErrno(res.error)), true, res.error);
        return false;
    }
    setBanner(QStringLiteral("W790 First Apply succeeded (%1 committed).")
                  .arg(static_cast<int>(res.committedControls.size())),
              false, 0);
    return true;
}

bool R9D07IntelCtlPanel::encodeW890Rail() {
    const unsigned railIdx = w890RailCombo_ && w890RailCombo_->currentIndex() >= 0
                                 ? static_cast<unsigned>(w890RailCombo_->currentIndex())
                                 : 0u;
    const QString mvTxt = w890MvEdit_ ? w890MvEdit_->text().trimmed() : QString();
    const core::W890EcEncodeResult enc =
        core::encodeW890BoardEcRail(railIdx, mvTxt.toStdString(), intelGapsMode());

    if (gapsTable_) {
        gapsTable_->setRowCount(0);
        appendRow4(gapsTable_, QStringLiteral("w890_ec_rail_%1").arg(railIdx),
                   w890RailCombo_ ? w890RailCombo_->currentText() : QString(),
                   QStringLiteral("wire=0x%1 (clamped=%2 mV, decoded=%3 mV)")
                       .arg(enc.wireByte, 2, 16, QLatin1Char('0'))
                       .arg(enc.clampedMv)
                       .arg(enc.decodedBackMv),
                   enc.wrapHazard ? QStringLiteral("WRAP HAZARD")
                                  : QStringLiteral("addr=0x%1 cmd=0x%2")
                                        .arg(enc.smbusAddr, 2, 16, QLatin1Char('0'))
                                        .arg(enc.command, 2, 16, QLatin1Char('0')));
    }
    if (enc.error != 0) {
        setBanner(QStringLiteral("W890 EC encode failed: %1").arg(formatErrno(enc.error)), true, enc.error);
        return false;
    }
    setBanner(QStringLiteral("W890 EC rail %1 encoded: %2 mV -> 0x%3 (decoded %4 mV).")
                  .arg(railIdx)
                  .arg(enc.clampedMv)
                  .arg(enc.wireByte, 2, 16, QLatin1Char('0'))
                  .arg(enc.decodedBackMv),
              false, 0);
    return true;
}

bool R9D07IntelCtlPanel::auditW890HiddenClocks() {
    const core::W890HiddenClockState st = core::queryW890HiddenClockControls();
    std::size_t busOps = 999u;
    const int rc = core::executeW890HiddenClockButtonNoOp(
        ctx_.transports.lowLevel.get(), ctx_.transports.ec.get(), activeBoardSmbus(), &busOps);

    if (gapsTable_) {
        gapsTable_->setRowCount(0);
        for (std::size_t i = 0u; i < st.controls.size(); ++i) {
            appendRow4(gapsTable_,
                       QString::fromLatin1(st.controls[i].partialId),
                       QString::fromLatin1(st.controls[i].control),
                       st.controls[i].visible ? QStringLiteral("visible") : QStringLiteral("hidden"),
                       QString::fromLatin1(st.controls[i].slotBehavior));
        }
        appendRow4(gapsTable_, QStringLiteral("noop_proof"), QStringLiteral("pushButton_3"),
                   QStringLiteral("busOps=%1").arg(static_cast<qulonglong>(busOps)),
                   QStringLiteral("Verified 0 bus operations"));
    }
    setBanner(QStringLiteral("W890 hidden clock audit: 3 hidden controls, pushButton_3 no-op busOps=%1 (rc=%2).")
                  .arg(static_cast<qulonglong>(busOps))
                  .arg(rc),
              rc != 0, rc);
    return rc == 0;
}

bool R9D07IntelCtlPanel::refreshW890Live() {
    if (!requireIntelLiveBus(QStringLiteral("W890 refresh"), false)) {
        return false;
    }
    core::R8SmbusI2cTransport *smbus = activeBoardSmbus();
    if (!ctx_.transports.ec || !smbus) {
        setBanner(QStringLiteral("W890 refresh unavailable: requires live EC + SMBus transport."), true, -ENODEV);
        return false;
    }
    const bool probeB4 = w890ProbeB4Check_ && w890ProbeB4Check_->isChecked();
    const core::W890RefreshResult res =
        core::executeW890Refresh(*ctx_.transports.ec, *smbus, probeB4, intelGapsMode());
    if (gapsTable_) {
        gapsTable_->setRowCount(0);
        for (std::size_t i = 0u; i < res.labels.size(); ++i) {
            appendRow4(gapsTable_,
                       QString::fromUtf8(res.labels[i].control.c_str()),
                       QString::fromUtf8(res.labels[i].name.c_str()),
                       QString::fromUtf8(res.labels[i].display.c_str()),
                       QStringLiteral("W890 live readback"));
        }
    }
    if (res.error != 0) {
        setBanner(QStringLiteral("W890 refresh failed: %1").arg(formatErrno(res.error)), true, res.error);
        return false;
    }
    setBanner(QStringLiteral("W890 refresh completed (%1 labels, clockReads=%2).")
                  .arg(static_cast<int>(res.labelsUpdated))
                  .arg(static_cast<qulonglong>(res.clockReadsIssued)),
              false, 0);
    return true;
}

bool R9D07IntelCtlPanel::applyW890PrimaryLive() {
    const unsigned railIdx = w890RailCombo_ && w890RailCombo_->currentIndex() >= 0
                                 ? static_cast<unsigned>(w890RailCombo_->currentIndex())
                                 : 0u;
    const QString mvTxt = w890MvEdit_ ? w890MvEdit_->text().trimmed() : QString();
    if (!confirmWrite(QStringLiteral("Confirm W890 Primary Apply"),
                      QStringLiteral("Apply W890 EC rail %1 = %2 mV via live EC/SMBus?").arg(railIdx).arg(mvTxt))) {
        return false;
    }
    if (!requireIntelLiveBus(QStringLiteral("W890 apply"), false)) {
        return false;
    }
    core::R8SmbusI2cTransport *smbus = activeBoardSmbus();
    if (!ctx_.transports.ec || !smbus) {
        setBanner(QStringLiteral("W890 apply unavailable: requires live EC + SMBus transport."), true, -ENODEV);
        return false;
    }
    core::W890PrimaryApplyEdits edits;
    switch (railIdx) {
    case 0u: edits.lineEdit_6 = mvTxt.toStdString(); break;
    case 1u: edits.lineEdit_7 = mvTxt.toStdString(); break;
    case 2u: edits.lineEdit_8 = mvTxt.toStdString(); break;
    case 3u: edits.lineEdit_10 = mvTxt.toStdString(); break;
    default: edits.lineEdit_11 = mvTxt.toStdString(); break;
    }
    const bool probeB4 = w890ProbeB4Check_ && w890ProbeB4Check_->isChecked();
    const core::W890PrimaryApplyResult res =
        core::executeW890PrimaryApply(*ctx_.transports.ec, *smbus, w890State_, edits, probeB4, intelGapsMode());
    if (gapsTable_) {
        gapsTable_->setRowCount(0);
        for (std::size_t i = 0u; i < res.wireLog.size(); ++i) {
            appendRow4(gapsTable_,
                       QStringLiteral("w890_wire_%1").arg(static_cast<int>(i)),
                       QStringLiteral("W890 Primary Apply"),
                       QString::fromUtf8(res.wireLog[i].c_str()),
                       res.ecGateLeaked ? QStringLiteral("EC gate leaked") : QStringLiteral("EC gate clean"));
        }
    }
    if (res.error != 0) {
        setBanner(QStringLiteral("W890 primary apply failed: %1").arg(formatErrno(res.error)), true, res.error);
        return false;
    }
    setBanner(QStringLiteral("W890 primary apply succeeded (%1 committed).")
                  .arg(static_cast<int>(res.committedControls.size())),
              false, 0);
    return true;
}

bool R9D07IntelCtlPanel::applyW890DisOcpLive() {
    if (!confirmWrite(QStringLiteral("Confirm W890 Disable OCP"),
                      QStringLiteral("Execute W890 VCore controller (0xA0) DisOCP sequence?"))) {
        return false;
    }
    if (!requireIntelLiveBus(QStringLiteral("W890 DisOCP"), false)) {
        return false;
    }
    core::R8SmbusI2cTransport *smbus = activeBoardSmbus();
    if (!ctx_.transports.ec || !smbus) {
        setBanner(QStringLiteral("W890 DisOCP unavailable: requires live EC + SMBus transport."), true, -ENODEV);
        return false;
    }
    const core::W890DisOcpResult res =
        core::executeW890DisOcp(*ctx_.transports.ec, *smbus, intelGapsMode(), true);
    if (gapsTable_) {
        gapsTable_->setRowCount(0);
        for (std::size_t i = 0u; i < res.steps.size(); ++i) {
            appendRow4(gapsTable_,
                       QString::fromUtf8(res.steps[i].phase.c_str()),
                       QString::fromUtf8(res.steps[i].op.c_str()),
                       QStringLiteral("addr=0x%1 cmd=0x%2 val=0x%3")
                           .arg(res.steps[i].address, 2, 16, QLatin1Char('0'))
                           .arg(res.steps[i].command, 2, 16, QLatin1Char('0'))
                           .arg(res.steps[i].value, 4, 16, QLatin1Char('0')),
                       QStringLiteral("p0_46=%1 p1_46=%2")
                           .arg(res.page0Reg46Written ? 1 : 0)
                           .arg(res.page1Reg46Written ? 1 : 0));
        }
    }
    if (res.error != 0) {
        setBanner(QStringLiteral("W890 DisOCP failed: %1").arg(formatErrno(res.error)), true, res.error);
        return false;
    }
    setBanner(QStringLiteral("W890 DisOCP completed (%1 steps, page0=%2, page1=%3).")
                  .arg(static_cast<int>(res.steps.size()))
                  .arg(res.page0Reg46Written ? 1 : 0)
                  .arg(res.page1Reg46Written ? 1 : 0),
              false, 0);
    return true;
}

bool R9D07IntelCtlPanel::readZ790TimingsLive() {
    if (!requireIntelLiveBus(QStringLiteral("Z790 timings read"))) {
        return false;
    }
    core::Z790TimingsAdlConfig cfg;
    cfg.isAdl = (generation_ != Generation::ArrowLakeCtl3);
    cfg.isArl = (generation_ == Generation::ArrowLakeCtl3);
    cfg.isDdr5 = z790IsDdr5Check_ && z790IsDdr5Check_->isChecked();

    const core::Z790TimingsAdlResult res =
        core::executeZ790TimingsAdl(*ctx_.transports.lowLevel, cfg, intelGapsMode());
    if (res.error != 0) {
        if (res.error == -ENODEV) {
            setBanner(QStringLiteral("Z790 timings_adl refused: unsupported Intel generation or host bridge (%1).")
                          .arg(formatErrno(res.error)),
                      true, res.error);
        } else {
            setBanner(QStringLiteral("Z790 timings_adl read failed: %1").arg(formatErrno(res.error)), true, res.error);
        }
        return false;
    }
    const auto &specs = core::z790TimingsAdlRows();
    if (gapsTable_) {
        gapsTable_->setRowCount(0);
        const std::size_t n = std::min(specs.size(), res.values.size());
        for (std::size_t i = 0u; i < n; ++i) {
            appendRow4(gapsTable_,
                       QStringLiteral("row_%1").arg(static_cast<int>(specs[i].rowIndex)),
                       QString::fromLatin1(specs[i].label),
                       QString::number(static_cast<qulonglong>(res.values[i])),
                       QStringLiteral("sec=%1 off=0x%2 [%3:%4]")
                           .arg(specs[i].section)
                           .arg(specs[i].bank0Offset, 0, 16)
                           .arg(specs[i].bitHi)
                           .arg(specs[i].bitLo));
        }
    }
    setBanner(QStringLiteral("Z790 timings_adl read: %1 rows (MCHBAR=%2, bank=%3, reads=%4).")
                  .arg(static_cast<int>(res.values.size()))
                  .arg(formatHex64(res.mchbar, 8))
                  .arg(res.selectedBank)
                  .arg(static_cast<qulonglong>(res.totalMmioReads)),
              false, 0);
    return true;
}

bool R9D07IntelCtlPanel::auditZ790Boundary() {
    const core::Z790AdlTimingsDeadNamesProof dead = core::z790AdlTimingsDeadNamesProof();
    const core::Z790AdlTimingsWindowsBoundary win = core::z790AdlTimingsWindowsBoundary();
    if (gapsTable_) {
        gapsTable_->setRowCount(0);
        appendRow4(gapsTable_, QStringLiteral("adl_timings.dead_names"),
                   QStringLiteral("Stored vs Descriptor Count"),
                   QStringLiteral("%1 / %2 (reads=%3)")
                       .arg(static_cast<qulonglong>(dead.storedNameCount))
                       .arg(static_cast<qulonglong>(dead.descriptorCount))
                       .arg(static_cast<qulonglong>(dead.elfReadReferences)),
                   dead.namesVectorIsWriteOnlyDead ? QStringLiteral("Write-only dead vector (omits 33,34,35)")
                                                   : QStringLiteral("Active"));
        appendRow4(gapsTable_, QStringLiteral("adl_timings.windows_boundary"),
                   QString::fromUtf8(win.edition.c_str()),
                   QStringLiteral("peVerified=%1 toolExe=%2")
                       .arg(win.windowsPeFormatterVerified ? 1 : 0)
                       .arg(win.toolExePresent ? 1 : 0),
                   QString::fromUtf8(win.archivedEvidenceSources.c_str()));
    }
    setBanner(QStringLiteral("Z790 adl_timings audit: 41/44 write-only dead names; Windows PE boundary documented."),
              false, 0);
    return true;
}

bool R9D07IntelCtlPanel::applyZ790Domain2Live() {
    const unsigned idx = z790Domain2Combo_ && z790Domain2Combo_->currentIndex() >= 0
                             ? static_cast<unsigned>(z790Domain2Combo_->currentIndex())
                             : 0u;
    const QString label = z790Domain2Combo_ ? z790Domain2Combo_->currentText() : QStringLiteral("0");
    const QString valTxt = z790Domain2ValEdit_ ? z790Domain2ValEdit_->text().trimmed() : QString();
    const QString auxTxt = z790Domain2AuxEdit_ ? z790Domain2AuxEdit_->text().trimmed() : QString();

    if (!confirmWrite(QStringLiteral("Confirm Z790 domain_2 Write"),
                      QStringLiteral("Write Z790 intel_ctl domain_2 '%1' = '%2'?").arg(label).arg(valTxt))) {
        return false;
    }
    if (!requireIntelLiveBus(QStringLiteral("Z790 domain_2 write"))) {
        return false;
    }
    core::Z790IntelCtlPlatformState plat;
    plat.physCores = topo_.physicalCores;
    plat.pCores = topo_.pCoreCount;
    plat.eCores = topo_.eCoreCount;
    plat.logicalCores = topo_.logicalCores;

    core::Z790IntelCtlDomain2Request req;
    req.domain2Index = idx;
    req.valueText = valTxt.toStdString();
    req.auxCoreEditText = auxTxt.toStdString();

    const core::Z790IntelCtlDomain2Result res =
        core::executeZ790IntelCtlDomain2(*ctx_.transports.lowLevel, plat, req, intelGapsMode());
    if (gapsTable_) {
        gapsTable_->setRowCount(0);
        appendRow4(gapsTable_, QStringLiteral("z790_domain2_%1").arg(idx),
                   QString::fromUtf8(res.settingName.c_str()),
                   formatErrno(res.error),
                   formatOpsLog(res.opsLog));
    }
    if (res.error != 0) {
        setBanner(QStringLiteral("Z790 domain_2 write failed: %1").arg(formatErrno(res.error)), true, res.error);
        return false;
    }
    setBanner(QStringLiteral("Z790 domain_2 '%1' applied (%2).")
                  .arg(QString::fromUtf8(res.settingName.c_str()))
                  .arg(formatOpsLog(res.opsLog)),
              false, 0);
    return true;
}

bool R9D07IntelCtlPanel::showIntelPartialCatalog() {
    const auto &catalog = core::r8IntelPartialCatalog();
    if (gapsTable_) {
        gapsTable_->setRowCount(0);
        for (std::size_t i = 0u; i < catalog.size(); ++i) {
            appendRow4(gapsTable_,
                       QString::fromLatin1(catalog[i].id),
                       QStringLiteral("%1 / %2")
                           .arg(QString::fromLatin1(catalog[i].platform))
                           .arg(QString::fromLatin1(catalog[i].group)),
                       catalog[i].windowsPeVerified ? QStringLiteral("PE Verified") : QStringLiteral("Linux ELF"),
                       QString::fromLatin1(catalog[i].provenance));
        }
    }
    setBanner(QStringLiteral("Displayed %1 Intel R7/R8 partial catalog items (W790/W890/Z790).")
                  .arg(static_cast<int>(catalog.size())),
              false, 0);
    return true;
}

// ============================================================================
// Offline Capture JSON Decode & Snapshot Export
// ============================================================================

bool R9D07IntelCtlPanel::loadOfflineCaptureFromFile(const QString &directPath) {
    QString path = directPath;
    if (path.isEmpty()) {
        if (d07DialogsSuppressed(suppressDialogs_)) {
            setBanner(QStringLiteral("No capture JSON path provided while dialogs are suppressed."), true, -EINVAL);
            return false;
        }
        path = QFileDialog::getOpenFileName(
            this,
            QStringLiteral("Open Offline Board/Intel Capture JSON"),
            QString(),
            QStringLiteral("JSON Captures (*.json);;All Files (*)"));
        if (path.isEmpty()) return false;
    }
    QString content;
    QString err;
    if (!r9ReadBoundedUtf8File(path, content, kMaxProfileReadBytes, &err)) {
        setBanner(QStringLiteral("Failed to read capture file: %1").arg(err), true, -EIO);
        return false;
    }
    return loadOfflineCaptureJson(content);
}

bool R9D07IntelCtlPanel::loadOfflineCaptureJson(const QString &jsonText) {
    lastCaptureResult_ = core::decodeBoardPanelCapture(jsonText.toStdString());
    if (lastCaptureResult_.error != 0) {
        setBanner(QStringLiteral("Offline capture decode failed (%1): %2")
                      .arg(formatErrno(lastCaptureResult_.error))
                      .arg(QString::fromUtf8(lastCaptureResult_.detail.c_str())),
                  true, lastCaptureResult_.error);
        return false;
    }
    if (gapsTable_) {
        gapsTable_->setRowCount(0);
        appendRow4(gapsTable_, QStringLiteral("capture.meta"),
                   QStringLiteral("%1 / %2")
                       .arg(QString::fromUtf8(lastCaptureResult_.board.c_str()))
                       .arg(QString::fromUtf8(lastCaptureResult_.panel.c_str())),
                   QString::fromUtf8(lastCaptureResult_.action.c_str()),
                   QString::fromUtf8(lastCaptureResult_.detail.c_str()));
        for (std::size_t i = 0u; i < lastCaptureResult_.fields.size(); ++i) {
            const auto &f = lastCaptureResult_.fields[i];
            appendRow4(gapsTable_,
                       QString::fromUtf8(f.control.c_str()),
                       QString::fromUtf8(f.label.c_str()),
                       QString::fromUtf8(f.display.c_str()),
                       QStringLiteral("raw=%1").arg(QString::fromUtf8(f.raw.c_str())));
        }
    }
    if (mainTabs_) mainTabs_->setCurrentIndex(5);
    setBanner(QStringLiteral("Decoded offline capture: %1 / %2 (%3 fields).")
                  .arg(QString::fromUtf8(lastCaptureResult_.board.c_str()))
                  .arg(QString::fromUtf8(lastCaptureResult_.action.c_str()))
                  .arg(static_cast<int>(lastCaptureResult_.fields.size())),
              false, 0);
    return true;
}

QJsonObject R9D07IntelCtlPanel::buildStateSnapshotJson() const {
    QJsonObject obj;
    obj.insert(QStringLiteral("feature_id"), QStringLiteral("r9.d07.intel_ctl"));
    obj.insert(QStringLiteral("gui_object_name"), objectName());
    obj.insert(QStringLiteral("cli_command"), QStringLiteral("r9-intel-ctl"));
    obj.insert(QStringLiteral("generation"), genCombo_ ? genCombo_->currentText() : QString());
    obj.insert(QStringLiteral("execution_mode"),
               executionMode_ == R84S04aMode::SafeHardwareWrite
                   ? QStringLiteral("safe")
                   : QStringLiteral("replay"));
    obj.insert(QStringLiteral("mchbar"), formatHex64(mchbarBase_, 8));
    obj.insert(QStringLiteral("has_live_bus"), static_cast<bool>(ctx_.transports.lowLevel));
    obj.insert(QStringLiteral("last_error"), lastError_);
    obj.insert(QStringLiteral("status"), statusText());
    obj.insert(QStringLiteral("active_table_json"), r9ExportTableToJson(activeExportTable()));
    return obj;
}

bool R9D07IntelCtlPanel::exportCurrentViewJson(const QString &directPath) {
    const QString content = QString::fromUtf8(
        QJsonDocument(buildStateSnapshotJson()).toJson(QJsonDocument::Indented));
    QString err;
    if (!r9SaveTextFileOrPrompt(this,
                                QStringLiteral("Export D07 Snapshot JSON"),
                                QStringLiteral("JSON Files (*.json);;All Files (*)"),
                                content,
                                directPath,
                                suppressDialogs_,
                                &err)) {
        setBanner(QStringLiteral("JSON export failed: %1").arg(err), true, -EIO);
        return false;
    }
    setBanner(QStringLiteral("Exported D07 snapshot JSON."), false, 0);
    return true;
}

bool R9D07IntelCtlPanel::exportCurrentViewCsv(const QString &directPath) {
    const QString content = r9ExportTableToCsv(activeExportTable());
    QString err;
    if (!r9SaveTextFileOrPrompt(this,
                                QStringLiteral("Export D07 Table CSV"),
                                QStringLiteral("CSV Files (*.csv);;All Files (*)"),
                                content,
                                directPath,
                                suppressDialogs_,
                                &err)) {
        setBanner(QStringLiteral("CSV export failed: %1").arg(err), true, -EIO);
        return false;
    }
    setBanner(QStringLiteral("Exported D07 table CSV."), false, 0);
    return true;
}

} } // namespace octool::gui
