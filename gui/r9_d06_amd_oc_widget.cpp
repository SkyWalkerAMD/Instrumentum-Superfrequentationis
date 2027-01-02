// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d06_amd_oc_widget.h"

#include "core/board_panel.h"

#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFrame>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QStringList>
#include <QTabWidget>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QVBoxLayout>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <set>
#include <utility>

namespace octool { namespace gui {

namespace {

// ============================================================================
// Pure Qt 5.12-Safe Helpers (Strict Qt 5.12 API subset only)
// ============================================================================

QStringList splitNonEmpty(const QString &text, QChar sep) {
    const QStringList raw = text.split(sep);
    QStringList out;
    out.reserve(raw.size());
    for (int i = 0; i < raw.size(); ++i) {
        const QString item = raw.at(i).trimmed();
        if (!item.isEmpty()) {
            out.push_back(item);
        }
    }
    return out;
}

QString formatHex(std::uint64_t val, int widthDigits) {
    return QStringLiteral("0x%1").arg(static_cast<qulonglong>(val), widthDigits, 16, QLatin1Char('0'));
}

bool parseHexU64Strict(const QString &text, std::uint64_t &out, std::uint64_t maxVal) {
    out = 0;
    QString t = text.trimmed();
    if (t.isEmpty() || t.at(0) == QLatin1Char('-') || t.at(0) == QLatin1Char('+')) return false;
    if (t.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)) {
        t = t.mid(2);
    }
    if (t.isEmpty() || t.at(0) == QLatin1Char('-') || t.at(0) == QLatin1Char('+')) return false;
    bool ok = false;
    const qulonglong v = t.toULongLong(&ok, 16);
    if (!ok || static_cast<std::uint64_t>(v) > maxVal) return false;
    out = static_cast<std::uint64_t>(v);
    return true;
}

bool parseHexBytesStrict(const QString &text, std::vector<std::uint8_t> &out) {
    out.clear();
    QString compact;
    compact.reserve(text.size());
    for (int i = 0; i < text.size(); ++i) {
        const QChar ch = text.at(i);
        if (!ch.isSpace()) {
            compact.append(ch);
        }
    }
    if (compact.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)) {
        compact = compact.mid(2);
    }
    if (compact.isEmpty() || (compact.size() % 2) != 0) return false;

    auto nibble = [](QChar c) -> int {
        const std::uint16_t u = static_cast<std::uint16_t>(c.unicode());
        if (u >= '0' && u <= '9') return static_cast<int>(u - '0');
        if (u >= 'a' && u <= 'f') return static_cast<int>(u - 'a' + 10);
        if (u >= 'A' && u <= 'F') return static_cast<int>(u - 'A' + 10);
        return -1;
    };

    out.reserve(static_cast<std::size_t>(compact.size() / 2));
    for (int i = 0; i < compact.size(); i += 2) {
        const int hi = nibble(compact.at(i));
        const int lo = nibble(compact.at(i + 1));
        if (hi < 0 || lo < 0) {
            out.clear();
            return false;
        }
        out.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
    }
    return true;
}

bool parseDoubleList(const QString &text, std::vector<double> &out) {
    out.clear();
    const QStringList parts = splitNonEmpty(text, QLatin1Char(','));
    if (parts.isEmpty()) return false;
    out.reserve(static_cast<std::size_t>(parts.size()));
    for (int i = 0; i < parts.size(); ++i) {
        bool ok = false;
        const double v = parts.at(i).toDouble(&ok);
        if (!ok || !std::isfinite(v)) {
            out.clear();
            return false;
        }
        out.push_back(v);
    }
    return true;
}

bool parseFloatList(const QString &text, std::vector<float> &out) {
    std::vector<double> doubles;
    if (!parseDoubleList(text, doubles)) {
        out.clear();
        return false;
    }
    out.clear();
    out.reserve(doubles.size());
    for (std::size_t i = 0; i < doubles.size(); ++i) {
        out.push_back(static_cast<float>(doubles[i]));
    }
    return true;
}

QTableWidget *makeReadOnlyTable(const QStringList &headers,
                                const QString &objName,
                                QWidget *parent) {
    auto *table = new QTableWidget(0, headers.size(), parent);
    table->setObjectName(objName);
    table->setHorizontalHeaderLabels(headers);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->verticalHeader()->setVisible(false);
    table->horizontalHeader()->setStretchLastSection(true);
    return table;
}

void setTableRow(QTableWidget *table, int row, const QStringList &cells) {
    if (!table) return;
    if (row >= table->rowCount()) {
        table->setRowCount(row + 1);
    }
    const int cols = std::min(table->columnCount(), cells.size());
    for (int c = 0; c < cols; ++c) {
        table->setItem(row, c, new QTableWidgetItem(cells.at(c)));
    }
}

QWidget *wrapInScrollArea(QWidget *content, QWidget *parent) {
    auto *area = new QScrollArea(parent);
    area->setWidgetResizable(true);
    area->setFrameShape(QFrame::NoFrame);
    area->setWidget(content);
    return area;
}

struct PerfBiasChoice {
    core::PerfBiasPreset preset;
    const char *label;
};

const PerfBiasChoice kPerfBiasChoices[16] = {
    {core::PerfBiasPreset::Defaults,            "Defaults"},
    {core::PerfBiasPreset::Aida,                "AIDA (R8)"},
    {core::PerfBiasPreset::CinebenchGentle,     "Cinebench Gentle"},
    {core::PerfBiasPreset::CinebenchAggressive, "Cinebench Aggressive"},
    {core::PerfBiasPreset::GeekBench3,          "GeekBench3"},
    {core::PerfBiasPreset::FinalFantasy14,      "Final Fantasy 14"},
    {core::PerfBiasPreset::Wukong,              "Wukong"},
    {core::PerfBiasPreset::Cyberpunk,           "Cyberpunk"},
    {core::PerfBiasPreset::GpuPi,               "GPU Pi"},
    {core::PerfBiasPreset::YCruncher25B4Dimm,   "Y Cruncher 2.5B 4-Dimm"},
    {core::PerfBiasPreset::YCruncher25B8Dimm,   "Y Cruncher 2.5B 8-Dimm"},
    {core::PerfBiasPreset::SevenZip4Dimm,       "7 Zip 4-Dimm"},
    {core::PerfBiasPreset::SevenZip8Dimm,       "7 Zip 8-Dimm (R8)"},
    {core::PerfBiasPreset::ThreeDMarkCpu,       "3DMark CPU"},
    {core::PerfBiasPreset::YCruncher1B8Dimm,    "Y Cruncher 1B 8-Dimm"},
    {core::PerfBiasPreset::YCruncher1B4Dimm,    "Y Cruncher 1B 4-Dimm"}
};

struct AmdVfButtonChoice {
    core::AmdVfButton button;
    const char *label;
};

const AmdVfButtonChoice kAmdVfButtons[13] = {
    {core::AmdVfButton::GetMaxFreq,         "Get Max Freq"},
    {core::AmdVfButton::GetVolt,            "Get Volt"},
    {core::AmdVfButton::GetScaling,         "Get Scaling"},
    {core::AmdVfButton::GetSp,              "Get SP"},
    {core::AmdVfButton::GetBoostCurve,      "Get Boost Curve"},
    {core::AmdVfButton::LoopBoostCurve,     "Loop Boost Curve"},
    {core::AmdVfButton::GetAllRoundPerf,    "Get All Round Perf"},
    {core::AmdVfButton::GetVfBeforeStretch, "Get VF just b4 Stretch"},
    {core::AmdVfButton::GetVf,              "Get VF"},
    {core::AmdVfButton::GetBoth,            "Get Both"},
    {core::AmdVfButton::SaveCsv,            "Save CSV"},
    {core::AmdVfButton::LoopFocusCores,     "Loop Focus Cores"},
    {core::AmdVfButton::TraceVf,            "Trace VF"}
};

struct Tr5EditMeta {
    const char *control;
    const char *label;
};

const Tr5EditMeta kTr5FirstFields[12] = {
    {"lineEdit",    "Vcore0 (mV)"},
    {"lineEdit_2",  "VSOC (mV)"},
    {"lineEdit_3",  "VDDIO (mV)"},
    {"lineEdit_5",  "Vcore1 (mV)"},
    {"lineEdit_7",  "MC Volt (mV)"},
    {"lineEdit_4",  "1.8VPLL (mV)"},
    {"lineEdit_12", "C1V0 (mV)"},
    {"lineEdit_17", "TMC (mV)"},
    {"lineEdit_20", "Core0 Offset (mV)"},
    {"lineEdit_21", "Soc Offset (mV)"},
    {"lineEdit_22", "Misc Offset (mV)"},
    {"lineEdit_23", "Core1 Offset (mV)"}
};

const Tr5EditMeta kTr5SecondFields[8] = {
    {"lineEdit_8",  "VCore0 LL (1..8)"},
    {"lineEdit_9",  "VSOC LL (1..8)"},
    {"lineEdit_10", "VCore OCP (A)"},
    {"lineEdit_11", "VSOC OCP (A)"},
    {"lineEdit_13", "VCore1 LL (1..8)"},
    {"lineEdit_14", "VCore1 OCP (A)"},
    {"lineEdit_15", "VDDIO LL (1..8)"},
    {"lineEdit_18", "VDDIO OCP (A)"}
};

// ============================================================================
// Live R8LowLevelBus-backed wrapper around shared core::R8LiveAmdSmuTransport
// Performs ZERO hardware I/O in constructor; returns -ENODEV if bus is null.
// ============================================================================

class GuiLiveBusAmdSmuAdapter final : public core::R8AmdSmuTransport {
public:
    GuiLiveBusAmdSmuAdapter(std::shared_ptr<core::R8LowLevelBus> bus,
                            const core::R8AmdPlatformContext *ctx,
                            core::R84S03Mode mode,
                            std::size_t flushWords = 4096u)
        : bus_(std::move(bus)), ctx_(ctx), mode_(mode), flushWords_(flushWords) {
        if (bus_) {
            inner_.reset(new core::R8LiveAmdSmuTransport(
                *bus_, ctx_ ? *ctx_ : core::R8AmdPlatformContext(), mode_, flushWords_));
        }
    }

    void syncContext(const core::R8AmdPlatformContext &ctx,
                     core::R84S03Mode mode,
                     std::size_t flushWords) {
        mode_ = mode;
        if (flushWords > 0u && flushWords != flushWords_) {
            flushWords_ = flushWords;
            if (bus_) {
                inner_.reset(new core::R8LiveAmdSmuTransport(*bus_, ctx, mode_, flushWords_));
                return;
            }
        }
        if (inner_) {
            inner_->setPlatformContext(ctx);
            inner_->setMode(mode);
        }
    }

    core::R8AmdSmuReply biosSmuCmd(std::uint8_t cmd, std::uint64_t arg) override {
        if (!inner_) { core::R8AmdSmuReply r; r.transportError = -ENODEV; return r; }
        syncFromPtr();
        return inner_->biosSmuCmd(cmd, arg);
    }

    core::R8AmdSmuReply mp1SmuCmd(std::uint8_t cmd, std::uint32_t arg) override {
        if (!inner_) { core::R8AmdSmuReply r; r.transportError = -ENODEV; return r; }
        syncFromPtr();
        return inner_->mp1SmuCmd(cmd, arg);
    }

    core::R8AmdSmuReply testSmcCmd(std::uint32_t arg, std::uint32_t cmd, bool flag) override {
        if (!inner_) { core::R8AmdSmuReply r; r.transportError = -ENODEV; return r; }
        syncFromPtr();
        return inner_->testSmcCmd(arg, cmd, flag);
    }

    int setOcMode(bool enable) override {
        if (!inner_) return -ENODEV;
        syncFromPtr();
        return inner_->setOcMode(enable);
    }

    int setOcVidMv(int mv) override {
        if (!inner_) return -ENODEV;
        syncFromPtr();
        return inner_->setOcVidMv(mv);
    }

    int setAllCoreFreqMhz(int mhz) override {
        if (!inner_) return -ENODEV;
        syncFromPtr();
        return inner_->setAllCoreFreqMhz(mhz);
    }

    int setPerCcxFreqMhz(int ccx, int mhz) override {
        if (!inner_) return -ENODEV;
        syncFromPtr();
        return inner_->setPerCcxFreqMhz(ccx, mhz);
    }

    int setPerCoreFreqMhz(int ccd, int ccx, int core, int mhz) override {
        if (!inner_) return -ENODEV;
        syncFromPtr();
        return inner_->setPerCoreFreqMhz(ccd, ccx, core, mhz);
    }

    int setPboFmaxOffset(std::uint32_t offsetMhz) override {
        if (!inner_) return -ENODEV;
        syncFromPtr();
        return inner_->setPboFmaxOffset(offsetMhz);
    }

    int setCurveOptAllCore(int value) override {
        if (!inner_) return -ENODEV;
        syncFromPtr();
        return inner_->setCurveOptAllCore(value);
    }

    int setCurveOptPerCore(int ccd, int core, int value) override {
        if (!inner_) return -ENODEV;
        syncFromPtr();
        return inner_->setCurveOptPerCore(ccd, core, value);
    }

    int toggleDynamicMem(bool enable) override {
        if (!inner_) return -ENODEV;
        syncFromPtr();
        return inner_->toggleDynamicMem(enable);
    }

    int flushCacheX3d() override {
        if (!inner_) return -ENODEV;
        syncFromPtr();
        return inner_->flushCacheX3d();
    }

private:
    void syncFromPtr() {
        if (inner_ && ctx_) {
            inner_->setPlatformContext(*ctx_);
            inner_->setMode(mode_);
        }
    }

    std::shared_ptr<core::R8LowLevelBus> bus_;
    const core::R8AmdPlatformContext *ctx_;
    core::R84S03Mode mode_;
    std::size_t flushWords_;
    std::unique_ptr<core::R8LiveAmdSmuTransport> inner_;
};

std::string trimStdAscii(const std::string &s) {
    std::size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b])) != 0) ++b;
    std::size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1u])) != 0) --e;
    return s.substr(b, e - b);
}

bool parseUInt64Decimal(const std::string &text, std::uint64_t &out, std::uint64_t maxVal) {
    out = 0;
    const std::string t = trimStdAscii(text);
    if (t.empty() || t[0] == '-' || t[0] == '+') return false;
    for (std::size_t i = 0; i < t.size(); ++i) {
        if (std::isdigit(static_cast<unsigned char>(t[i])) == 0) return false;
    }
    errno = 0;
    char *endPtr = nullptr;
    const unsigned long long v = std::strtoull(t.c_str(), &endPtr, 10);
    if (errno == ERANGE || !endPtr || *endPtr != '\0' ||
        static_cast<std::uint64_t>(v) > maxVal) {
        return false;
    }
    out = static_cast<std::uint64_t>(v);
    return true;
}

bool parseIntDecimal(const std::string &text, int &out) {
    out = 0;
    const std::string t = trimStdAscii(text);
    if (t.empty()) return false;
    std::size_t start = (t[0] == '-' || t[0] == '+') ? 1u : 0u;
    if (start >= t.size()) return false;
    for (std::size_t i = start; i < t.size(); ++i) {
        if (std::isdigit(static_cast<unsigned char>(t[i])) == 0) return false;
    }
    errno = 0;
    char *endPtr = nullptr;
    const long long v = std::strtoll(t.c_str(), &endPtr, 10);
    if (errno == ERANGE || !endPtr || *endPtr != '\0' ||
        v < -1000000LL || v > 1000000LL) {
        return false;
    }
    out = static_cast<int>(v);
    return true;
}

bool parseLinuxCpuList(const std::string &text, std::set<unsigned> &cpusOut) {
    cpusOut.clear();
    const std::string t = trimStdAscii(text);
    if (t.empty()) return false;
    std::size_t pos = 0;
    while (pos <= t.size()) {
        const std::size_t comma = t.find(',', pos);
        const std::string tok = trimStdAscii(
            (comma == std::string::npos) ? t.substr(pos) : t.substr(pos, comma - pos));
        if (tok.empty()) return false;
        const std::size_t dash = tok.find('-');
        if (dash == std::string::npos) {
            std::uint64_t id = 0;
            if (!parseUInt64Decimal(tok, id, 4095u)) return false;
            cpusOut.insert(static_cast<unsigned>(id));
        } else {
            std::uint64_t lo = 0, hi = 0;
            if (!parseUInt64Decimal(tok.substr(0u, dash), lo, 4095u) ||
                !parseUInt64Decimal(tok.substr(dash + 1u), hi, 4095u) ||
                lo > hi) {
                return false;
            }
            for (std::uint64_t id = lo; id <= hi; ++id) {
                cpusOut.insert(static_cast<unsigned>(id));
            }
        }
        if (comma == std::string::npos) break;
        pos = comma + 1u;
    }
    return !cpusOut.empty();
}

bool readLinuxIntFile(const std::string &path, int &valOut) {
    valOut = 0;
    std::ifstream ifs(path.c_str());
    if (!ifs) return false;
    std::string line;
    if (!std::getline(ifs, line)) return false;
    return parseIntDecimal(line, valOut);
}

bool readLinuxCpuTopology(const std::string &sysCpuRoot,
                          unsigned &logicalCpusOut,
                          unsigned &physicalCoresOut) {
    logicalCpusOut = 0u;
    physicalCoresOut = 0u;
    std::ifstream onlineIfs((sysCpuRoot + "/online").c_str());
    if (!onlineIfs) return false;
    std::string onlineLine;
    if (!std::getline(onlineIfs, onlineLine)) return false;

    std::set<unsigned> onlineCpus;
    if (!parseLinuxCpuList(onlineLine, onlineCpus)) return false;
    logicalCpusOut = static_cast<unsigned>(onlineCpus.size());

    std::set<std::pair<int, std::pair<int, int> > > uniqueCores;
    for (std::set<unsigned>::const_iterator it = onlineCpus.begin();
         it != onlineCpus.end(); ++it) {
        const std::string topoBase =
            sysCpuRoot + "/cpu" + std::to_string(*it) + "/topology/";
        int pkgId = 0;
        int coreId = 0;
        if (readLinuxIntFile(topoBase + "physical_package_id", pkgId) &&
            readLinuxIntFile(topoBase + "core_id", coreId)) {
            int dieId = 0;
            (void)readLinuxIntFile(topoBase + "die_id", dieId);
            uniqueCores.insert(std::make_pair(pkgId, std::make_pair(dieId, coreId)));
        }
    }
    physicalCoresOut = uniqueCores.empty()
        ? logicalCpusOut
        : static_cast<unsigned>(uniqueCores.size());
    return true;
}

// Resolves FCH SMBus transport for TR5 fallback (tr5_mb):
// - Prefers existing `bundle.amdFchSmb`, then lazily discovers AMD FCH SMBus via
//   `core::ensureAmdFchSmb(bundle)`.
// - NEVER falls back to live Intel PCH SMBus (`0xefa0`, `bundle.mbSmbConcrete != nullptr`)
//   on an AMD host!
// - Falls back to `bundle.mbSmb` / `bundle.ecSmbus` ONLY on mock or non-AMD hosts.
core::R8SmbusI2cTransport *resolveTr5FchSmb(core::R9LiveTransportBundle &bundle,
                                           bool isAmdCtx,
                                           int *errOut = nullptr) {
    if (errOut) *errOut = 0;
    if (bundle.amdFchSmb) {
        return bundle.amdFchSmb.get();
    }
    int fchErr = 0;
    if (core::ensureAmdFchSmb(bundle, &fchErr) && bundle.amdFchSmb) {
        return bundle.amdFchSmb.get();
    }
    bool isAmdPciHost = false;
    if (bundle.lowLevel) {
        std::uint32_t hostPciId = 0u;
        if (bundle.lowLevel->pciRead(0u, 0u, 0u, 0x00u, 4, hostPciId) == 0 &&
            (hostPciId & 0xffffu) == 0x1022u) {
            isAmdPciHost = true;
        }
    }
    if ((isAmdPciHost || isAmdCtx) && bundle.mbSmbConcrete) {
        if (errOut) *errOut = (fchErr != 0) ? fchErr : -ENODEV;
        return nullptr;
    }
    if (bundle.mbSmb) {
        return bundle.mbSmb.get();
    }
    if (bundle.ecSmbus) {
        return bundle.ecSmbus.get();
    }
    if (errOut) *errOut = (fchErr != 0) ? fchErr : -ENODEV;
    return nullptr;
}

const char *graniteClassLabel(core::GranitePmWordClass cls) {
    switch (cls) {
    case core::GranitePmWordClass::CalibratedFirmwareUnit:
        return "unit_anchored_static_ref";
    case core::GranitePmWordClass::TracedUncalibratedRaw:
        return "traced_uncalibrated_raw";
    case core::GranitePmWordClass::UnlabelledRawWord:
        return "unlabelled_raw_word";
    }
    return "unlabelled_raw_word";
}

bool isZen5PlatformContext(const core::R8AmdPlatformContext &ctx) {
    if (ctx.isGranite || ctx.isShimada || ctx.isGpt || ctx.isStrixHalo) {
        return true;
    }
    if (ctx.isRaphael || ctx.isPhoenix) {
        return false;
    }
    return ctx.familyType == 0x1Au;
}

bool requireAmdLiveHost(const core::R9LiveTransportBundle &transports,
                        const QString &opLabel,
                        QString &errorMsgOut) {
    errorMsgOut.clear();
    std::string cpuVendor;
    const int rc = core::r9RequireAmdLiveHost(transports, &cpuVendor);
    if (rc != 0) {
        const QString vendorText =
            QString::fromStdString(cpuVendor.empty() ? std::string("unknown") : cpuVendor);
        errorMsgOut = QStringLiteral("AMD-only %1 refused (-ENODEV) on non-AMD host (%2).")
                          .arg(opLabel, vendorText);
        return false;
    }
    return true;
}

} // namespace

// ============================================================================
// Construction, Destruction & Shared Lifecycle
// ============================================================================

R9D06AmdOcPanel::R9D06AmdOcPanel(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      stretchDetector_(core::R84S03Mode::SafeHardwareWrite) {
    setObjectName(QStringLiteral("r9D06AmdOcPanel"));
    setWindowTitle(QStringLiteral("AMD OC Suite (D06 / r9-amd-oc)"));

    // Preserve explicit Granite honesty invariants even before any audit is loaded.
    lastGraniteAudit_.sameBootVerified = false;
    lastGraniteAudit_.mp5CommitVerified = false;
    lastGraniteAudit_.physicalCoreBindingVerified = false;
    lastGraniteAudit_.physicalUnitVerified = false;
    lastGraniteAudit_.runtimeWriteEnabled = false;
    lastGraniteAudit_.openBoundaries = core::r8GraniteXUnknownBoundaries();
    lastGraniteAuditJson_ = QString::fromStdString(core::granitePmRawAuditJson(lastGraniteAudit_));

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(8, 8, 8, 8);
    root->setSpacing(6);

    // Global toolbar (no hardware I/O triggered here)
    auto *toolbar = new QHBoxLayout();
    toolbar->addWidget(new QLabel(QStringLiteral("Mode:"), this));
    modeCombo_ = new QComboBox(this);
    modeCombo_->setObjectName(QStringLiteral("r9D06ModeCombo"));
    modeCombo_->addItem(QStringLiteral("SafeHardwareWrite (Live Default)"), 0);
    modeCombo_->addItem(QStringLiteral("FaithfulElfReplay (Offline Audit)"), 1);
    toolbar->addWidget(modeCombo_);

    toolbar->addWidget(new QLabel(QStringLiteral("CPU:"), this));
    cpuSpin_ = new QSpinBox(this);
    cpuSpin_->setObjectName(QStringLiteral("r9D06CpuSpin"));
    cpuSpin_->setRange(0, 511);
    cpuSpin_->setValue(static_cast<int>(ctx_.initialCpu));
    toolbar->addWidget(cpuSpin_);

    loadCaptureBtn_ = new QPushButton(QStringLiteral("Load Capture JSON..."), this);
    loadCaptureBtn_->setObjectName(QStringLiteral("r9D06LoadCaptureBtn"));
    toolbar->addWidget(loadCaptureBtn_);

    exportStateBtn_ = new QPushButton(QStringLiteral("Export State JSON..."), this);
    exportStateBtn_->setObjectName(QStringLiteral("r9D06ExportStateBtn"));
    toolbar->addWidget(exportStateBtn_);

    toolbar->addStretch(1);

    transportBadge_ = new QLabel(this);
    transportBadge_->setObjectName(QStringLiteral("r9D06TransportBadge"));
    transportBadge_->setFrameShape(QFrame::StyledPanel);
    transportBadge_->setMargin(4);
    toolbar->addWidget(transportBadge_);
    root->addLayout(toolbar);

    // 11-tab workbench matching ALL 11 `r9-amd-oc` subcommands in catalog order
    tabs_ = new QTabWidget(this);
    tabs_->setObjectName(QStringLiteral("r9D06Tabs"));
    tabs_->addTab(buildDetectTab(), QStringLiteral("1. detect"));
    tabs_->addTab(buildStrixPmTab(), QStringLiteral("2. strix-pm"));
    tabs_->addTab(buildCpuFunctionsTab(), QStringLiteral("3. cpufunctions"));
    tabs_->addTab(buildPercoreCppcTab(), QStringLiteral("4. percore-cppc"));
    tabs_->addTab(buildClkStretchTab(), QStringLiteral("5. clkstretch"));
    tabs_->addTab(buildSlipTab(), QStringLiteral("6. slip"));
    tabs_->addTab(buildByCoreTab(), QStringLiteral("7. bycore"));
    tabs_->addTab(buildXfrSimTab(), QStringLiteral("8. xfr-sim"));
    tabs_->addTab(buildAmdVfTab(), QStringLiteral("9. amdvf"));
    tabs_->addTab(buildGraniteAuditTab(), QStringLiteral("10. granite-audit"));
    tabs_->addTab(buildTr5FallbackTab(), QStringLiteral("11. tr5-fallback"));
    root->addWidget(tabs_, 1);

    statusBanner_ = r9MakeStatusBanner(
        this,
        QStringLiteral("r9D06StatusBanner"),
        QStringLiteral("Ready (zero hardware I/O on startup; all writes explicitly confirmed)."));
    r9SetStatusBanner(statusBanner_, statusBanner_->text(), false);
    root->addWidget(statusBanner_);

    connect(modeCombo_,
            static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this,
            &R9D06AmdOcPanel::onModeChanged);
    connect(loadCaptureBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::onLoadCaptureClicked);
    connect(exportStateBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::onExportStateClicked);

    syncPlatformContextToUi();
    updateTransportBadge();
    updateAmdVfDispatchInfo();
    updateGraniteHonestyUi();
    populateGraniteAuditTable();
    updateClkStretchUi();
}

R9D06AmdOcPanel::~R9D06AmdOcPanel() {
    stretchDetector_.stop();
    core::closeXfrSim(xfrState_, core::R84S03Mode::SafeHardwareWrite, nullptr);
    core::shutdownAmdVfWorkers(amdVfPool_, core::R84S03Mode::SafeHardwareWrite);
}

void R9D06AmdOcPanel::closeEvent(QCloseEvent *event) {
    stretchDetector_.stop();
    core::closeXfrSim(xfrState_, core::R84S03Mode::SafeHardwareWrite, nullptr);
    core::shutdownAmdVfWorkers(amdVfPool_, core::R84S03Mode::SafeHardwareWrite);
    QWidget::closeEvent(event);
}

void R9D06AmdOcPanel::setSuppressDialogs(bool suppress) {
    ctx_.suppressDialogs = suppress;
}

void R9D06AmdOcPanel::setDefaultConfirmWhenSuppressed(bool allow) {
    defaultConfirmWhenSuppressed_ = allow;
}

void R9D06AmdOcPanel::setConfirmHook(R9ConfirmHook hook) {
    confirmHook_ = std::move(hook);
}

void R9D06AmdOcPanel::setSmuTransport(std::shared_ptr<core::R8AmdSmuTransport> smu) {
    injectedSmu_ = std::move(smu);
    updateTransportBadge();
}

void R9D06AmdOcPanel::setExecutionMode(core::R84S03Mode mode) {
    if (modeCombo_) {
        modeCombo_->setCurrentIndex(mode == core::R84S03Mode::FaithfulElfReplay ? 1 : 0);
    }
}

void R9D06AmdOcPanel::setLinuxSysCpuRoot(const QString &path) {
    hasLinuxSysCpuRootOverride_ = true;
    linuxSysCpuRootOverride_ = path.toStdString();
}

core::R84S03Mode R9D06AmdOcPanel::executionMode() const {
    if (modeCombo_ && modeCombo_->currentIndex() == 1) {
        return core::R84S03Mode::FaithfulElfReplay;
    }
    return core::R84S03Mode::SafeHardwareWrite;
}

core::R8AmdExecMode R9D06AmdOcPanel::gapsExecMode() const {
    return (executionMode() == core::R84S03Mode::FaithfulElfReplay)
               ? core::R8AmdExecMode::FaithfulElfReplay
               : core::R8AmdExecMode::SafeHardwareWrite;
}

QString R9D06AmdOcPanel::statusText() const {
    return statusBanner_ ? statusBanner_->text() : QString();
}

core::R8AmdSmuTransport &R9D06AmdOcPanel::activeSmu() {
    if (injectedSmu_) return *injectedSmu_;
    const std::size_t flushWords = cfFlushX3dWordsSpin_
        ? static_cast<std::size_t>(cfFlushX3dWordsSpin_->value())
        : 4096u;
    if (!busSmu_) {
        busSmu_.reset(new GuiLiveBusAmdSmuAdapter(
            ctx_.transports.lowLevel, &platformCtx_, executionMode(), flushWords));
    } else {
        static_cast<GuiLiveBusAmdSmuAdapter *>(busSmu_.get())->syncContext(
            platformCtx_, executionMode(), flushWords);
    }
    return *busSmu_;
}

bool R9D06AmdOcPanel::confirmWrite(const QString &title, const QString &details) {
    const bool ok = r9ConfirmHardwareWrite(
        this, title, details, ctx_.suppressDialogs, defaultConfirmWhenSuppressed_, confirmHook_);
    if (!ok) {
        setStatus(QStringLiteral("Hardware write cancelled: %1").arg(title), -ECANCELED);
    }
    return ok;
}

void R9D06AmdOcPanel::setStatus(const QString &text, int err) {
    lastError_ = err;
    r9SetStatusBanner(statusBanner_, text, err != 0);
}

void R9D06AmdOcPanel::updateTransportBadge() {
    if (!transportBadge_) return;
    const QString busStr = ctx_.transports.hasLowLevel() ? QStringLiteral("Bus:Live") : QStringLiteral("Bus:Offline");
    const QString ecStr = ctx_.hasEc() ? QStringLiteral("EC:OK") : QStringLiteral("EC:--");
    const QString smbStr = (ctx_.hasMbSmb() || ctx_.hasEcSmbus() || static_cast<bool>(ctx_.transports.amdFchSmb))
                               ? QStringLiteral("SMB:OK") : QStringLiteral("SMB:--");
    const QString smuStr = injectedSmu_ ? QStringLiteral("SMU:Injected")
                         : (ctx_.transports.hasLowLevel() ? QStringLiteral("SMU:SMN") : QStringLiteral("SMU:--"));
    transportBadge_->setText(QStringLiteral("%1 | %2 | %3 | %4").arg(busStr, ecStr, smbStr, smuStr));
}

void R9D06AmdOcPanel::onModeChanged(int index) {
    (void)index;
    const core::R84S03Mode mode = executionMode();
    stretchDetector_ = core::ClkStretchDetector(mode);
    updateClkStretchUi();
    setStatus(mode == core::R84S03Mode::SafeHardwareWrite
                  ? QStringLiteral("Execution mode set to SafeHardwareWrite.")
                  : QStringLiteral("Execution mode set to FaithfulElfReplay (offline quirk witness mode)."),
              0);
}

// ============================================================================
// Tab 0: detect (detectAmdPlatformContext + MainWindow S03 8-slot audit)
// ============================================================================

QWidget *R9D06AmdOcPanel::buildDetectTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("r9D06TabDetect"));
    auto *layout = new QVBoxLayout(page);

    auto *btnRow = new QHBoxLayout();
    detectProbeBtn_ = new QPushButton(QStringLiteral("Probe PCI 00:00.0 Live (Read-Only)"), page);
    detectProbeBtn_->setObjectName(QStringLiteral("r9D06DetectProbeBtn"));
    detectAuditBtn_ = new QPushButton(QStringLiteral("Audit 8 MainWindow S03 Launch Slots"), page);
    detectAuditBtn_->setObjectName(QStringLiteral("r9D06DetectAuditBtn"));
    btnRow->addWidget(detectProbeBtn_);
    btnRow->addWidget(detectAuditBtn_);
    btnRow->addStretch(1);
    layout->addLayout(btnRow);

    auto *ctxBox = new QGroupBox(QStringLiteral("AMD Platform Context (Live Probe or Offline Override)"), page);
    auto *ctxGrid = new QGridLayout(ctxBox);
    detectIsAmdCheck_ = new QCheckBox(QStringLiteral("isAmd"), ctxBox);
    detectIsStrixCheck_ = new QCheckBox(QStringLiteral("isStrixHalo (1022:1507)"), ctxBox);
    detectIsGptCheck_ = new QCheckBox(QStringLiteral("isGpt (1022:1122/1507)"), ctxBox);
    detectIsShimadaCheck_ = new QCheckBox(QStringLiteral("isShimada"), ctxBox);
    detectIsGraniteCheck_ = new QCheckBox(QStringLiteral("isGranite"), ctxBox);
    detectIsPhoenixCheck_ = new QCheckBox(QStringLiteral("isPhoenix (1022:14b5)"), ctxBox);
    detectIsRaphaelCheck_ = new QCheckBox(QStringLiteral("isRaphael (1022:14d8)"), ctxBox);
    detectIsTr5Check_ = new QCheckBox(QStringLiteral("isTr5 (1022:14a4)"), ctxBox);

    detectIsAmdCheck_->setObjectName(QStringLiteral("r9D06DetectIsAmdCheck"));
    detectIsStrixCheck_->setObjectName(QStringLiteral("r9D06DetectIsStrixCheck"));
    detectIsGptCheck_->setObjectName(QStringLiteral("r9D06DetectIsGptCheck"));
    detectIsShimadaCheck_->setObjectName(QStringLiteral("r9D06DetectIsShimadaCheck"));
    detectIsGraniteCheck_->setObjectName(QStringLiteral("r9D06DetectIsGraniteCheck"));
    detectIsPhoenixCheck_->setObjectName(QStringLiteral("r9D06DetectIsPhoenixCheck"));
    detectIsRaphaelCheck_->setObjectName(QStringLiteral("r9D06DetectIsRaphaelCheck"));
    detectIsTr5Check_->setObjectName(QStringLiteral("r9D06DetectIsTr5Check"));

    ctxGrid->addWidget(detectIsAmdCheck_, 0, 0);
    ctxGrid->addWidget(detectIsStrixCheck_, 0, 1);
    ctxGrid->addWidget(detectIsGptCheck_, 0, 2);
    ctxGrid->addWidget(detectIsShimadaCheck_, 0, 3);
    ctxGrid->addWidget(detectIsGraniteCheck_, 1, 0);
    ctxGrid->addWidget(detectIsPhoenixCheck_, 1, 1);
    ctxGrid->addWidget(detectIsRaphaelCheck_, 1, 2);
    ctxGrid->addWidget(detectIsTr5Check_, 1, 3);

    detectLogicalCpusSpin_ = new QSpinBox(ctxBox);
    detectLogicalCpusSpin_->setObjectName(QStringLiteral("r9D06DetectLogicalCpusSpin"));
    detectLogicalCpusSpin_->setRange(1, 512);
    detectLogicalCpusSpin_->setValue(16);

    detectPhysicalCoresSpin_ = new QSpinBox(ctxBox);
    detectPhysicalCoresSpin_->setObjectName(QStringLiteral("r9D06DetectPhysicalCoresSpin"));
    detectPhysicalCoresSpin_->setRange(1, 256);
    detectPhysicalCoresSpin_->setValue(8);

    detectCcxCountSpin_ = new QSpinBox(ctxBox);
    detectCcxCountSpin_->setObjectName(QStringLiteral("r9D06DetectCcxCountSpin"));
    detectCcxCountSpin_->setRange(0, 16);
    detectCcxCountSpin_->setValue(2);

    detectBrandEdit_ = new QLineEdit(ctxBox);
    detectBrandEdit_->setObjectName(QStringLiteral("r9D06DetectBrandEdit"));
    detectBrandEdit_->setPlaceholderText(QStringLiteral("CPU Brand SKU (e.g. Ryzen 9 7950X)"));

    ctxGrid->addWidget(new QLabel(QStringLiteral("Logical CPUs:"), ctxBox), 2, 0);
    ctxGrid->addWidget(detectLogicalCpusSpin_, 2, 1);
    ctxGrid->addWidget(new QLabel(QStringLiteral("Physical Cores:"), ctxBox), 2, 2);
    ctxGrid->addWidget(detectPhysicalCoresSpin_, 2, 3);
    ctxGrid->addWidget(new QLabel(QStringLiteral("CCX Count:"), ctxBox), 3, 0);
    ctxGrid->addWidget(detectCcxCountSpin_, 3, 1);
    ctxGrid->addWidget(new QLabel(QStringLiteral("Brand SKU:"), ctxBox), 3, 2);
    ctxGrid->addWidget(detectBrandEdit_, 3, 3);
    layout->addWidget(ctxBox);

    QStringList headers;
    headers << QStringLiteral("Action / Key")
            << QStringLiteral("Target Panel")
            << QStringLiteral("Visible")
            << QStringLiteral("Launched")
            << QStringLiteral("Prealloc Leak")
            << QStringLiteral("Detail");
    detectTable_ = makeReadOnlyTable(headers, QStringLiteral("r9D06DetectTable"), page);
    layout->addWidget(detectTable_, 1);

    connect(detectProbeBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::probePlatformLive);
    connect(detectAuditBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::auditLaunchSlots);
    return page;
}

void R9D06AmdOcPanel::syncPlatformContextFromUi() {
    if (!detectIsAmdCheck_) return;
    platformCtx_.isAmd = detectIsAmdCheck_->isChecked();
    platformCtx_.isStrixHalo = detectIsStrixCheck_->isChecked();
    platformCtx_.isGpt = detectIsGptCheck_->isChecked();
    platformCtx_.isShimada = detectIsShimadaCheck_->isChecked();
    platformCtx_.isGranite = detectIsGraniteCheck_->isChecked();
    platformCtx_.isPhoenix = detectIsPhoenixCheck_->isChecked();
    platformCtx_.isRaphael = detectIsRaphaelCheck_->isChecked();
    platformCtx_.isTr5 = detectIsTr5Check_->isChecked();
    platformCtx_.logicalCpus = static_cast<unsigned>(detectLogicalCpusSpin_->value());
    platformCtx_.physicalCores = static_cast<unsigned>(detectPhysicalCoresSpin_->value());
    platformCtx_.ccxCount = static_cast<unsigned>(detectCcxCountSpin_->value());
    platformCtx_.cpuBrand = detectBrandEdit_->text().trimmed().toStdString();
}

void R9D06AmdOcPanel::syncPlatformContextToUi() {
    if (!detectIsAmdCheck_) return;
    detectIsAmdCheck_->setChecked(platformCtx_.isAmd);
    detectIsStrixCheck_->setChecked(platformCtx_.isStrixHalo);
    detectIsGptCheck_->setChecked(platformCtx_.isGpt);
    detectIsShimadaCheck_->setChecked(platformCtx_.isShimada);
    detectIsGraniteCheck_->setChecked(platformCtx_.isGranite);
    detectIsPhoenixCheck_->setChecked(platformCtx_.isPhoenix);
    detectIsRaphaelCheck_->setChecked(platformCtx_.isRaphael);
    detectIsTr5Check_->setChecked(platformCtx_.isTr5);
    detectLogicalCpusSpin_->setValue(static_cast<int>(platformCtx_.logicalCpus));
    detectPhysicalCoresSpin_->setValue(static_cast<int>(platformCtx_.physicalCores));
    detectCcxCountSpin_->setValue(static_cast<int>(platformCtx_.ccxCount));
    detectBrandEdit_->setText(QString::fromStdString(platformCtx_.cpuBrand));
    const bool isZen5 = isZen5PlatformContext(platformCtx_);
    if (cppcOfflineZen5Check_) cppcOfflineZen5Check_->setChecked(isZen5);
    if (amdVfOfflineZen5Check_) amdVfOfflineZen5Check_->setChecked(isZen5);
    if (cfFlushX3dWordsSpin_) {
        const std::size_t recWords = core::recommendedFlushCacheX3dWords(platformCtx_);
        cfFlushX3dWordsSpin_->setValue(static_cast<int>(recWords));
        if (cfFlushX3dLbl_) {
            const double mib = (static_cast<double>(recWords) * 8.0) / (1024.0 * 1024.0);
            cfFlushX3dLbl_->setText(
                QStringLiteral("X3D Flush: recommended %1 words (%2 MiB, dualX3d=%3)")
                    .arg(static_cast<qulonglong>(recWords))
                    .arg(mib, 0, 'f', 1)
                    .arg(platformCtx_.isDualX3d ? QStringLiteral("true") : QStringLiteral("false")));
        }
    }
}

bool R9D06AmdOcPanel::probePlatformLive() {
    if (!ctx_.transports.hasLowLevel()) {
        setStatus(QStringLiteral("Live PCI detect unavailable: no low-level bus attached."), -ENODEV);
        return false;
    }
    core::R8AmdPlatformContext detected;
    const int rc = core::detectAmdPlatformContext(*ctx_.transports.lowLevel, detected);
    if (rc != 0) {
        setStatus(QStringLiteral("PCI 00:00.0 platform probe failed (errno=%1).").arg(rc), rc);
        return false;
    }
    // Wire Linux /sys/devices/system/cpu topology (1:1 with cli/r9_d06_cmd.cpp detect)
    // when running on live Linux hardware or an explicit test sysfs root override.
    std::string sysCpuRoot;
    if (hasLinuxSysCpuRootOverride_) {
        sysCpuRoot = linuxSysCpuRootOverride_;
    } else {
#ifdef __linux__
        if (ctx_.hasLiveHardware()) {
            sysCpuRoot = "/sys/devices/system/cpu";
        }
#endif
    }
    if (!sysCpuRoot.empty()) {
        unsigned osLogical = 0u;
        unsigned osPhysical = 0u;
        if (readLinuxCpuTopology(sysCpuRoot, osLogical, osPhysical) && osLogical > 0u) {
            detected.logicalCpus = osLogical;
            detected.physicalCores = (osPhysical > 0u) ? osPhysical : osLogical;
            if (detected.isAmd) {
                const bool eightCoreCcx = detected.isGranite || detected.isRaphael || detected.isShimada ||
                                          detected.isStrixHalo || detected.isGpt || detected.isPhoenix ||
                                          detected.familyType >= 0x19u;
                detected.ccxCount = eightCoreCcx
                    ? std::max(1u, (detected.physicalCores + 7u) / 8u)
                    : std::max(1u, (detected.physicalCores + 3u) / 4u);
            } else {
                detected.ccxCount = 0u;
            }
        }
    }
    // Preserve CPUID-detected logicalCpus/physicalCores/ccxCount/cpuBrand/isGranite/isShimada/isDualX3d;
    // only retain user-entered brand text when CPUID brand leaves were unavailable.
    if (detected.cpuBrand.empty() && detectBrandEdit_) {
        detected.cpuBrand = detectBrandEdit_->text().trimmed().toStdString();
    }
    platformCtx_ = detected;
    syncPlatformContextToUi();
    if (byCoreCountSpin_) {
        byCoreCountSpin_->setValue(std::min(16, std::max(1, static_cast<int>(platformCtx_.physicalCores))));
    }
    auditLaunchSlots();
    const QString l3Info = platformCtx_.l3TotalBytes > 0u
        ? QStringLiteral(" L3=%1MiB(perCCD=%2MiB,x3d=%3,dualX3d=%4)")
              .arg(static_cast<qulonglong>(platformCtx_.l3TotalBytes / (1024u * 1024u)))
              .arg(static_cast<qulonglong>(platformCtx_.l3PerCcdBytes / (1024u * 1024u)))
              .arg(platformCtx_.isX3d ? QStringLiteral("true") : QStringLiteral("false"),
                   platformCtx_.isDualX3d ? QStringLiteral("true") : QStringLiteral("false"))
        : QStringLiteral(" isDualX3d=%1")
              .arg(platformCtx_.isDualX3d ? QStringLiteral("true") : QStringLiteral("false"));
    setStatus(QStringLiteral("Live PCI 00:00.0 detected: isAmd=%1 isGranite=%2 isShimada=%3 "
                             "isStrixHalo=%4 isGpt=%5 isRaphael=%6 isTr5=%7 isPhoenix=%8 "
                             "CPUs=%9L/%10P CCX=%11%12%13")
                  .arg(platformCtx_.isAmd ? QStringLiteral("true") : QStringLiteral("false"),
                       platformCtx_.isGranite ? QStringLiteral("true") : QStringLiteral("false"),
                       platformCtx_.isShimada ? QStringLiteral("true") : QStringLiteral("false"),
                       platformCtx_.isStrixHalo ? QStringLiteral("true") : QStringLiteral("false"),
                       platformCtx_.isGpt ? QStringLiteral("true") : QStringLiteral("false"),
                       platformCtx_.isRaphael ? QStringLiteral("true") : QStringLiteral("false"),
                       platformCtx_.isTr5 ? QStringLiteral("true") : QStringLiteral("false"),
                       platformCtx_.isPhoenix ? QStringLiteral("true") : QStringLiteral("false"))
                  .arg(platformCtx_.logicalCpus)
                  .arg(platformCtx_.physicalCores)
                  .arg(platformCtx_.ccxCount)
                  .arg(l3Info,
                       platformCtx_.cpuBrand.empty()
                           ? QString()
                           : QStringLiteral(" [%1]").arg(QString::fromStdString(platformCtx_.cpuBrand))),
              0);
    return true;
}

void R9D06AmdOcPanel::auditLaunchSlots() {
    syncPlatformContextFromUi();
    static const char *const kActions[8] = {
        "AMDcpu",
        "actionAMD_V_F",
        "actionClk_Stretch_Detect",
        "actionAMD_Monitor",
        "actionAMD_UMC",
        "actionAMD_By_Core_Use",
        "actionAMD_OC_Slipper",
        "actionAMD_XFR_Simulator"
    };
    detectTable_->setRowCount(0);
    const core::R84S03Mode mode = executionMode();
    for (std::size_t i = 0; i < 8u; ++i) {
        const core::R8MainWindowLaunchResult res =
            core::evaluateMainWindowS03Launch(platformCtx_, kActions[i], mode);
        QStringList cells;
        cells << QString::fromLatin1(kActions[i])
              << QString::fromStdString(res.targetPanel)
              << (res.visibleInMenu ? QStringLiteral("true") : QStringLiteral("false"))
              << (res.launched ? QStringLiteral("true") : QStringLiteral("false"))
              << (res.preallocLeakWitnessed ? QStringLiteral("true") : QStringLiteral("false"))
              << (res.error == 0 ? QStringLiteral("ok")
                                 : QStringLiteral("err=%1 %2").arg(res.error).arg(QString::fromStdString(res.warningText)));
        setTableRow(detectTable_, static_cast<int>(i), cells);
    }
    const bool raphSku = core::isKnownRaphaelBrandSku(platformCtx_.cpuBrand);
    QStringList skuRow;
    skuRow << QStringLiteral("raphael_sku_match")
           << QString::fromStdString(platformCtx_.cpuBrand)
           << QStringLiteral("-")
           << (raphSku ? QStringLiteral("true") : QStringLiteral("false"))
           << QStringLiteral("false")
           << QStringLiteral("isKnownRaphaelBrandSku");
    setTableRow(detectTable_, 8, skuRow);

    const bool granSku = core::isKnownGraniteBrandSku(platformCtx_.cpuBrand);
    QStringList granRow;
    granRow << QStringLiteral("granite_sku_match")
            << QString::fromStdString(platformCtx_.cpuBrand)
            << QStringLiteral("-")
            << (granSku ? QStringLiteral("true") : QStringLiteral("false"))
            << QStringLiteral("false")
            << QStringLiteral("isKnownGraniteBrandSku");
    setTableRow(detectTable_, 9, granRow);

    const qulonglong l3PerCcdMib =
        static_cast<qulonglong>(platformCtx_.l3PerCcdBytes / (UINT64_C(1024) * UINT64_C(1024)));
    const qulonglong l3TotalMib =
        static_cast<qulonglong>(platformCtx_.l3TotalBytes / (UINT64_C(1024) * UINT64_C(1024)));

    QStringList l3CcdRow;
    l3CcdRow << QStringLiteral("L3 per CCD")
             << QStringLiteral("%1 MiB").arg(l3PerCcdMib)
             << QStringLiteral("-")
             << QString::number(static_cast<qulonglong>(platformCtx_.l3PerCcdBytes))
             << QStringLiteral("false")
             << QStringLiteral("CPUID 0x8000001D per-CCD L3 cache (bytes)");
    setTableRow(detectTable_, 10, l3CcdRow);

    QStringList l3TotRow;
    l3TotRow << QStringLiteral("Total L3 (MiB)")
             << QStringLiteral("%1 MiB").arg(l3TotalMib)
             << QStringLiteral("-")
             << QString::number(static_cast<qulonglong>(platformCtx_.l3TotalBytes))
             << QStringLiteral("false")
             << QStringLiteral("Aggregate L3 across detected CCDs (bytes)");
    setTableRow(detectTable_, 11, l3TotRow);

    QStringList x3dRow;
    x3dRow << QStringLiteral("is_x3d")
           << QStringLiteral("3D V-Cache (>=96 MiB/CCD)")
           << QStringLiteral("-")
           << (platformCtx_.isX3d ? QStringLiteral("true") : QStringLiteral("false"))
           << QStringLiteral("false")
           << QStringLiteral("l3_per_ccd_bytes >= 96 MiB");
    setTableRow(detectTable_, 12, x3dRow);

    QStringList dualX3dRow;
    dualX3dRow << QStringLiteral("is_dual_x3d")
               << QStringLiteral("Dual 3D V-Cache (>=2 CCDs x 96 MiB)")
               << QStringLiteral("-")
               << (platformCtx_.isDualX3d ? QStringLiteral("true") : QStringLiteral("false"))
               << QStringLiteral("false")
               << QStringLiteral("ccx_count >= 2 && l3_per_ccd_bytes >= 96 MiB");
    setTableRow(detectTable_, 13, dualX3dRow);

    updateAmdVfDispatchInfo();
    setStatus(QStringLiteral("Audited all 8 MainWindow S03 launch slots + SKU/L3/X3D traits."), 0);
}

// ============================================================================
// Tab 1: strix-pm (12-Group Raw PM Decoder + amd_am3 Projection)
// ============================================================================

QWidget *R9D06AmdOcPanel::buildStrixPmTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("r9D06TabStrixPm"));
    auto *layout = new QVBoxLayout(page);

    strixHonestyBanner_ = r9MakeStatusBanner(
        page,
        QStringLiteral("r9D06StrixHonestyBanner"),
        QStringLiteral("PROVENANCE INVARIANT (Read-Only): same_boot_verified=false | physical_unit_verified=false"));
    r9SetStatusBanner(strixHonestyBanner_, strixHonestyBanner_->text(), false);
    layout->addWidget(strixHonestyBanner_);

    auto *ctrlRow = new QHBoxLayout();
    ctrlRow->addWidget(new QLabel(QStringLiteral("PM Phys Base (hex):"), page));
    strixPhysBaseEdit_ = new QLineEdit(QStringLiteral("0x100000"), page);
    strixPhysBaseEdit_->setObjectName(QStringLiteral("r9D06StrixPhysBaseEdit"));
    ctrlRow->addWidget(strixPhysBaseEdit_);

    ctrlRow->addWidget(new QLabel(QStringLiteral("Cores (1..256):"), page));
    strixCoresSpin_ = new QSpinBox(page);
    strixCoresSpin_->setObjectName(QStringLiteral("r9D06StrixCoresSpin"));
    strixCoresSpin_->setRange(1, 256);
    strixCoresSpin_->setValue(16);
    ctrlRow->addWidget(strixCoresSpin_);

    ctrlRow->addWidget(new QLabel(QStringLiteral("Layout Ver (hex):"), page));
    strixVersionEdit_ = new QLineEdit(QStringLiteral("0x00650001"), page);
    strixVersionEdit_->setObjectName(QStringLiteral("r9D06StrixVersionEdit"));
    ctrlRow->addWidget(strixVersionEdit_);

    strixReadBtn_ = new QPushButton(QStringLiteral("Read Live PM Table (MMIO)"), page);
    strixReadBtn_->setObjectName(QStringLiteral("r9D06StrixReadBtn"));
    ctrlRow->addWidget(strixReadBtn_);

    strixExportJsonBtn_ = new QPushButton(QStringLiteral("Export Strix PM JSON..."), page);
    strixExportJsonBtn_->setObjectName(QStringLiteral("r9D06StrixExportJsonBtn"));
    ctrlRow->addWidget(strixExportJsonBtn_);
    layout->addLayout(ctrlRow);

    QStringList headers;
    headers << QStringLiteral("Group / Field")
            << QStringLiteral("Value / Count")
            << QStringLiteral("Provenance / Notes");
    strixTable_ = makeReadOnlyTable(headers, QStringLiteral("r9D06StrixTable"), page);
    layout->addWidget(strixTable_, 1);

    connect(strixReadBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::readStrixHaloPmLive);
    connect(strixExportJsonBtn_, &QPushButton::clicked, this, [this]() {
        exportStrixPmJson();
    });
    populateStrixPmTable();
    return page;
}

bool R9D06AmdOcPanel::readStrixHaloPmLive() {
    if (!ctx_.transports.hasLowLevel()) {
        setStatus(QStringLiteral("Live Strix Halo PM read unavailable: no low-level bus attached."), -ENODEV);
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("Strix Halo PM live read"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    std::uint64_t physBase = 0;
    std::uint64_t layoutVer = 0;
    if (!parseHexU64Strict(strixPhysBaseEdit_->text(), physBase, std::numeric_limits<std::uint64_t>::max())) {
        setStatus(QStringLiteral("Invalid hex PM physical base address."), -EINVAL);
        return false;
    }
    if (!parseHexU64Strict(strixVersionEdit_->text(), layoutVer, UINT32_MAX)) {
        setStatus(QStringLiteral("Invalid hex layout version."), -EINVAL);
        return false;
    }
    const unsigned numCores = static_cast<unsigned>(strixCoresSpin_->value());
    core::R8StrixHaloPmSnapshot snap;
    const int rc = core::readStrixHaloPmTable(
        *ctx_.transports.lowLevel,
        physBase,
        numCores,
        executionMode(),
        snap,
        static_cast<std::uint32_t>(layoutVer));
    if (rc != 0) {
        setStatus(QStringLiteral("Strix Halo PM MMIO read failed (errno=%1).").arg(rc), rc);
        return false;
    }
    snap.same_boot_verified = false;
    snap.physical_unit_verified = false;
    lastStrixPm_ = snap;
    lastAm3View_ = core::projectAmdAm3View(lastStrixPm_);
    lastAm3View_.same_boot_verified = false;
    lastAm3View_.physical_unit_verified = false;
    populateStrixPmTable();
    setStatus(QStringLiteral("Decoded Strix Halo 12-group PM table (%1 cores, %2 AM3 rails, %3 throttles; same_boot_verified=false).")
                  .arg(numCores)
                  .arg(lastAm3View_.railLabels.size())
                  .arg(lastAm3View_.throttleResidencies.size()),
              0);
    return true;
}

void R9D06AmdOcPanel::populateStrixPmTable() {
    if (!strixTable_) return;
    strixTable_->setRowCount(0);
    int row = 0;
    auto add = [&](const QString &k, const QString &v, const QString &note) {
        QStringList cells;
        cells << k << v << note;
        setTableRow(strixTable_, row++, cells);
    };
    add(QStringLiteral("same_boot_verified"), QStringLiteral("false"), QStringLiteral("Non-negotiable provenance invariant"));
    add(QStringLiteral("physical_unit_verified"), QStringLiteral("false"), QStringLiteral("Non-negotiable provenance invariant"));
    add(QStringLiteral("version_stored_in_ctor"),
        lastStrixPm_.versionStoredInCtor ? QStringLiteral("true") : QStringLiteral("false"),
        formatHex(lastStrixPm_.tableVersion, 8));
    add(QStringLiteral("am3_dual_rail_strix_halo"),
        lastAm3View_.isDualRailStrixHalo ? QStringLiteral("true") : QStringLiteral("false"),
        QStringLiteral("%1 rail labels").arg(lastAm3View_.railLabels.size()));
    for (std::size_t i = 0; i < lastAm3View_.railLabels.size(); ++i) {
        const float v = (i < lastAm3View_.railValues.size()) ? lastAm3View_.railValues[i] : 0.0f;
        add(QStringLiteral("am3_rail[%1] %2").arg(i).arg(QString::fromStdString(lastAm3View_.railLabels[i])),
            QString::number(static_cast<double>(v), 'f', 4),
            QStringLiteral("raw uncalibrated binary32"));
    }
    add(QStringLiteral("am3_throttle_residencies"),
        QString::number(lastAm3View_.throttleResidencies.size()),
        QStringLiteral("capped at kThrottleCap=32 (CCD0+CCD1; GFX 32..46 excluded)"));
    add(QStringLiteral("group1_power_thermal_rails"), QString::number(lastStrixPm_.powerThermalRails.size()), QStringLiteral("69 floats @ 0x000..0x114"));
    add(QStringLiteral("group2_vdd_ccd_telemetry"), QString::number(lastStrixPm_.vddCcdTelemetry.size()), QStringLiteral("10 floats @ 0x114..0x13c"));
    add(QStringLiteral("group3_soc_telemetry"), QString::number(lastStrixPm_.socTelemetry.size()), QStringLiteral("5 floats @ 0x13c..0x150"));
    add(QStringLiteral("group4_residency_throttle"), QString::number(lastStrixPm_.residencyThrottle.size()), QStringLiteral("47 floats @ 0x154..0x210"));
    add(QStringLiteral("group5_voltage_limits"), QString::number(lastStrixPm_.voltageLimits.size()), QStringLiteral("24 floats @ 0x2a0..0x300"));
    add(QStringLiteral("group6_df_pstates_fabric"), QString::number(lastStrixPm_.dfPstatesFabric.size()), QStringLiteral("31 floats @ 0x300..0x37c"));
    add(QStringLiteral("group7_clocks_target_actual"),
        QStringLiteral("%1 / %2").arg(lastStrixPm_.clocksTarget.size()).arg(lastStrixPm_.clocksActual.size()),
        QStringLiteral("14 target @ 0x4e0, 14 actual @ 0x544"));
    add(QStringLiteral("group8_9_gfx_npuclk_dpm"),
        QStringLiteral("%1 / %2").arg(lastStrixPm_.gfxDpm.size()).arg(lastStrixPm_.npuclkDpm.size()),
        QStringLiteral("8 GFX @ 0x694, 8 NPUCLK @ 0x6d4"));
    add(QStringLiteral("group10_11_peak_perccx"),
        QStringLiteral("%1 / %2").arg(lastStrixPm_.peakAggregate.size()).arg(lastStrixPm_.perCcx.size()),
        QStringLiteral("5 peak @ 0x8f4, 9 per-CCX @ 0xb6c"));
    const std::size_t perCoreCols = lastStrixPm_.perCore.empty() ? 0u : lastStrixPm_.perCore[0].size();
    add(QStringLiteral("group12_per_core_matrix"),
        QStringLiteral("%1 x %2").arg(lastStrixPm_.perCore.size()).arg(perCoreCols),
        QStringLiteral("17 rows x numCores @ 0xbb0"));
}

bool R9D06AmdOcPanel::exportStrixPmJson(const QString &filePath) {
    QJsonObject obj;
    obj.insert(QStringLiteral("command"), QStringLiteral("r9-amd-oc strix-pm"));
    obj.insert(QStringLiteral("same_boot_verified"), false);
    obj.insert(QStringLiteral("physical_unit_verified"), false);
    obj.insert(QStringLiteral("is_strix_halo"), lastStrixPm_.isStrixHalo);
    obj.insert(QStringLiteral("version_stored_in_ctor"), lastStrixPm_.versionStoredInCtor);
    obj.insert(QStringLiteral("table_version"), formatHex(lastStrixPm_.tableVersion, 8));
    obj.insert(QStringLiteral("am3_throttle_count"), static_cast<int>(lastAm3View_.throttleResidencies.size()));
    QJsonArray rails;
    for (std::size_t i = 0; i < lastAm3View_.railLabels.size(); ++i) {
        QJsonObject r;
        r.insert(QStringLiteral("label"), QString::fromStdString(lastAm3View_.railLabels[i]));
        r.insert(QStringLiteral("value"),
                 i < lastAm3View_.railValues.size() ? static_cast<double>(lastAm3View_.railValues[i]) : 0.0);
        rails.append(r);
    }
    obj.insert(QStringLiteral("am3_rails"), rails);
    const QString text = QString::fromUtf8(QJsonDocument(obj).toJson(QJsonDocument::Indented));
    QString err;
    const bool ok = r9SaveTextFileOrPrompt(
        this,
        QStringLiteral("Export Strix Halo PM JSON"),
        QStringLiteral("JSON Files (*.json);;All Files (*)"),
        text,
        filePath,
        ctx_.suppressDialogs,
        &err);
    if (!ok) {
        setStatus(QStringLiteral("Failed to export Strix PM JSON: %1").arg(err), -EIO);
        return false;
    }
    setStatus(QStringLiteral("Exported Strix Halo PM JSON (same_boot_verified=false, physical_unit_verified=false)."), 0);
    return true;
}

// ============================================================================
// Tab 2: cpufunctions (All 12 Legacy Tabs & 14 R8 Diffs)
// ============================================================================

QWidget *R9D06AmdOcPanel::buildCpuFunctionsTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("r9D06TabCpuFunctions"));
    auto *layout = new QVBoxLayout(page);

    cpuFuncSubTabs_ = new QTabWidget(page);
    cpuFuncSubTabs_->setObjectName(QStringLiteral("r9D06CpuFuncSubTabs"));

    // --- Sub-tab A: Per-CCX OC / CO / Fmax / One-Core Valid ---
    {
        auto *w = new QWidget(cpuFuncSubTabs_);
        auto *v = new QVBoxLayout(w);

        auto *tdcBox = new QGroupBox(QStringLiteral("Per-CCX OC: TDC/THM, Curve Optimizer, Fmax & Dynamic Mem"), w);
        auto *g = new QGridLayout(tdcBox);

        cfThmPathCheck_ = new QCheckBox(QStringLiteral("THM Path (Strix sends 0x37, skips 0x38)"), tdcBox);
        cfThmPathCheck_->setObjectName(QStringLiteral("r9D06CfThmPathCheck"));
        cfTdcValueSpin_ = new QSpinBox(tdcBox);
        cfTdcValueSpin_->setObjectName(QStringLiteral("r9D06CfTdcValueSpin"));
        cfTdcValueSpin_->setRange(0, 1000000);
        cfTdcValueSpin_->setValue(120);
        cfApplyTdcBtn_ = new QPushButton(QStringLiteral("Apply TDC/THM"), tdcBox);
        cfApplyTdcBtn_->setObjectName(QStringLiteral("r9D06CfApplyTdcBtn"));
        g->addWidget(cfThmPathCheck_, 0, 0, 1, 2);
        g->addWidget(new QLabel(QStringLiteral("Value:"), tdcBox), 0, 2);
        g->addWidget(cfTdcValueSpin_, 0, 3);
        g->addWidget(cfApplyTdcBtn_, 0, 4);

        cfCoPerCoreCheck_ = new QCheckBox(QStringLiteral("Per-Core CO"), tdcBox);
        cfCoPerCoreCheck_->setObjectName(QStringLiteral("r9D06CfCoPerCoreCheck"));
        cfCoCcdSpin_ = new QSpinBox(tdcBox);
        cfCoCcdSpin_->setObjectName(QStringLiteral("r9D06CfCoCcdSpin"));
        cfCoCcdSpin_->setRange(0, 15);
        cfCoCoreSpin_ = new QSpinBox(tdcBox);
        cfCoCoreSpin_->setObjectName(QStringLiteral("r9D06CfCoCoreSpin"));
        cfCoCoreSpin_->setRange(0, 15);
        cfCoValueSpin_ = new QSpinBox(tdcBox);
        cfCoValueSpin_->setObjectName(QStringLiteral("r9D06CfCoValueSpin"));
        cfCoValueSpin_->setRange(-100, 100);
        cfCoValueSpin_->setValue(-15);
        cfApplyCoBtn_ = new QPushButton(QStringLiteral("Apply Curve Opt"), tdcBox);
        cfApplyCoBtn_->setObjectName(QStringLiteral("r9D06CfApplyCoBtn"));
        g->addWidget(cfCoPerCoreCheck_, 1, 0);
        g->addWidget(cfCoCcdSpin_, 1, 1);
        g->addWidget(cfCoCoreSpin_, 1, 2);
        g->addWidget(cfCoValueSpin_, 1, 3);
        g->addWidget(cfApplyCoBtn_, 1, 4);

        cfFmaxSpin_ = new QSpinBox(tdcBox);
        cfFmaxSpin_->setObjectName(QStringLiteral("r9D06CfFmaxSpin"));
        cfFmaxSpin_->setRange(0, 5000);
        cfFmaxSpin_->setValue(200);
        cfApplyFmaxBtn_ = new QPushButton(QStringLiteral("Apply PBO Fmax Offset"), tdcBox);
        cfApplyFmaxBtn_->setObjectName(QStringLiteral("r9D06CfApplyFmaxBtn"));
        cfDynMemBtn_ = new QPushButton(QStringLiteral("Toggle Dynamic Mem"), tdcBox);
        cfDynMemBtn_->setObjectName(QStringLiteral("r9D06CfDynMemBtn"));
        cfDynMemLbl_ = new QLabel(QStringLiteral("Dynamic Mem: OFF"), tdcBox);
        cfDynMemLbl_->setObjectName(QStringLiteral("r9D06CfDynMemLbl"));
        g->addWidget(new QLabel(QStringLiteral("Fmax MHz:"), tdcBox), 2, 0);
        g->addWidget(cfFmaxSpin_, 2, 1);
        g->addWidget(cfApplyFmaxBtn_, 2, 2);
        g->addWidget(cfDynMemBtn_, 2, 3);
        g->addWidget(cfDynMemLbl_, 2, 4);
        v->addWidget(tdcBox);

        // Wave 2 D06-R10-12 + R10-D0708-20: 6-field Per-CCX OC Limits, OC Enable3 & VRM IMax Rail Warn
        auto *limBox = new QGroupBox(QStringLiteral("Per-CCX OC Limits (PPT/TDC/EDC/THM/Fmax/Scalar), OC Enable3 & IMax Warn"), w);
        auto *lg = new QGridLayout(limBox);
        cfLimPptCheck_ = new QCheckBox(QStringLiteral("PPT (W)"), limBox); cfLimPptCheck_->setObjectName(QStringLiteral("r9D06CfLimPptCheck")); cfLimPptCheck_->setChecked(true);
        cfLimPptSpin_ = new QSpinBox(limBox); cfLimPptSpin_->setObjectName(QStringLiteral("r9D06CfLimPptSpin")); cfLimPptSpin_->setRange(0, 4000000); cfLimPptSpin_->setValue(200);
        cfLimTdcCheck_ = new QCheckBox(QStringLiteral("TDC (A)"), limBox); cfLimTdcCheck_->setObjectName(QStringLiteral("r9D06CfLimTdcCheck"));
        cfLimTdcSpin_ = new QSpinBox(limBox); cfLimTdcSpin_->setObjectName(QStringLiteral("r9D06CfLimTdcSpin")); cfLimTdcSpin_->setRange(0, 4000000); cfLimTdcSpin_->setValue(150);
        cfLimEdcCheck_ = new QCheckBox(QStringLiteral("EDC (A)"), limBox); cfLimEdcCheck_->setObjectName(QStringLiteral("r9D06CfLimEdcCheck"));
        cfLimEdcSpin_ = new QSpinBox(limBox); cfLimEdcSpin_->setObjectName(QStringLiteral("r9D06CfLimEdcSpin")); cfLimEdcSpin_->setRange(0, 4000000); cfLimEdcSpin_->setValue(180);
        cfLimThmCheck_ = new QCheckBox(QStringLiteral("THM (C)"), limBox); cfLimThmCheck_->setObjectName(QStringLiteral("r9D06CfLimThmCheck"));
        cfLimThmSpin_ = new QSpinBox(limBox); cfLimThmSpin_->setObjectName(QStringLiteral("r9D06CfLimThmSpin")); cfLimThmSpin_->setRange(0, 255); cfLimThmSpin_->setValue(95);
        cfLimFmaxCheck_ = new QCheckBox(QStringLiteral("Fmax (MHz)"), limBox); cfLimFmaxCheck_->setObjectName(QStringLiteral("r9D06CfLimFmaxCheck"));
        cfLimFmaxSpin_ = new QSpinBox(limBox); cfLimFmaxSpin_->setObjectName(QStringLiteral("r9D06CfLimFmaxSpin")); cfLimFmaxSpin_->setRange(0, 2000); cfLimFmaxSpin_->setValue(200);
        cfLimScalarCheck_ = new QCheckBox(QStringLiteral("FIT Scalar"), limBox); cfLimScalarCheck_->setObjectName(QStringLiteral("r9D06CfLimScalarCheck"));
        cfLimScalarSpin_ = new QSpinBox(limBox); cfLimScalarSpin_->setObjectName(QStringLiteral("r9D06CfLimScalarSpin")); cfLimScalarSpin_->setRange(0, 10000); cfLimScalarSpin_->setValue(10);
        cfApplyLimitsBtn_ = new QPushButton(QStringLiteral("Apply OC Limits"), limBox); cfApplyLimitsBtn_->setObjectName(QStringLiteral("r9D06CfApplyLimitsBtn"));
        cfOcEnable3Btn_ = new QPushButton(QStringLiteral("OC Enable3 (Disable/Exit OC)"), limBox); cfOcEnable3Btn_->setObjectName(QStringLiteral("r9D06CfOcEnable3Btn"));
        cfImaxVrmTypeEdit_ = new QLineEdit(QStringLiteral("0x781"), limBox); cfImaxVrmTypeEdit_->setObjectName(QStringLiteral("r9D06CfImaxVrmTypeEdit"));
        cfImaxAddrEdit_ = new QLineEdit(QStringLiteral("0x88"), limBox); cfImaxAddrEdit_->setObjectName(QStringLiteral("r9D06CfImaxAddrEdit"));
        cfReadImaxWarnBtn_ = new QPushButton(QStringLiteral("Read VRM IMax Warn (RO)"), limBox); cfReadImaxWarnBtn_->setObjectName(QStringLiteral("r9D06CfReadImaxWarnBtn"));
        cfImaxWarnLbl_ = new QLabel(QStringLiteral("IMax Warn: --"), limBox); cfImaxWarnLbl_->setObjectName(QStringLiteral("r9D06CfImaxWarnLbl")); cfImaxWarnLbl_->setWordWrap(true);

        lg->addWidget(cfLimPptCheck_, 0, 0); lg->addWidget(cfLimPptSpin_, 0, 1);
        lg->addWidget(cfLimTdcCheck_, 0, 2); lg->addWidget(cfLimTdcSpin_, 0, 3);
        lg->addWidget(cfLimEdcCheck_, 0, 4); lg->addWidget(cfLimEdcSpin_, 0, 5);
        lg->addWidget(cfLimThmCheck_, 1, 0); lg->addWidget(cfLimThmSpin_, 1, 1);
        lg->addWidget(cfLimFmaxCheck_, 1, 2); lg->addWidget(cfLimFmaxSpin_, 1, 3);
        lg->addWidget(cfLimScalarCheck_, 1, 4); lg->addWidget(cfLimScalarSpin_, 1, 5);
        lg->addWidget(cfApplyLimitsBtn_, 2, 0, 1, 3);
        lg->addWidget(cfOcEnable3Btn_, 2, 3, 1, 3);
        lg->addWidget(new QLabel(QStringLiteral("VRM Type:"), limBox), 3, 0); lg->addWidget(cfImaxVrmTypeEdit_, 3, 1);
        lg->addWidget(new QLabel(QStringLiteral("Addr:"), limBox), 3, 2); lg->addWidget(cfImaxAddrEdit_, 3, 3);
        lg->addWidget(cfReadImaxWarnBtn_, 3, 4, 1, 2);
        lg->addWidget(cfImaxWarnLbl_, 4, 0, 1, 6);
        v->addWidget(limBox);

        auto *oneBox = new QGroupBox(QStringLiteral("One Core Valid"), w);
        auto *og = new QGridLayout(oneBox);
        cfOneCcdSpin_ = new QSpinBox(oneBox); cfOneCcdSpin_->setObjectName(QStringLiteral("r9D06CfOneCcdSpin")); cfOneCcdSpin_->setRange(0, 15);
        cfOneCcxSpin_ = new QSpinBox(oneBox); cfOneCcxSpin_->setObjectName(QStringLiteral("r9D06CfOneCcxSpin")); cfOneCcxSpin_->setRange(0, 15);
        cfOneCoreSpin_ = new QSpinBox(oneBox); cfOneCoreSpin_->setObjectName(QStringLiteral("r9D06CfOneCoreSpin")); cfOneCoreSpin_->setRange(0, 15);
        cfOneFreqSpin_ = new QSpinBox(oneBox); cfOneFreqSpin_->setObjectName(QStringLiteral("r9D06CfOneFreqSpin")); cfOneFreqSpin_->setRange(100, 10000); cfOneFreqSpin_->setValue(5400);
        cfOneSetVidCheck_ = new QCheckBox(QStringLiteral("Set VID (mV)"), oneBox); cfOneSetVidCheck_->setObjectName(QStringLiteral("r9D06CfOneSetVidCheck"));
        cfOneVidSpin_ = new QSpinBox(oneBox); cfOneVidSpin_->setObjectName(QStringLiteral("r9D06CfOneVidSpin")); cfOneVidSpin_->setRange(250, 2000); cfOneVidSpin_->setValue(1250);
        cfOneApplyBtn_ = new QPushButton(QStringLiteral("Apply One Core Valid"), oneBox); cfOneApplyBtn_->setObjectName(QStringLiteral("r9D06CfOneApplyBtn"));
        og->addWidget(new QLabel(QStringLiteral("CCD:"), oneBox), 0, 0); og->addWidget(cfOneCcdSpin_, 0, 1);
        og->addWidget(new QLabel(QStringLiteral("CCX:"), oneBox), 0, 2); og->addWidget(cfOneCcxSpin_, 0, 3);
        og->addWidget(new QLabel(QStringLiteral("Core:"), oneBox), 0, 4); og->addWidget(cfOneCoreSpin_, 0, 5);
        og->addWidget(new QLabel(QStringLiteral("Freq MHz:"), oneBox), 1, 0); og->addWidget(cfOneFreqSpin_, 1, 1);
        og->addWidget(cfOneSetVidCheck_, 1, 2); og->addWidget(cfOneVidSpin_, 1, 3);
        og->addWidget(cfOneApplyBtn_, 1, 4, 1, 2);
        v->addWidget(oneBox);
        v->addStretch(1);

        cpuFuncSubTabs_->addTab(wrapInScrollArea(w, cpuFuncSubTabs_), QStringLiteral("Per-CCX & One-Core"));
    }

    // --- Sub-tab B: SMN Mailbox & Hotkey ---
    {
        auto *w = new QWidget(cpuFuncSubTabs_);
        auto *v = new QVBoxLayout(w);

        auto *smnBox = new QGroupBox(QStringLiteral("SMN Mailbox (4 Subpanels)"), w);
        auto *sg = new QGridLayout(smnBox);
        cfSmnSubpanelCombo_ = new QComboBox(smnBox);
        cfSmnSubpanelCombo_->setObjectName(QStringLiteral("r9D06CfSmnSubpanelCombo"));
        cfSmnSubpanelCombo_->addItem(QStringLiteral("0: BIOS SMU (smu_cmd2)"), 0);
        cfSmnSubpanelCombo_->addItem(QStringLiteral("1: MP1_C2PMSG (0x40..0x4f GPT LUT)"), 1);
        cfSmnSubpanelCombo_->addItem(QStringLiteral("2: TEST_SMC_MSG Generic"), 2);
        cfSmnSubpanelCombo_->addItem(QStringLiteral("3: Per-Core CSWTCH.945 (0..11)"), 3);

        cfSmnPresetCombo_ = new QComboBox(smnBox);
        cfSmnPresetCombo_->setObjectName(QStringLiteral("r9D06CfSmnPresetCombo"));
        std::vector<std::string> rawCmds;
        rawCmds.push_back("PPT Limit 0x05");
        rawCmds.push_back("GfxVidMargin");
        rawCmds.push_back("TDC Limit 0x06");
        rawCmds.push_back("EDC Limit 0x07");
        const std::vector<std::string> filtered = core::buildCpuFunctionsSmnCmdList(rawCmds);
        for (std::size_t i = 0; i < filtered.size(); ++i) {
            cfSmnPresetCombo_->addItem(QString::fromStdString(filtered[i]));
        }

        cfSmnComboIdxSpin_ = new QSpinBox(smnBox); cfSmnComboIdxSpin_->setObjectName(QStringLiteral("r9D06CfSmnComboIdxSpin")); cfSmnComboIdxSpin_->setRange(0, 255); cfSmnComboIdxSpin_->setValue(0x40);
        cfSmnCustomCmdEdit_ = new QLineEdit(smnBox); cfSmnCustomCmdEdit_->setObjectName(QStringLiteral("r9D06CfSmnCustomCmdEdit")); cfSmnCustomCmdEdit_->setPlaceholderText(QStringLiteral("Optional hex cmd (e.g. 0x38)"));
        cfSmnArgEdit_ = new QLineEdit(QStringLiteral("0x0"), smnBox); cfSmnArgEdit_->setObjectName(QStringLiteral("r9D06CfSmnArgEdit"));
        cfSmnFlagCheck_ = new QCheckBox(QStringLiteral("Flag"), smnBox); cfSmnFlagCheck_->setObjectName(QStringLiteral("r9D06CfSmnFlagCheck"));
        cfSmnCcdSpin_ = new QSpinBox(smnBox); cfSmnCcdSpin_->setObjectName(QStringLiteral("r9D06CfSmnCcdSpin")); cfSmnCcdSpin_->setRange(0, 15);
        cfSmnCcxSpin_ = new QSpinBox(smnBox); cfSmnCcxSpin_->setObjectName(QStringLiteral("r9D06CfSmnCcxSpin")); cfSmnCcxSpin_->setRange(0, 15);
        cfSmnCoreSpin_ = new QSpinBox(smnBox); cfSmnCoreSpin_->setObjectName(QStringLiteral("r9D06CfSmnCoreSpin")); cfSmnCoreSpin_->setRange(0, 15);
        cfSmnSendBtn_ = new QPushButton(QStringLiteral("Send SMN Mailbox Command"), smnBox); cfSmnSendBtn_->setObjectName(QStringLiteral("r9D06CfSmnSendBtn"));
        cfSmnReplyLbl_ = new QLabel(QStringLiteral("Reply: --"), smnBox); cfSmnReplyLbl_->setObjectName(QStringLiteral("r9D06CfSmnReplyLbl")); cfSmnReplyLbl_->setWordWrap(true);

        sg->addWidget(new QLabel(QStringLiteral("Subpanel:"), smnBox), 0, 0); sg->addWidget(cfSmnSubpanelCombo_, 0, 1, 1, 2);
        sg->addWidget(new QLabel(QStringLiteral("R8 Filtered List:"), smnBox), 0, 3); sg->addWidget(cfSmnPresetCombo_, 0, 4, 1, 2);
        sg->addWidget(new QLabel(QStringLiteral("Combo Idx:"), smnBox), 1, 0); sg->addWidget(cfSmnComboIdxSpin_, 1, 1);
        sg->addWidget(new QLabel(QStringLiteral("Custom Hex:"), smnBox), 1, 2); sg->addWidget(cfSmnCustomCmdEdit_, 1, 3);
        sg->addWidget(new QLabel(QStringLiteral("Arg (hex):"), smnBox), 1, 4); sg->addWidget(cfSmnArgEdit_, 1, 5);
        sg->addWidget(cfSmnFlagCheck_, 2, 0);
        sg->addWidget(new QLabel(QStringLiteral("CCD/CCX/Core:"), smnBox), 2, 1);
        sg->addWidget(cfSmnCcdSpin_, 2, 2); sg->addWidget(cfSmnCcxSpin_, 2, 3); sg->addWidget(cfSmnCoreSpin_, 2, 4);
        sg->addWidget(cfSmnSendBtn_, 2, 5);
        sg->addWidget(cfSmnReplyLbl_, 3, 0, 1, 6);
        v->addWidget(smnBox);

        auto *hkBox = new QGroupBox(QStringLiteral("Frequency Hot Key (Alt+A / Alt+B / Alt+C)"), w);
        auto *hg = new QHBoxLayout(hkBox);
        cfHotkeyCombo_ = new QComboBox(hkBox); cfHotkeyCombo_->setObjectName(QStringLiteral("r9D06CfHotkeyCombo"));
        cfHotkeyCombo_->addItem(QStringLiteral("ALT+A"), 0);
        cfHotkeyCombo_->addItem(QStringLiteral("ALT+B"), 1);
        cfHotkeyCombo_->addItem(QStringLiteral("ALT+C"), 2);
        cfHotkeyMhzSpin_ = new QSpinBox(hkBox); cfHotkeyMhzSpin_->setObjectName(QStringLiteral("r9D06CfHotkeyMhzSpin")); cfHotkeyMhzSpin_->setRange(100, 10000); cfHotkeyMhzSpin_->setValue(5200);
        cfHotkeyBtn_ = new QPushButton(QStringLiteral("Trigger Frequency Hotkey"), hkBox); cfHotkeyBtn_->setObjectName(QStringLiteral("r9D06CfHotkeyBtn"));
        hg->addWidget(cfHotkeyCombo_);
        hg->addWidget(new QLabel(QStringLiteral("Target MHz:"), hkBox));
        hg->addWidget(cfHotkeyMhzSpin_);
        hg->addWidget(cfHotkeyBtn_);
        hg->addStretch(1);
        v->addWidget(hkBox);
        v->addStretch(1);

        cpuFuncSubTabs_->addTab(wrapInScrollArea(w, cpuFuncSubTabs_), QStringLiteral("SMN Mailbox & Hotkey"));
    }

    // --- Sub-tab C: Perf Bias (All 16 Presets) ---
    {
        auto *w = new QWidget(cpuFuncSubTabs_);
        auto *v = new QVBoxLayout(w);
        auto *row = new QHBoxLayout();
        cfPerfBiasCombo_ = new QComboBox(w);
        cfPerfBiasCombo_->setObjectName(QStringLiteral("r9D06CfPerfBiasCombo"));
        for (std::size_t i = 0; i < 16u; ++i) {
            cfPerfBiasCombo_->addItem(QString::fromLatin1(kPerfBiasChoices[i].label), static_cast<int>(i));
        }
        cfPerfBiasPreviewBtn_ = new QPushButton(QStringLiteral("Preview MSR Sequence (Read-Only)"), w);
        cfPerfBiasPreviewBtn_->setObjectName(QStringLiteral("r9D06CfPerfBiasPreviewBtn"));
        cfPerfBiasApplyBtn_ = new QPushButton(QStringLiteral("Apply Perf Bias Preset (Write MSRs)"), w);
        cfPerfBiasApplyBtn_->setObjectName(QStringLiteral("r9D06CfPerfBiasApplyBtn"));
        row->addWidget(cfPerfBiasCombo_, 1);
        row->addWidget(cfPerfBiasPreviewBtn_);
        row->addWidget(cfPerfBiasApplyBtn_);
        v->addLayout(row);

        QStringList headers;
        headers << QStringLiteral("MSR") << QStringLiteral("Value (64-bit Hex)") << QStringLiteral("Notes");
        cfPerfBiasTable_ = makeReadOnlyTable(headers, QStringLiteral("r9D06CfPerfBiasTable"), w);
        v->addWidget(cfPerfBiasTable_, 1);

        auto *flushBox = new QGroupBox(QStringLiteral("Standalone X3D L3 Cache Flush (flush_cache_x3d / --flush-words)"), w);
        auto *fh = new QHBoxLayout(flushBox);
        cfFlushX3dWordsSpin_ = new QSpinBox(flushBox);
        cfFlushX3dWordsSpin_->setObjectName(QStringLiteral("r9D06CfFlushX3dWordsSpin"));
        cfFlushX3dWordsSpin_->setRange(1, static_cast<int>(core::kAmdX3dFlushSafeMaxWords));
        cfFlushX3dWordsSpin_->setValue(static_cast<int>(core::recommendedFlushCacheX3dWords(platformCtx_)));
        cfFlushX3dBtn_ = new QPushButton(QStringLiteral("Flush X3D Cache"), flushBox);
        cfFlushX3dBtn_->setObjectName(QStringLiteral("r9D06CfFlushX3dBtn"));
        cfFlushX3dLbl_ = new QLabel(QStringLiteral("X3D Flush: ready"), flushBox);
        cfFlushX3dLbl_->setObjectName(QStringLiteral("r9D06CfFlushX3dLbl"));
        fh->addWidget(new QLabel(QStringLiteral("Flush Words (uint64):"), flushBox));
        fh->addWidget(cfFlushX3dWordsSpin_);
        fh->addWidget(cfFlushX3dBtn_);
        fh->addWidget(cfFlushX3dLbl_, 1);
        v->addWidget(flushBox);

        cpuFuncSubTabs_->addTab(w, QStringLiteral("Perf Bias (16)"));
    }

    // --- Sub-tab D: Quadrant Skew & 16-CCX Profiles ---
    {
        auto *w = new QWidget(cpuFuncSubTabs_);
        auto *v = new QVBoxLayout(w);
        auto *skewBox = new QGroupBox(QStringLiteral("Quadrant Skew Ratios (MHz)"), w);
        auto *sh = new QHBoxLayout(skewBox);
        for (std::size_t i = 0; i < 4u; ++i) {
            sh->addWidget(new QLabel(QStringLiteral("Q%1:").arg(i), skewBox));
            cfSkewSpins_[i] = new QSpinBox(skewBox);
            cfSkewSpins_[i]->setObjectName(QStringLiteral("r9D06CfSkewSpin_%1").arg(i));
            cfSkewSpins_[i]->setRange(0, 10000);
            cfSkewSpins_[i]->setValue(5200);
            sh->addWidget(cfSkewSpins_[i]);
        }
        cfApplySkewBtn_ = new QPushButton(QStringLiteral("Apply Skew Ratios"), skewBox);
        cfApplySkewBtn_->setObjectName(QStringLiteral("r9D06CfApplySkewBtn"));
        sh->addWidget(cfApplySkewBtn_);
        v->addWidget(skewBox);

        auto *profBox = new QGroupBox(QStringLiteral("16-CCX Profile (.sav lines, one MHz per line)"), w);
        auto *pv = new QVBoxLayout(profBox);
        cfCcxProfileEdit_ = new QPlainTextEdit(profBox);
        cfCcxProfileEdit_->setObjectName(QStringLiteral("r9D06CfCcxProfileEdit"));
        cfCcxProfileEdit_->setPlainText(QStringLiteral("5200\n5150\n0\n0\n0\n0\n0\n0\n0\n0\n0\n0\n0\n0\n0\n0"));
        cfApplyCcxProfileBtn_ = new QPushButton(QStringLiteral("Apply 16-CCX Profile"), profBox);
        cfApplyCcxProfileBtn_->setObjectName(QStringLiteral("r9D06CfApplyCcxProfileBtn"));
        pv->addWidget(cfCcxProfileEdit_, 1);
        pv->addWidget(cfApplyCcxProfileBtn_);
        v->addWidget(profBox, 1);
        cpuFuncSubTabs_->addTab(w, QStringLiteral("Skew & CCX Profile"));
    }

    // --- Sub-tab E: BCLK / PStates / SMUIO / CPU SMBus / ASUS DRAM ---
    {
        auto *w = new QWidget(cpuFuncSubTabs_);
        auto *v = new QVBoxLayout(w);

        auto *bclkBox = new QGroupBox(QStringLiteral("FCH CGPLL / ClockGen BCLK"), w);
        auto *bh = new QHBoxLayout(bclkBox);
        cfBclkBackendCombo_ = new QComboBox(bclkBox); cfBclkBackendCombo_->setObjectName(QStringLiteral("r9D06CfBclkBackendCombo"));
        cfBclkBackendCombo_->addItem(QStringLiteral("0: FCH MISC 0x10 LUT (0xfed80e00)"), 0);
        cfBclkBackendCombo_->addItem(QStringLiteral("1: FD0 ClockGen (EC-SMBus 0xd2 page 1)"), 1);
        cfBclkBackendCombo_->addItem(QStringLiteral("2: EC-SMBus 0xd2:0x10 + EC Bank2 0xc3/0xc4"), 2);
        cfBclkTargetSpin_ = new QDoubleSpinBox(bclkBox); cfBclkTargetSpin_->setObjectName(QStringLiteral("r9D06CfBclkTargetSpin")); cfBclkTargetSpin_->setRange(50.0, 200.0); cfBclkTargetSpin_->setDecimals(2); cfBclkTargetSpin_->setValue(100.0);
        cfBclkCurrentSpin_ = new QDoubleSpinBox(bclkBox); cfBclkCurrentSpin_->setObjectName(QStringLiteral("r9D06CfBclkCurrentSpin")); cfBclkCurrentSpin_->setRange(0.0, 200.0); cfBclkCurrentSpin_->setDecimals(2); cfBclkCurrentSpin_->setValue(100.0);
        cfBclkReadBtn_ = new QPushButton(QStringLiteral("Read BCLK"), bclkBox); cfBclkReadBtn_->setObjectName(QStringLiteral("r9D06CfBclkReadBtn"));
        cfBclkApplyBtn_ = new QPushButton(QStringLiteral("Apply BCLK"), bclkBox); cfBclkApplyBtn_->setObjectName(QStringLiteral("r9D06CfBclkApplyBtn"));
        bh->addWidget(cfBclkBackendCombo_);
        bh->addWidget(new QLabel(QStringLiteral("Cur:"), bclkBox)); bh->addWidget(cfBclkCurrentSpin_);
        bh->addWidget(new QLabel(QStringLiteral("Target:"), bclkBox)); bh->addWidget(cfBclkTargetSpin_);
        bh->addWidget(cfBclkReadBtn_); bh->addWidget(cfBclkApplyBtn_);
        v->addWidget(bclkBox);

        auto *psBox = new QGroupBox(QStringLiteral("AMD P-States (MSR 0xC0010064..6B + HWCR CPB)"), w);
        auto *pg = new QGridLayout(psBox);
        cfPStateIdxSpin_ = new QSpinBox(psBox); cfPStateIdxSpin_->setObjectName(QStringLiteral("r9D06CfPStateIdxSpin")); cfPStateIdxSpin_->setRange(0, 7);
        cfPStateEnableCheck_ = new QCheckBox(QStringLiteral("Enable"), psBox); cfPStateEnableCheck_->setObjectName(QStringLiteral("r9D06CfPStateEnableCheck")); cfPStateEnableCheck_->setChecked(true);
        cfPStateFidSpin_ = new QSpinBox(psBox); cfPStateFidSpin_->setObjectName(QStringLiteral("r9D06CfPStateFidSpin")); cfPStateFidSpin_->setRange(0, 4095); cfPStateFidSpin_->setValue(0x90);
        cfPStateDidSpin_ = new QSpinBox(psBox); cfPStateDidSpin_->setObjectName(QStringLiteral("r9D06CfPStateDidSpin")); cfPStateDidSpin_->setRange(1, 63); cfPStateDidSpin_->setValue(8);
        cfPStateVidSpin_ = new QSpinBox(psBox); cfPStateVidSpin_->setObjectName(QStringLiteral("r9D06CfPStateVidSpin")); cfPStateVidSpin_->setRange(0, 511); cfPStateVidSpin_->setValue(0x40);
        cfPStateFreqMhzSpin_ = new QSpinBox(psBox); cfPStateFreqMhzSpin_->setObjectName(QStringLiteral("r9D06CfPStateFreqMhzSpin")); cfPStateFreqMhzSpin_->setRange(0, 20475); cfPStateFreqMhzSpin_->setValue(0); cfPStateFreqMhzSpin_->setSpecialValueText(QStringLiteral("Use FID/DID"));
        cfPStateVidMvSpin_ = new QSpinBox(psBox); cfPStateVidMvSpin_->setObjectName(QStringLiteral("r9D06CfPStateVidMvSpin")); cfPStateVidMvSpin_->setRange(0, 1560); cfPStateVidMvSpin_->setValue(0); cfPStateVidMvSpin_->setSpecialValueText(QStringLiteral("Use Raw VID"));
        cfPStateIddSpin_ = new QSpinBox(psBox); cfPStateIddSpin_->setObjectName(QStringLiteral("r9D06CfPStateIddSpin")); cfPStateIddSpin_->setRange(-1, 255); cfPStateIddSpin_->setValue(-1); cfPStateIddSpin_->setSpecialValueText(QStringLiteral("Preserve (RMW)"));
        cfPStatePreviewLbl_ = new QLabel(QStringLiteral("Preview: RMW preserves [62:22]"), psBox); cfPStatePreviewLbl_->setObjectName(QStringLiteral("r9D06CfPStatePreviewLbl"));
        cfPStateCpbCheck_ = new QCheckBox(QStringLiteral("CPB Enable"), psBox); cfPStateCpbCheck_->setObjectName(QStringLiteral("r9D06CfPStateCpbCheck")); cfPStateCpbCheck_->setChecked(true);
        cfPStateApplyBtn_ = new QPushButton(QStringLiteral("Apply P-State"), psBox); cfPStateApplyBtn_->setObjectName(QStringLiteral("r9D06CfPStateApplyBtn"));
        pg->addWidget(new QLabel(QStringLiteral("Idx:"), psBox), 0, 0); pg->addWidget(cfPStateIdxSpin_, 0, 1);
        pg->addWidget(cfPStateEnableCheck_, 0, 2); pg->addWidget(cfPStateCpbCheck_, 0, 3);
        pg->addWidget(cfPStateApplyBtn_, 0, 4, 1, 2);
        pg->addWidget(new QLabel(QStringLiteral("FID:"), psBox), 1, 0); pg->addWidget(cfPStateFidSpin_, 1, 1);
        pg->addWidget(new QLabel(QStringLiteral("DID:"), psBox), 1, 2); pg->addWidget(cfPStateDidSpin_, 1, 3);
        pg->addWidget(new QLabel(QStringLiteral("VID (raw):"), psBox), 1, 4); pg->addWidget(cfPStateVidSpin_, 1, 5);
        pg->addWidget(new QLabel(QStringLiteral("Target MHz:"), psBox), 2, 0); pg->addWidget(cfPStateFreqMhzSpin_, 2, 1);
        pg->addWidget(new QLabel(QStringLiteral("Target mV:"), psBox), 2, 2); pg->addWidget(cfPStateVidMvSpin_, 2, 3);
        pg->addWidget(new QLabel(QStringLiteral("IDD:"), psBox), 2, 4); pg->addWidget(cfPStateIddSpin_, 2, 5);
        pg->addWidget(cfPStatePreviewLbl_, 3, 0, 1, 6);
        v->addWidget(psBox);

        auto *smuioBox = new QGroupBox(QStringLiteral("SMUIO PCI Bitfield Write"), w);
        auto *ug = new QGridLayout(smuioBox);
        cfSmuioBusSpin_ = new QSpinBox(smuioBox); cfSmuioBusSpin_->setObjectName(QStringLiteral("r9D06CfSmuioBusSpin")); cfSmuioBusSpin_->setRange(0, 255);
        cfSmuioDevSpin_ = new QSpinBox(smuioBox); cfSmuioDevSpin_->setObjectName(QStringLiteral("r9D06CfSmuioDevSpin")); cfSmuioDevSpin_->setRange(0, 31);
        cfSmuioFnSpin_ = new QSpinBox(smuioBox); cfSmuioFnSpin_->setObjectName(QStringLiteral("r9D06CfSmuioFnSpin")); cfSmuioFnSpin_->setRange(0, 7);
        cfSmuioOffEdit_ = new QLineEdit(QStringLiteral("0x00"), smuioBox); cfSmuioOffEdit_->setObjectName(QStringLiteral("r9D06CfSmuioOffEdit"));
        cfSmuioBitPosSpin_ = new QSpinBox(smuioBox); cfSmuioBitPosSpin_->setObjectName(QStringLiteral("r9D06CfSmuioBitPosSpin")); cfSmuioBitPosSpin_->setRange(0, 31);
        cfSmuioBitWidthSpin_ = new QSpinBox(smuioBox); cfSmuioBitWidthSpin_->setObjectName(QStringLiteral("r9D06CfSmuioBitWidthSpin")); cfSmuioBitWidthSpin_->setRange(1, 32); cfSmuioBitWidthSpin_->setValue(4);
        cfSmuioValEdit_ = new QLineEdit(QStringLiteral("1"), smuioBox); cfSmuioValEdit_->setObjectName(QStringLiteral("r9D06CfSmuioValEdit"));
        cfSmuioApplyBtn_ = new QPushButton(QStringLiteral("Write SMUIO Field"), smuioBox); cfSmuioApplyBtn_->setObjectName(QStringLiteral("r9D06CfSmuioApplyBtn"));
        ug->addWidget(new QLabel(QStringLiteral("B/D/F:"), smuioBox), 0, 0);
        ug->addWidget(cfSmuioBusSpin_, 0, 1); ug->addWidget(cfSmuioDevSpin_, 0, 2); ug->addWidget(cfSmuioFnSpin_, 0, 3);
        ug->addWidget(new QLabel(QStringLiteral("Off(hex):"), smuioBox), 0, 4); ug->addWidget(cfSmuioOffEdit_, 0, 5);
        ug->addWidget(new QLabel(QStringLiteral("BitPos/W:"), smuioBox), 1, 0);
        ug->addWidget(cfSmuioBitPosSpin_, 1, 1); ug->addWidget(cfSmuioBitWidthSpin_, 1, 2);
        ug->addWidget(new QLabel(QStringLiteral("Val(dec):"), smuioBox), 1, 3); ug->addWidget(cfSmuioValEdit_, 1, 4);
        ug->addWidget(cfSmuioApplyBtn_, 1, 5);
        v->addWidget(smuioBox);

        auto *smbBox = new QGroupBox(QStringLiteral("CPU SMBus Port 0/1 & Legacy ASUS DRAM Voltage"), w);
        auto *bg = new QGridLayout(smbBox);
        cfSmbPortCombo_ = new QComboBox(smbBox); cfSmbPortCombo_->setObjectName(QStringLiteral("r9D06CfSmbPortCombo"));
        cfSmbPortCombo_->addItem(QStringLiteral("Port 0"), 0);
        cfSmbPortCombo_->addItem(QStringLiteral("Port 1"), 1);
        cfSmbWriteCheck_ = new QCheckBox(QStringLiteral("Write"), smbBox); cfSmbWriteCheck_->setObjectName(QStringLiteral("r9D06CfSmbWriteCheck"));
        cfSmbAddrEdit_ = new QLineEdit(QStringLiteral("0x30"), smbBox); cfSmbAddrEdit_->setObjectName(QStringLiteral("r9D06CfSmbAddrEdit"));
        cfSmbRegEdit_ = new QLineEdit(QStringLiteral("0x01"), smbBox); cfSmbRegEdit_->setObjectName(QStringLiteral("r9D06CfSmbRegEdit"));
        cfSmbValEdit_ = new QLineEdit(QStringLiteral("0x00"), smbBox); cfSmbValEdit_->setObjectName(QStringLiteral("r9D06CfSmbValEdit"));
        cfSmbExecBtn_ = new QPushButton(QStringLiteral("Execute SMBus Op"), smbBox); cfSmbExecBtn_->setObjectName(QStringLiteral("r9D06CfSmbExecBtn"));

        cfAsusDramRailCombo_ = new QComboBox(smbBox); cfAsusDramRailCombo_->setObjectName(QStringLiteral("r9D06CfAsusDramRailCombo"));
        cfAsusDramRailCombo_->addItem(QStringLiteral("0: Crosshair VIII (0x22:03)"), 0);
        cfAsusDramRailCombo_->addItem(QStringLiteral("1: Zenith II AB (0x28:03)"), 1);
        cfAsusDramRailCombo_->addItem(QStringLiteral("2: Zenith II CD (0x22:02)"), 2);
        cfAsusDramMvSpin_ = new QSpinBox(smbBox); cfAsusDramMvSpin_->setObjectName(QStringLiteral("r9D06CfAsusDramMvSpin")); cfAsusDramMvSpin_->setRange(500, 2200); cfAsusDramMvSpin_->setValue(1350);
        cfAsusDramApplyBtn_ = new QPushButton(QStringLiteral("Apply ASUS DRAM mV"), smbBox); cfAsusDramApplyBtn_->setObjectName(QStringLiteral("r9D06CfAsusDramApplyBtn"));

        bg->addWidget(cfSmbPortCombo_, 0, 0); bg->addWidget(cfSmbWriteCheck_, 0, 1);
        bg->addWidget(cfSmbAddrEdit_, 0, 2); bg->addWidget(cfSmbRegEdit_, 0, 3);
        bg->addWidget(cfSmbValEdit_, 0, 4); bg->addWidget(cfSmbExecBtn_, 0, 5);
        bg->addWidget(cfAsusDramRailCombo_, 1, 0, 1, 2);
        bg->addWidget(new QLabel(QStringLiteral("mV:"), smbBox), 1, 2); bg->addWidget(cfAsusDramMvSpin_, 1, 3);
        bg->addWidget(cfAsusDramApplyBtn_, 1, 4, 1, 2);
        v->addWidget(smbBox);
        v->addStretch(1);

        cpuFuncSubTabs_->addTab(wrapInScrollArea(w, cpuFuncSubTabs_), QStringLiteral("BCLK / PStates / SMBus"));
    }

    layout->addWidget(cpuFuncSubTabs_, 1);

    connect(cfApplyTdcBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::applyCpuFuncTdcThm);
    connect(cfApplyLimitsBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::applyCpuFuncLimits);
    connect(cfOcEnable3Btn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::applyCpuFuncOcEnable3);
    connect(cfReadImaxWarnBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::readCpuFuncImaxWarn);
    connect(cfApplyCoBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::applyCpuFuncCurveOpt);
    connect(cfApplyFmaxBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::applyCpuFuncFmax);
    connect(cfDynMemBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::toggleCpuFuncDynamicMem);
    connect(cfOneApplyBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::applyCpuFuncOneCoreValid);
    connect(cfSmnSendBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::sendCpuFuncSmnMailbox);
    connect(cfHotkeyBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::triggerCpuFuncHotkey);
    connect(cfPerfBiasPreviewBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::previewCpuFuncPerfBias);
    connect(cfPerfBiasApplyBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::applyCpuFuncPerfBias);
    connect(cfFlushX3dBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::flushCpuFuncX3dCache);
    connect(cfApplySkewBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::applyCpuFuncSkewRatios);
    connect(cfApplyCcxProfileBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::applyCpuFuncCcxProfile);
    connect(cfBclkReadBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::readCpuFuncFchBclk);
    connect(cfBclkApplyBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::applyCpuFuncFchBclk);
    connect(cfPStateApplyBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::applyCpuFuncPState);
    connect(cfPStateFreqMhzSpin_, static_cast<void (QSpinBox::*)(int)>(&QSpinBox::valueChanged), this, &R9D06AmdOcPanel::updatePStatePreview);
    connect(cfPStateVidMvSpin_, static_cast<void (QSpinBox::*)(int)>(&QSpinBox::valueChanged), this, &R9D06AmdOcPanel::updatePStatePreview);
    connect(cfSmuioApplyBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::applyCpuFuncSmuio);
    connect(cfSmbExecBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::runCpuFuncSmbusOp);
    connect(cfAsusDramApplyBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::applyCpuFuncAsusDram);
    return page;
}

bool R9D06AmdOcPanel::applyCpuFuncLimits() {
    syncPlatformContextFromUi();
    core::PerCcxOcLimitsRequest req;
    req.hasPpt = cfLimPptCheck_->isChecked();
    req.pptW = static_cast<std::uint32_t>(cfLimPptSpin_->value());
    req.hasTdc = cfLimTdcCheck_->isChecked();
    req.tdcA = static_cast<std::uint32_t>(cfLimTdcSpin_->value());
    req.hasEdc = cfLimEdcCheck_->isChecked();
    req.edcA = static_cast<std::uint32_t>(cfLimEdcSpin_->value());
    req.hasThm = cfLimThmCheck_->isChecked();
    req.thmC = static_cast<std::uint32_t>(cfLimThmSpin_->value());
    req.hasFmax = cfLimFmaxCheck_->isChecked();
    req.fmaxMhz = static_cast<std::uint32_t>(cfLimFmaxSpin_->value());
    req.hasScalar = cfLimScalarCheck_->isChecked();
    req.scalar = static_cast<std::uint32_t>(cfLimScalarSpin_->value());
    if (!req.hasPpt && !req.hasTdc && !req.hasEdc && !req.hasThm && !req.hasFmax && !req.hasScalar) {
        setStatus(QStringLiteral("Select at least one OC limit field to apply."), -EINVAL);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Apply Per-CCX OC Limits"),
                      QStringLiteral("Write selected PPT/TDC/EDC/THM/Fmax/Scalar limits via AMD SMU?"))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("Per-CCX OC limits"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    const core::CpuFunctionsStatus st = core::applyPerCcxOcLimits(platformCtx_, req, activeSmu());
    if (st.error != 0) {
        setStatus(QStringLiteral("OC limits write failed (errno=%1) %2").arg(st.error).arg(QString::fromStdString(st.dialogBody)), st.error);
        return false;
    }
    QStringList actions;
    for (std::size_t i = 0; i < st.appliedActions.size(); ++i) {
        actions.push_back(QString::fromStdString(st.appliedActions[i]));
    }
    setStatus(QStringLiteral("Applied OC limits: %1").arg(actions.isEmpty() ? QStringLiteral("ok") : actions.join(QStringLiteral(", "))), 0);
    return true;
}

bool R9D06AmdOcPanel::applyCpuFuncOcEnable3() {
    syncPlatformContextFromUi();
    if (!confirmWrite(QStringLiteral("Apply OC Enable3 (Disable/Exit OC)"),
                      QStringLiteral("Dispatch platform OC Enable3 mailbox command via AMD SMU?"))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("OC Enable3"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    const core::CpuFunctionsStatus st = core::applyPerCcxOcEnable3(platformCtx_, activeSmu());
    if (st.error != 0) {
        setStatus(QStringLiteral("OC Enable3 failed (errno=%1) %2").arg(st.error).arg(QString::fromStdString(st.dialogBody)), st.error);
        return false;
    }
    QStringList actions;
    for (std::size_t i = 0; i < st.appliedActions.size(); ++i) {
        actions.push_back(QString::fromStdString(st.appliedActions[i]));
    }
    setStatus(QStringLiteral("Applied OC Enable3: %1").arg(actions.isEmpty() ? QStringLiteral("ok") : actions.join(QStringLiteral(", "))), 0);
    return true;
}

bool R9D06AmdOcPanel::readCpuFuncImaxWarn() {
    syncPlatformContextFromUi();
    core::R8SmbusI2cTransport *ecSmb = ctx_.transports.ecSmbus ? ctx_.transports.ecSmbus.get() : ctx_.transports.mbSmb.get();
    if (!ecSmb) {
        setStatus(QStringLiteral("IMax rail warn unavailable: no EC-SMBus transport attached."), -ENODEV);
        return false;
    }
    std::uint64_t vrmType = 0;
    std::uint64_t addr = 0;
    if (!parseHexU64Strict(cfImaxVrmTypeEdit_->text(), vrmType, 0xffffu) ||
        !parseHexU64Strict(cfImaxAddrEdit_->text(), addr, 0xffu)) {
        setStatus(QStringLiteral("Invalid hex VRM type or address for IMax warn read."), -EINVAL);
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("VRM IMax warn read"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    lastImaxWarn_ = core::readPerCcxOcImaxRailWarn(
        platformCtx_, static_cast<std::uint16_t>(vrmType), static_cast<std::uint8_t>(addr),
        *ecSmb, ctx_.transports.ec.get());
    if (lastImaxWarn_.error != 0) {
        setStatus(QStringLiteral("IMax warn read failed (errno=%1).").arg(lastImaxWarn_.error), lastImaxWarn_.error);
        return false;
    }
    if (cfImaxWarnLbl_) {
        if (!lastImaxWarn_.vrmSupported) {
            cfImaxWarnLbl_->setText(QStringLiteral("IMax Warn: VRM unsupported"));
        } else if (lastImaxWarn_.dualRail) {
            cfImaxWarnLbl_->setText(
                QStringLiteral("%1 (%2)=%3 A | Rail1 (%4)=%5 A | Primary=%6 A")
                    .arg(QString::fromStdString(lastImaxWarn_.rail0Label),
                         formatHex(lastImaxWarn_.rail0Addr, 2))
                    .arg(lastImaxWarn_.rail0WarnA, 0, 'f', 1)
                    .arg(formatHex(lastImaxWarn_.rail1Addr, 2))
                    .arg(lastImaxWarn_.rail1WarnA, 0, 'f', 1)
                    .arg(lastImaxWarn_.primaryWarnA, 0, 'f', 1));
        } else {
            cfImaxWarnLbl_->setText(
                QStringLiteral("IMax Warn (%1): %2 A")
                    .arg(formatHex(lastImaxWarn_.rail0Addr, 2))
                    .arg(lastImaxWarn_.rail0WarnA, 0, 'f', 1));
        }
    }
    setStatus(QStringLiteral("Read VRM IMax warn (%1).").arg(lastImaxWarn_.dualRail ? QStringLiteral("dual-rail") : QStringLiteral("single-rail")), 0);
    return true;
}

void R9D06AmdOcPanel::updatePStatePreview() {
    if (!cfPStatePreviewLbl_) return;
    syncPlatformContextFromUi();
    const bool isZen5 = platformCtx_.isGranite || platformCtx_.isShimada || platformCtx_.isGpt || platformCtx_.isStrixHalo;
    const int freqMhz = cfPStateFreqMhzSpin_ ? cfPStateFreqMhzSpin_->value() : 0;
    const int vidMv = cfPStateVidMvSpin_ ? cfPStateVidMvSpin_->value() : 0;
    QStringList parts;
    if (freqMhz > 0) {
        if (isZen5) {
            parts << QStringLiteral("Zen5 FID12=%1 (0x%2)").arg(freqMhz / 5).arg(freqMhz / 5, 0, 16);
        } else {
            parts << QStringLiteral("Pre-Zen5 FID8=%1, DID=8 (forced)").arg(freqMhz / 25);
        }
    } else {
        parts << QStringLiteral("Direct FID/DID");
    }
    if (vidMv > 0) {
        std::uint32_t code = 0;
        if (core::encodeAmdOcVidCode(platformCtx_, vidMv, executionMode(), code) == 0) {
            parts << QStringLiteral("Encoded VID=0x%1 (%2 mV)").arg(code, 0, 16).arg(vidMv);
        }
    } else {
        parts << QStringLiteral("Raw VID");
    }
    parts << QStringLiteral("RMW preserves [62:22], HWCR b21+b25 before PState");
    cfPStatePreviewLbl_->setText(QStringLiteral("Preview: ") + parts.join(QStringLiteral(" | ")));
}

bool R9D06AmdOcPanel::applyCpuFuncTdcThm() {
    syncPlatformContextFromUi();
    const bool isThm = cfThmPathCheck_->isChecked();
    const std::uint32_t val = static_cast<std::uint32_t>(cfTdcValueSpin_->value());
    if (!confirmWrite(QStringLiteral("Apply AMD TDC/THM"),
                      QStringLiteral("Write %1 limit = %2 via AMD SMU?").arg(isThm ? QStringLiteral("THM") : QStringLiteral("TDC")).arg(val))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("AMD TDC/THM write"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    const core::CpuFunctionsStatus st = core::applyPerCcxOcTdcThm(platformCtx_, isThm, val, activeSmu());
    if (st.error != 0) {
        setStatus(QStringLiteral("TDC/THM write failed (errno=%1) %2").arg(st.error).arg(QString::fromStdString(st.dialogBody)), st.error);
        return false;
    }
    QStringList actionTexts;
    for (std::size_t i = 0; i < st.appliedActions.size(); ++i) {
        actionTexts.push_back(QString::fromStdString(st.appliedActions[i]));
    }
    setStatus(QStringLiteral("Applied TDC/THM: %1").arg(actionTexts.isEmpty() ? QStringLiteral("ok") : actionTexts.join(QStringLiteral(", "))), 0);
    return true;
}

bool R9D06AmdOcPanel::applyCpuFuncCurveOpt() {
    syncPlatformContextFromUi();
    const bool perCore = cfCoPerCoreCheck_->isChecked();
    const int ccd = cfCoCcdSpin_->value();
    const int coreIdx = cfCoCoreSpin_->value();
    const int val = cfCoValueSpin_->value();
    if (!confirmWrite(QStringLiteral("Apply Curve Optimizer"),
                      QStringLiteral("Apply %1 Curve Optimizer value %2 (CCD=%3, Core=%4)?")
                          .arg(perCore ? QStringLiteral("per-core") : QStringLiteral("all-core"))
                          .arg(val).arg(ccd).arg(coreIdx))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("Curve Optimizer"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    const core::CpuFunctionsStatus st =
        core::applyPerCcxOcCurveOpt(platformCtx_, perCore, ccd, coreIdx, val, activeSmu());
    if (st.error != 0) {
        setStatus(QStringLiteral("Curve Optimizer write failed (errno=%1) %2").arg(st.error).arg(QString::fromStdString(st.dialogBody)), st.error);
        return false;
    }
    setStatus(QStringLiteral("Applied Curve Optimizer: %1").arg(st.appliedActions.empty() ? QStringLiteral("ok") : QString::fromStdString(st.appliedActions.front())), 0);
    return true;
}

bool R9D06AmdOcPanel::applyCpuFuncFmax() {
    syncPlatformContextFromUi();
    const std::uint32_t offset = static_cast<std::uint32_t>(cfFmaxSpin_->value());
    if (!confirmWrite(QStringLiteral("Apply PBO Fmax Offset"),
                      QStringLiteral("Apply PBO Fmax offset +%1 MHz via SMU?").arg(offset))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("PBO Fmax offset"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    const core::CpuFunctionsStatus st = core::applyPerCcxOcFmax(platformCtx_, offset, activeSmu());
    if (st.error != 0) {
        setStatus(QStringLiteral("PBO Fmax write failed (errno=%1).").arg(st.error), st.error);
        return false;
    }
    setStatus(QStringLiteral("Applied PBO Fmax offset +%1 MHz.").arg(offset), 0);
    return true;
}

bool R9D06AmdOcPanel::toggleCpuFuncDynamicMem() {
    if (!confirmWrite(QStringLiteral("Toggle Dynamic Memory"),
                      QStringLiteral("Toggle AMD dynamic memory state to %1?")
                          .arg(dynamicMemState_ ? QStringLiteral("OFF") : QStringLiteral("ON")))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("Dynamic Memory toggle"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    const core::CpuFunctionsStatus st = core::toggleCpuFunctionsDynamicMem(dynamicMemState_, activeSmu());
    if (st.error != 0) {
        setStatus(QStringLiteral("Dynamic memory toggle failed (errno=%1).").arg(st.error), st.error);
        return false;
    }
    cfDynMemLbl_->setText(dynamicMemState_ ? QStringLiteral("Dynamic Mem: ON") : QStringLiteral("Dynamic Mem: OFF"));
    setStatus(QStringLiteral("Dynamic memory toggled to %1.").arg(dynamicMemState_ ? QStringLiteral("ON") : QStringLiteral("OFF")), 0);
    return true;
}

bool R9D06AmdOcPanel::applyCpuFuncOneCoreValid() {
    const int ccd = cfOneCcdSpin_->value();
    const int ccx = cfOneCcxSpin_->value();
    const int coreIdx = cfOneCoreSpin_->value();
    const int freqMhz = cfOneFreqSpin_->value();
    const bool setVid = cfOneSetVidCheck_->isChecked();
    const int vidMv = cfOneVidSpin_->value();
    if (!confirmWrite(QStringLiteral("Apply One Core Valid"),
                      QStringLiteral("Set CCD %1 CCX %2 Core %3 to %4 MHz (setVid=%5, %6 mV)?")
                          .arg(ccd).arg(ccx).arg(coreIdx).arg(freqMhz)
                          .arg(setVid ? QStringLiteral("yes") : QStringLiteral("no")).arg(vidMv))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("One Core Valid"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    const core::CpuFunctionsStatus st =
        core::applyOneCoreValid(ccd, ccx, coreIdx, freqMhz, setVid, vidMv, activeSmu());
    if (st.error != 0) {
        setStatus(QStringLiteral("One Core Valid failed (errno=%1).").arg(st.error), st.error);
        return false;
    }
    setStatus(QStringLiteral("One Core Valid applied (%1 MHz).").arg(freqMhz), 0);
    return true;
}

bool R9D06AmdOcPanel::sendCpuFuncSmnMailbox() {
    const int subpanel = cfSmnSubpanelCombo_->currentIndex();
    const int comboIdx = cfSmnComboIdxSpin_->value();
    const QString customCmd = cfSmnCustomCmdEdit_->text().trimmed();
    std::uint64_t argVal = 0;
    if (!parseHexU64Strict(cfSmnArgEdit_->text(), argVal, std::numeric_limits<std::uint64_t>::max())) {
        setStatus(QStringLiteral("Invalid hex SMN mailbox argument."), -EINVAL);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Send SMN Mailbox Command"),
                      QStringLiteral("Issue SMN mailbox subpanel=%1 idx=%2 cmd='%3' arg=%4?")
                          .arg(subpanel).arg(comboIdx).arg(customCmd, formatHex(argVal, 8)))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("SMN mailbox"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    const core::CpuFunctionsStatus st = core::applySmnMailbox(
        subpanel,
        comboIdx,
        customCmd.toStdString(),
        argVal,
        cfSmnFlagCheck_->isChecked(),
        cfSmnCcdSpin_->value(),
        cfSmnCcxSpin_->value(),
        cfSmnCoreSpin_->value(),
        activeSmu(),
        executionMode());
    cfSmnReplyLbl_->setText(QStringLiteral("Reply [%1]: %2")
                                .arg(QString::fromStdString(st.dialogTitle),
                                     QString::fromStdString(st.dialogBody)));
    if (st.error != 0) {
        setStatus(QStringLiteral("SMN mailbox error (errno=%1): %2").arg(st.error).arg(QString::fromStdString(st.dialogBody)), st.error);
        return false;
    }
    setStatus(QStringLiteral("SMN mailbox sent: %1").arg(st.appliedActions.empty() ? QStringLiteral("ok") : QString::fromStdString(st.appliedActions.front())), 0);
    return true;
}

bool R9D06AmdOcPanel::triggerCpuFuncHotkey() {
    const int idx = cfHotkeyCombo_->currentIndex();
    const core::AmdHotkeyId hk = (idx == 0) ? core::AmdHotkeyId::AltA
                               : (idx == 1) ? core::AmdHotkeyId::AltB
                                            : core::AmdHotkeyId::AltC;
    const int mhz = cfHotkeyMhzSpin_->value();
    if (!confirmWrite(QStringLiteral("Trigger Frequency Hotkey"),
                      QStringLiteral("Apply hotkey %1 target frequency %2 MHz?").arg(cfHotkeyCombo_->currentText()).arg(mhz))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("frequency hotkey"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    const core::CpuFunctionsStatus st = core::triggerAmdHotkey(hk, mhz, activeSmu(), executionMode());
    if (st.error != 0) {
        setStatus(QStringLiteral("Hotkey frequency write failed (errno=%1).").arg(st.error), st.error);
        return false;
    }
    setStatus(QStringLiteral("Hotkey executed: %1%2")
                  .arg(st.appliedActions.empty() ? QStringLiteral("ok") : QString::fromStdString(st.appliedActions.front()),
                       st.legacyQuirkWitnessed ? QStringLiteral(" (Linux no-op quirk witnessed)") : QString()),
              0);
    return true;
}

void R9D06AmdOcPanel::previewCpuFuncPerfBias() {
    syncPlatformContextFromUi();
    const int idx = std::max(0, std::min(15, cfPerfBiasCombo_->currentIndex()));
    bool needsFlush = false;
    const std::vector<core::PerfBiasMsrWrite> seq =
        core::perfBiasMsrSequence(platformCtx_, kPerfBiasChoices[idx].preset, needsFlush, executionMode());
    cfPerfBiasTable_->setRowCount(0);
    for (std::size_t i = 0; i < seq.size(); ++i) {
        QStringList cells;
        cells << formatHex(seq[i].msr, 8)
              << formatHex(seq[i].value, 16)
              << (needsFlush ? QStringLiteral("wrapped by flush_cache_x3d") : QStringLiteral("direct MSR"));
        setTableRow(cfPerfBiasTable_, static_cast<int>(i), cells);
    }
    setStatus(QStringLiteral("Previewed Perf Bias '%1': %2 MSRs/CPU, X3D flush=%3 (read-only).")
                  .arg(QString::fromLatin1(kPerfBiasChoices[idx].label))
                  .arg(seq.size())
                  .arg(needsFlush ? QStringLiteral("yes") : QStringLiteral("no")),
              0);
}

bool R9D06AmdOcPanel::applyCpuFuncPerfBias() {
    syncPlatformContextFromUi();
    if (!ctx_.transports.hasLowLevel()) {
        setStatus(QStringLiteral("Cannot apply Perf Bias: no low-level MSR bus attached."), -ENODEV);
        return false;
    }
    const int idx = std::max(0, std::min(15, cfPerfBiasCombo_->currentIndex()));
    if (!confirmWrite(QStringLiteral("Apply AMD Perf Bias Preset"),
                      QStringLiteral("Write MSR sequence for Perf Bias '%1' across %2 logical CPUs?")
                          .arg(QString::fromLatin1(kPerfBiasChoices[idx].label))
                          .arg(platformCtx_.logicalCpus))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("Perf Bias preset"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    const core::CpuFunctionsStatus st = core::applyPerfBiasPreset(
        platformCtx_,
        kPerfBiasChoices[idx].preset,
        *ctx_.transports.lowLevel,
        activeSmu(),
        executionMode());
    if (st.error != 0) {
        setStatus(QStringLiteral("Perf Bias apply failed (errno=%1).").arg(st.error), st.error);
        return false;
    }
    previewCpuFuncPerfBias();
    setStatus(QStringLiteral("Applied Perf Bias '%1' (%2).")
                  .arg(QString::fromLatin1(kPerfBiasChoices[idx].label),
                       QString::fromStdString(st.dialogBody)),
              0);
    return true;
}

bool R9D06AmdOcPanel::flushCpuFuncX3dCache() {
    if (!cfFlushX3dWordsSpin_) {
        setStatus(QStringLiteral("X3D cache flush control unavailable."), -EINVAL);
        return false;
    }
    const std::size_t words = static_cast<std::size_t>(cfFlushX3dWordsSpin_->value());
    std::int32_t checksum = 0;
    const int rc = core::flushCacheX3dBounded(words, executionMode(), checksum);
    if (rc != 0) {
        setStatus(QStringLiteral("X3D cache flush failed (words=%1, errno=%2).")
                      .arg(static_cast<qulonglong>(words)).arg(rc),
                  rc);
        return false;
    }
    const double mib = (static_cast<double>(words) * 8.0) / (1024.0 * 1024.0);
    const QString chkHex = formatHex(static_cast<std::uint32_t>(checksum), 8);
    if (cfFlushX3dLbl_) {
        cfFlushX3dLbl_->setText(
            QStringLiteral("Flushed %1 words (%2 MiB) | checksum=%3")
                .arg(static_cast<qulonglong>(words))
                .arg(mib, 0, 'f', 2)
                .arg(chkHex));
    }
    setStatus(QStringLiteral("Flushed X3D cache: %1 words (%2 MiB), checksum=%3.")
                  .arg(static_cast<qulonglong>(words))
                  .arg(mib, 0, 'f', 2)
                  .arg(chkHex),
              0);
    return true;
}

bool R9D06AmdOcPanel::applyCpuFuncSkewRatios() {
    syncPlatformContextFromUi();
    std::array<int, 4> quads{{0, 0, 0, 0}};
    for (std::size_t i = 0; i < 4u; ++i) {
        quads[i] = cfSkewSpins_[i]->value();
    }
    if (!confirmWrite(QStringLiteral("Apply Quadrant Skew Ratios"),
                      QStringLiteral("Apply quadrant MHz [%1, %2, %3, %4] across %5 CCXs?")
                          .arg(quads[0]).arg(quads[1]).arg(quads[2]).arg(quads[3])
                          .arg(platformCtx_.ccxCount))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("quadrant skew ratios"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    const core::CpuFunctionsStatus st =
        core::applyQuadrantSkewRatios(quads, platformCtx_.ccxCount, activeSmu());
    if (st.error != 0) {
        setStatus(QStringLiteral("Quadrant skew apply failed (errno=%1).").arg(st.error), st.error);
        return false;
    }
    setStatus(QStringLiteral("Applied quadrant skew ratios (%1 CCX writes).").arg(st.appliedActions.size()), 0);
    return true;
}

bool R9D06AmdOcPanel::applyCpuFuncCcxProfile() {
    const QStringList rawLines = splitNonEmpty(cfCcxProfileEdit_->toPlainText(), QLatin1Char('\n'));
    std::vector<std::string> lines;
    lines.reserve(static_cast<std::size_t>(rawLines.size()));
    for (int i = 0; i < rawLines.size(); ++i) {
        lines.push_back(rawLines.at(i).toStdString());
    }
    std::array<int, 16> ccxMhz{{}};
    const int prc = core::parseCcxProfileLines(lines, executionMode(), ccxMhz);
    if (prc != 0) {
        setStatus(QStringLiteral("Invalid 16-CCX profile lines (errno=%1).").arg(prc), prc);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Apply 16-CCX Profile"),
                      QStringLiteral("Write non-zero per-CCX frequencies via SMU?"))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("16-CCX profile"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    const core::CpuFunctionsStatus st = core::applyCcxProfile(ccxMhz, activeSmu(), executionMode());
    if (st.error != 0) {
        setStatus(QStringLiteral("CCX profile apply failed (errno=%1).").arg(st.error), st.error);
        return false;
    }
    setStatus(QStringLiteral("Applied 16-CCX profile (%1 writes%2).")
                  .arg(st.appliedActions.size())
                  .arg(st.legacyQuirkWitnessed ? QStringLiteral(", ccx0 double-write quirk witnessed") : QString()),
              0);
    return true;
}

bool R9D06AmdOcPanel::readCpuFuncFchBclk() {
    syncPlatformContextFromUi();
    if (!ctx_.transports.hasLowLevel()) {
        setStatus(QStringLiteral("Cannot read FCH BCLK: no low-level bus attached."), -ENODEV);
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("FCH BCLK read"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    const int backend = cfBclkBackendCombo_->currentIndex();
    double mhz = 0.0;
    const int rc = core::readFchBclk(
        backend, *ctx_.transports.lowLevel, ctx_.transports.ecSmbus.get(),
        executionMode(), mhz, platformCtx_.logicalCpus);
    if (rc != 0) {
        setStatus(QStringLiteral("FCH BCLK read failed (errno=%1).").arg(rc), rc);
        return false;
    }
    cfBclkCurrentSpin_->setValue(mhz);
    setStatus(QStringLiteral("Read FCH BCLK (backend %1): %2 MHz.").arg(backend).arg(mhz, 0, 'f', 2), 0);
    return true;
}

bool R9D06AmdOcPanel::applyCpuFuncFchBclk() {
    syncPlatformContextFromUi();
    if (!ctx_.transports.hasLowLevel()) {
        setStatus(QStringLiteral("Cannot apply FCH BCLK: no low-level bus attached."), -ENODEV);
        return false;
    }
    const int backend = cfBclkBackendCombo_->currentIndex();
    const double target = cfBclkTargetSpin_->value();
    const double current = cfBclkCurrentSpin_->value();
    if (!confirmWrite(QStringLiteral("Apply FCH BCLK"),
                      QStringLiteral("Program FCH BCLK backend %1 from %2 MHz to %3 MHz?")
                          .arg(backend).arg(current, 0, 'f', 2).arg(target, 0, 'f', 2))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("FCH BCLK write"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    const core::CpuFunctionsStatus st = core::applyFchBclk(
        backend,
        target,
        current,
        *ctx_.transports.lowLevel,
        ctx_.transports.ec.get(),
        ctx_.transports.ecSmbus.get(),
        executionMode(),
        platformCtx_.logicalCpus);
    if (st.error != 0) {
        setStatus(QStringLiteral("FCH BCLK write failed (errno=%1).").arg(st.error), st.error);
        return false;
    }
    setStatus(QStringLiteral("Applied FCH BCLK %1 MHz (backend %2).").arg(target, 0, 'f', 2).arg(backend), 0);
    return true;
}

bool R9D06AmdOcPanel::applyCpuFuncPState() {
    syncPlatformContextFromUi();
    if (!ctx_.transports.hasLowLevel()) {
        setStatus(QStringLiteral("Cannot apply P-State: no low-level MSR bus attached."), -ENODEV);
        return false;
    }
    core::AmdPStateConfig cfg;
    cfg.pstateIndex = static_cast<unsigned>(cfPStateIdxSpin_->value());
    cfg.enable = cfPStateEnableCheck_->isChecked();
    cfg.fid = static_cast<std::uint16_t>(cfPStateFidSpin_->value());
    cfg.did = static_cast<std::uint8_t>(cfPStateDidSpin_->value());
    cfg.vid = static_cast<std::uint16_t>(cfPStateVidSpin_->value());
    cfg.targetFreqMhz = cfPStateFreqMhzSpin_ ? static_cast<std::uint32_t>(cfPStateFreqMhzSpin_->value()) : 0u;
    cfg.targetVidMv = cfPStateVidMvSpin_ ? static_cast<std::uint32_t>(cfPStateVidMvSpin_->value()) : 0u;
    cfg.iddValue = cfPStateIddSpin_ ? cfPStateIddSpin_->value() : -1;
    cfg.cpbEnable = cfPStateCpbCheck_->isChecked();
    updatePStatePreview();
    if (!confirmWrite(QStringLiteral("Write AMD P-State MSR"),
                      QStringLiteral("Write P%1 (FID=%2, DID=%3, VID=%4, TargetMHz=%5, TargetmV=%6, CPB=%7) across %8 logical CPUs?")
                          .arg(cfg.pstateIndex).arg(cfg.fid).arg(cfg.did).arg(cfg.vid)
                          .arg(cfg.targetFreqMhz).arg(cfg.targetVidMv)
                          .arg(cfg.cpbEnable ? QStringLiteral("on") : QStringLiteral("off"))
                          .arg(platformCtx_.logicalCpus))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("AMD P-State MSR write"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    const core::CpuFunctionsStatus st = core::applyAmdPState(platformCtx_, cfg, *ctx_.transports.lowLevel);
    if (st.error != 0) {
        setStatus(QStringLiteral("P-State MSR write failed (errno=%1).").arg(st.error), st.error);
        return false;
    }
    setStatus(QStringLiteral("Applied P%1 MSR + HWCR lock_tsc/CPB across %2 CPUs.").arg(cfg.pstateIndex).arg(platformCtx_.logicalCpus), 0);
    return true;
}

bool R9D06AmdOcPanel::applyCpuFuncSmuio() {
    if (!ctx_.transports.hasLowLevel()) {
        setStatus(QStringLiteral("Cannot write SMUIO PCI field: no low-level bus attached."), -ENODEV);
        return false;
    }
    std::uint64_t regOff = 0;
    if (!parseHexU64Strict(cfSmuioOffEdit_->text(), regOff, 0xfffu)) {
        setStatus(QStringLiteral("Invalid hex PCI offset for SMUIO."), -EINVAL);
        return false;
    }
    const unsigned b = static_cast<unsigned>(cfSmuioBusSpin_->value());
    const unsigned d = static_cast<unsigned>(cfSmuioDevSpin_->value());
    const unsigned f = static_cast<unsigned>(cfSmuioFnSpin_->value());
    const unsigned bitPos = static_cast<unsigned>(cfSmuioBitPosSpin_->value());
    const unsigned bitWidth = static_cast<unsigned>(cfSmuioBitWidthSpin_->value());
    const QString valText = cfSmuioValEdit_->text().trimmed();
    if (!confirmWrite(QStringLiteral("Write SMUIO PCI Field"),
                      QStringLiteral("RMW PCI %1:%2.%3 offset %4 bits [%5..%6] = %7?")
                          .arg(b).arg(d).arg(f).arg(formatHex(regOff, 3))
                          .arg(bitPos).arg(bitPos + bitWidth - 1u).arg(valText))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("SMUIO PCI bitfield write"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    const core::CpuFunctionsStatus st = core::applySmuioField(
        valText.toStdString(), b, d, f, static_cast<std::uint16_t>(regOff), bitPos, bitWidth, *ctx_.transports.lowLevel);
    if (st.error != 0) {
        setStatus(QStringLiteral("SMUIO write failed (errno=%1) %2").arg(st.error).arg(QString::fromStdString(st.dialogBody)), st.error);
        return false;
    }
    setStatus(QStringLiteral("SMUIO PCI bitfield applied."), 0);
    return true;
}

bool R9D06AmdOcPanel::runCpuFuncSmbusOp() {
    syncPlatformContextFromUi();
    std::uint64_t addr = 0;
    std::uint64_t reg = 0;
    std::uint64_t val = 0;
    if (!parseHexU64Strict(cfSmbAddrEdit_->text(), addr, 0xffu) ||
        !parseHexU64Strict(cfSmbRegEdit_->text(), reg, 0xffu)) {
        setStatus(QStringLiteral("Invalid hex SMBus address or register."), -EINVAL);
        return false;
    }
    const bool isWrite = cfSmbWriteCheck_->isChecked();
    if (isWrite) {
        if (!parseHexU64Strict(cfSmbValEdit_->text(), val, 0xffu)) {
            setStatus(QStringLiteral("Invalid hex SMBus byte value."), -EINVAL);
            return false;
        }
        if (!confirmWrite(QStringLiteral("CPU SMBus Byte Write"),
                          QStringLiteral("Write port %1 addr=%2 reg=%3 val=%4?")
                              .arg(cfSmbPortCombo_->currentIndex())
                              .arg(formatHex(addr, 2), formatHex(reg, 2), formatHex(val, 2)))) {
            return false;
        }
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("CPU SMBus op"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    core::R8SmbusI2cTransport *smb0 = nullptr;
    if (platformCtx_.isAmd) {
        if (ctx_.transports.i2cDev) {
            const core::R8BusProbeStatus st =
                ctx_.transports.i2cDev->probeAddress(static_cast<std::uint8_t>(addr));
            if (st == core::R8BusProbeStatus::Hit || st == core::R8BusProbeStatus::Miss) {
                smb0 = ctx_.transports.i2cDev.get();
            }
        }
        if (!smb0 && core::ensureAmdFchSmb(ctx_.transports) && ctx_.transports.amdFchSmb) {
            smb0 = ctx_.transports.amdFchSmb.get();
        }
    }
    if (!smb0) {
        smb0 = ctx_.transports.mbSmb ? ctx_.transports.mbSmb.get() : ctx_.transports.ecSmbus.get();
    }
    core::R8SmbusI2cTransport *smb1 = ctx_.transports.ecSmbus ? ctx_.transports.ecSmbus.get() : smb0;
    if (!smb0 || !smb1) {
        setStatus(QStringLiteral("CPU SMBus unavailable: no SMBus transport attached."), -ENODEV);
        return false;
    }
    std::uint8_t byteVal = static_cast<std::uint8_t>(val);
    const core::CpuFunctionsStatus st = core::applyCpuSmbusPortOp(
        cfSmbPortCombo_->currentIndex(), isWrite,
        static_cast<std::uint8_t>(addr), static_cast<std::uint8_t>(reg),
        byteVal, *smb0, *smb1, executionMode());
    if (st.error != 0) {
        setStatus(QStringLiteral("CPU SMBus op failed (errno=%1).").arg(st.error), st.error);
        return false;
    }
    cfSmbValEdit_->setText(formatHex(byteVal, 2));
    setStatus(QStringLiteral("CPU SMBus %1 succeeded: %2")
                  .arg(isWrite ? QStringLiteral("write") : QStringLiteral("read"), formatHex(byteVal, 2)),
              0);
    return true;
}

bool R9D06AmdOcPanel::applyCpuFuncAsusDram() {
    syncPlatformContextFromUi();
    const int railKind = cfAsusDramRailCombo_->currentIndex();
    const std::uint32_t mv = static_cast<std::uint32_t>(cfAsusDramMvSpin_->value());
    const std::uint8_t encoded = core::encodeAsusAmdDramVoltageMv(mv);
    if (!confirmWrite(QStringLiteral("Apply Legacy ASUS DRAM Voltage"),
                      QStringLiteral("Write %1 mV (encoded %2) to rail %3?")
                          .arg(mv).arg(formatHex(encoded, 2), cfAsusDramRailCombo_->currentText()))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("ASUS AMD DRAM voltage write"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    core::R8SmbusI2cTransport *smb0 = nullptr;
    if (platformCtx_.isAmd) {
        const std::uint8_t probeAddr = (railKind == 1) ? 0x28u : 0x22u;
        if (ctx_.transports.i2cDev) {
            const core::R8BusProbeStatus st = ctx_.transports.i2cDev->probeAddress(probeAddr);
            if (st == core::R8BusProbeStatus::Hit || st == core::R8BusProbeStatus::Miss) {
                smb0 = ctx_.transports.i2cDev.get();
            }
        }
        if (!smb0 && core::ensureAmdFchSmb(ctx_.transports) && ctx_.transports.amdFchSmb) {
            smb0 = ctx_.transports.amdFchSmb.get();
        }
    }
    if (!smb0) {
        smb0 = ctx_.transports.mbSmb ? ctx_.transports.mbSmb.get() : ctx_.transports.ecSmbus.get();
    }
    if (!smb0) {
        setStatus(QStringLiteral("Legacy ASUS DRAM voltage unavailable: no SMBus transport attached."), -ENODEV);
        return false;
    }
    const core::CpuFunctionsStatus st = core::applyLegacyAsusDramMv(railKind, mv, *smb0);
    if (st.error != 0) {
        setStatus(QStringLiteral("ASUS DRAM voltage write failed (errno=%1): %2")
                      .arg(st.error).arg(QString::fromStdString(st.dialogBody)),
                  st.error);
        return false;
    }
    setStatus(QStringLiteral("Applied ASUS DRAM %1 mV (%2).").arg(mv).arg(formatHex(encoded, 2)), 0);
    return true;
}

// ============================================================================
// Tab 3: percore-cppc (MSR 0xC0010064 & 0xC00102B3)
// ============================================================================

QWidget *R9D06AmdOcPanel::buildPercoreCppcTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("r9D06TabPercoreCppc"));
    auto *layout = new QVBoxLayout(page);

    auto *liveRow = new QHBoxLayout();
    liveRow->addWidget(new QLabel(QStringLiteral("CPU:"), page));
    cppcCpuSpin_ = new QSpinBox(page);
    cppcCpuSpin_->setObjectName(QStringLiteral("r9D06CppcCpuSpin"));
    cppcCpuSpin_->setRange(0, 511);
    cppcCpuSpin_->setValue(static_cast<int>(ctx_.initialCpu));
    liveRow->addWidget(cppcCpuSpin_);
    cppcReadBtn_ = new QPushButton(QStringLiteral("Read Live CPPC MSRs (0xC0010064 / 0xC00102B3)"), page);
    cppcReadBtn_->setObjectName(QStringLiteral("r9D06CppcReadBtn"));
    liveRow->addWidget(cppcReadBtn_);
    liveRow->addStretch(1);
    layout->addLayout(liveRow);

    auto *offBox = new QGroupBox(QStringLiteral("Offline Raw MSR Decode"), page);
    auto *oh = new QHBoxLayout(offBox);
    cppcP0MsrEdit_ = new QLineEdit(QStringLiteral("0x00000890"), offBox);
    cppcP0MsrEdit_->setObjectName(QStringLiteral("r9D06CppcP0MsrEdit"));
    cppcReqMsrEdit_ = new QLineEdit(QStringLiteral("0x00a6a6c8"), offBox);
    cppcReqMsrEdit_->setObjectName(QStringLiteral("r9D06CppcReqMsrEdit"));
    cppcOfflineZen5Check_ = new QCheckBox(QStringLiteral("Zen 5 / Granite (--zen5)"), offBox);
    cppcOfflineZen5Check_->setObjectName(QStringLiteral("r9D06CppcOfflineZen5Check"));
    cppcOfflineZen5Check_->setChecked(false);
    cppcDecodeOfflineBtn_ = new QPushButton(QStringLiteral("Decode Offline MSRs"), offBox);
    cppcDecodeOfflineBtn_->setObjectName(QStringLiteral("r9D06CppcDecodeOfflineBtn"));
    oh->addWidget(new QLabel(QStringLiteral("0xC0010064:"), offBox)); oh->addWidget(cppcP0MsrEdit_);
    oh->addWidget(new QLabel(QStringLiteral("0xC00102B3:"), offBox)); oh->addWidget(cppcReqMsrEdit_);
    oh->addWidget(cppcOfflineZen5Check_);
    oh->addWidget(cppcDecodeOfflineBtn_);
    layout->addWidget(offBox);

    auto *wrBox = new QGroupBox(QStringLiteral("Write Per-Core CPPC Request (MSR 0xC00102B3)"), page);
    auto *wg = new QGridLayout(wrBox);
    cppcUpdateMaxPerfCheck_ = new QCheckBox(QStringLiteral("Update MaxPerf"), wrBox);
    cppcUpdateMaxPerfCheck_->setObjectName(QStringLiteral("r9D06CppcUpdateMaxPerfCheck"));
    cppcUpdateMaxPerfCheck_->setChecked(true);
    cppcUseTargetMhzCheck_ = new QCheckBox(QStringLiteral("Use Target MHz -> MaxPerf"), wrBox);
    cppcUseTargetMhzCheck_->setObjectName(QStringLiteral("r9D06CppcUseTargetMhzCheck"));
    cppcUseTargetMhzCheck_->setChecked(false);
    cppcUpdateNomPerfCheck_ = new QCheckBox(QStringLiteral("Update NomPerf"), wrBox);
    cppcUpdateNomPerfCheck_->setObjectName(QStringLiteral("r9D06CppcUpdateNomPerfCheck"));
    cppcUpdateNomPerfCheck_->setChecked(true);
    cppcUpdateDesPerfCheck_ = new QCheckBox(QStringLiteral("Update DesPerf"), wrBox);
    cppcUpdateDesPerfCheck_->setObjectName(QStringLiteral("r9D06CppcUpdateDesPerfCheck"));
    cppcUpdateDesPerfCheck_->setChecked(true);
    cppcUpdateEppCheck_ = new QCheckBox(QStringLiteral("Update EPP"), wrBox);
    cppcUpdateEppCheck_->setObjectName(QStringLiteral("r9D06CppcUpdateEppCheck"));
    cppcUpdateEppCheck_->setChecked(true);

    cppcTargetMhzSpin_ = new QSpinBox(wrBox); cppcTargetMhzSpin_->setObjectName(QStringLiteral("r9D06CppcTargetMhzSpin")); cppcTargetMhzSpin_->setRange(0, 10000); cppcTargetMhzSpin_->setValue(4500);
    cppcMaxPerfSpin_ = new QSpinBox(wrBox); cppcMaxPerfSpin_->setObjectName(QStringLiteral("r9D06CppcMaxPerfSpin")); cppcMaxPerfSpin_->setRange(0, 255); cppcMaxPerfSpin_->setValue(200);
    cppcNomPerfSpin_ = new QSpinBox(wrBox); cppcNomPerfSpin_->setObjectName(QStringLiteral("r9D06CppcNomPerfSpin")); cppcNomPerfSpin_->setRange(0, 255); cppcNomPerfSpin_->setValue(166);
    cppcDesPerfSpin_ = new QSpinBox(wrBox); cppcDesPerfSpin_->setObjectName(QStringLiteral("r9D06CppcDesPerfSpin")); cppcDesPerfSpin_->setRange(0, 255); cppcDesPerfSpin_->setValue(166);
    cppcEppSpin_ = new QSpinBox(wrBox); cppcEppSpin_->setObjectName(QStringLiteral("r9D06CppcEppSpin")); cppcEppSpin_->setRange(0, 255); cppcEppSpin_->setValue(0);
    cppcWriteBtn_ = new QPushButton(QStringLiteral("Write CPPC MSR 0xC00102B3"), wrBox); cppcWriteBtn_->setObjectName(QStringLiteral("r9D06CppcWriteBtn"));
    wg->addWidget(cppcUseTargetMhzCheck_, 0, 0); wg->addWidget(cppcTargetMhzSpin_, 0, 1);
    wg->addWidget(cppcUpdateMaxPerfCheck_, 0, 2); wg->addWidget(cppcMaxPerfSpin_, 0, 3);
    wg->addWidget(cppcWriteBtn_, 0, 4, 1, 2);
    wg->addWidget(cppcUpdateNomPerfCheck_, 1, 0); wg->addWidget(cppcNomPerfSpin_, 1, 1);
    wg->addWidget(cppcUpdateDesPerfCheck_, 1, 2); wg->addWidget(cppcDesPerfSpin_, 1, 3);
    wg->addWidget(cppcUpdateEppCheck_, 1, 4); wg->addWidget(cppcEppSpin_, 1, 5);
    layout->addWidget(wrBox);

    cppcReadoutLbl_ = new QLabel(QStringLiteral("CPPC State: not read yet."), page);
    cppcReadoutLbl_->setObjectName(QStringLiteral("r9D06CppcReadoutLbl"));
    cppcReadoutLbl_->setWordWrap(true);
    cppcReadoutLbl_->setFrameShape(QFrame::StyledPanel);
    cppcReadoutLbl_->setMargin(6);
    layout->addWidget(cppcReadoutLbl_);
    layout->addStretch(1);

    connect(cppcReadBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::readPercoreCppcLive);
    connect(cppcDecodeOfflineBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::decodePercoreCppcOffline);
    connect(cppcWriteBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::writePercoreCppcLive);
    connect(cppcUpdateMaxPerfCheck_, &QCheckBox::toggled, this, &R9D06AmdOcPanel::updateCppcWriteFieldStates);
    connect(cppcUseTargetMhzCheck_, &QCheckBox::toggled, this, &R9D06AmdOcPanel::updateCppcWriteFieldStates);
    connect(cppcUpdateNomPerfCheck_, &QCheckBox::toggled, this, &R9D06AmdOcPanel::updateCppcWriteFieldStates);
    connect(cppcUpdateDesPerfCheck_, &QCheckBox::toggled, this, &R9D06AmdOcPanel::updateCppcWriteFieldStates);
    connect(cppcUpdateEppCheck_, &QCheckBox::toggled, this, &R9D06AmdOcPanel::updateCppcWriteFieldStates);
    updateCppcWriteFieldStates();
    return page;
}

void R9D06AmdOcPanel::updateCppcWriteFieldStates() {
    const bool updMax = cppcUpdateMaxPerfCheck_ && cppcUpdateMaxPerfCheck_->isChecked();
    const bool useMhz = updMax && cppcUseTargetMhzCheck_ && cppcUseTargetMhzCheck_->isChecked();
    if (cppcUseTargetMhzCheck_) cppcUseTargetMhzCheck_->setEnabled(updMax);
    if (cppcTargetMhzSpin_) cppcTargetMhzSpin_->setEnabled(useMhz);
    if (cppcMaxPerfSpin_) cppcMaxPerfSpin_->setEnabled(updMax && !useMhz);
    if (cppcNomPerfSpin_) cppcNomPerfSpin_->setEnabled(cppcUpdateNomPerfCheck_ && cppcUpdateNomPerfCheck_->isChecked());
    if (cppcDesPerfSpin_) cppcDesPerfSpin_->setEnabled(cppcUpdateDesPerfCheck_ && cppcUpdateDesPerfCheck_->isChecked());
    if (cppcEppSpin_) cppcEppSpin_->setEnabled(cppcUpdateEppCheck_ && cppcUpdateEppCheck_->isChecked());
}

bool R9D06AmdOcPanel::readPercoreCppcLive() {
    if (!ctx_.transports.hasLowLevel()) {
        setStatus(QStringLiteral("Live CPPC read unavailable: no low-level MSR bus attached."), -ENODEV);
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("per-core CPPC read"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    const unsigned cpu = static_cast<unsigned>(cppcCpuSpin_->value());
    core::PercoreCppcState st;
    const int rc = core::readPercoreCppc(cpu, *ctx_.transports.lowLevel, executionMode(), st);
    if (rc != 0) {
        setStatus(QStringLiteral("Per-core CPPC read failed on CPU %1 (errno=%2).").arg(cpu).arg(rc), rc);
        return false;
    }
    lastCppc_ = st;
    cppcTargetMhzSpin_->setValue(static_cast<int>(st.freqMhz));
    cppcMaxPerfSpin_->setValue(static_cast<int>(st.maxPerf));
    cppcNomPerfSpin_->setValue(static_cast<int>(st.nomPerf));
    cppcDesPerfSpin_->setValue(static_cast<int>(st.desPerf));
    cppcEppSpin_->setValue(static_cast<int>(st.epp));
    cppcReadoutLbl_->setText(
        QStringLiteral("CPU %1 | P0=%2 MHz | CPPC Max=%3 MHz | maxPerf=%4 nomPerf=%5 desPerf=%6 epp=%7 | dfs9Bug=%8")
            .arg(cpu).arg(st.p0FreqMhz).arg(st.freqMhz)
            .arg(st.maxPerf).arg(st.nomPerf).arg(st.desPerf).arg(st.epp)
            .arg(st.dfsEq9BugWitnessed ? QStringLiteral("true") : QStringLiteral("false")));
    setStatus(QStringLiteral("Read CPPC MSRs on CPU %1: %2 MHz.").arg(cpu).arg(st.freqMhz), 0);
    return true;
}

bool R9D06AmdOcPanel::decodePercoreCppcOffline() {
    syncPlatformContextFromUi();
    std::uint64_t p0Raw = 0;
    std::uint64_t reqRaw = 0;
    if (!parseHexU64Strict(cppcP0MsrEdit_->text(), p0Raw, std::numeric_limits<std::uint64_t>::max()) ||
        !parseHexU64Strict(cppcReqMsrEdit_->text(), reqRaw, std::numeric_limits<std::uint64_t>::max())) {
        setStatus(QStringLiteral("Invalid offline hex MSR value."), -EINVAL);
        return false;
    }
    const bool isZen5 = cppcOfflineZen5Check_
        ? cppcOfflineZen5Check_->isChecked()
        : isZen5PlatformContext(platformCtx_);
    core::PercoreCppcState st;
    const int rc = core::decodePState0FreqMhz(p0Raw, executionMode(), st.p0FreqMhz,
                                              &st.dfsEq9BugWitnessed, isZen5);
    if (rc != 0) {
        setStatus(isZen5
                      ? QStringLiteral("Invalid PState0 MSR (fid12==0 rejected, errno=%1).").arg(rc)
                      : QStringLiteral("Invalid PState0 MSR (dfs==0 rejected, errno=%1).").arg(rc),
                  rc);
        return false;
    }
    const std::uint32_t lo = static_cast<std::uint32_t>(reqRaw & UINT64_C(0xffffffff));
    st.maxPerf = static_cast<std::uint8_t>(lo & 0xffu);
    st.nomPerf = static_cast<std::uint8_t>((lo >> 8) & 0xffu);
    st.desPerf = static_cast<std::uint8_t>((lo >> 16) & 0xffu);
    st.epp = static_cast<std::uint8_t>((lo >> 24) & 0xffu);
    if (st.nomPerf == 0u || st.p0FreqMhz < 25u) {
        setStatus(QStringLiteral("Invalid CPPC MSR (nomPerf==0 or p0<25 MHz)."), -EINVAL);
        return false;
    }
    const std::uint64_t scaled = (static_cast<std::uint64_t>(st.p0FreqMhz - 25u) *
                                  static_cast<std::uint64_t>(st.maxPerf)) /
                                 static_cast<std::uint64_t>(st.nomPerf);
    st.freqMhz = static_cast<std::uint32_t>((scaled / 25u) * 25u);
    lastCppc_ = st;
    cppcReadoutLbl_->setText(
        QStringLiteral("Offline Decode (%1) | P0=%2 MHz | CPPC Max=%3 MHz | max=%4 nom=%5 des=%6 epp=%7 | dfs9Bug=%8")
            .arg(isZen5 ? QStringLiteral("Zen5") : QStringLiteral("pre-Zen5"))
            .arg(st.p0FreqMhz).arg(st.freqMhz)
            .arg(st.maxPerf).arg(st.nomPerf).arg(st.desPerf).arg(st.epp)
            .arg(st.dfsEq9BugWitnessed ? QStringLiteral("true") : QStringLiteral("false")));
    setStatus(QStringLiteral("Decoded offline CPPC MSRs (%1): P0=%2 MHz, CPPC=%3 MHz.")
                  .arg(isZen5 ? QStringLiteral("Zen5") : QStringLiteral("pre-Zen5"))
                  .arg(st.p0FreqMhz).arg(st.freqMhz),
              0);
    return true;
}

bool R9D06AmdOcPanel::writePercoreCppcLive() {
    if (!ctx_.transports.hasLowLevel()) {
        setStatus(QStringLiteral("Live CPPC write unavailable: no low-level MSR bus attached."), -ENODEV);
        return false;
    }
    const unsigned cpu = static_cast<unsigned>(cppcCpuSpin_->value());
    core::PercoreCppcState req;
    req.hasMaxPerf = cppcUpdateMaxPerfCheck_ ? cppcUpdateMaxPerfCheck_->isChecked() : true;
    req.hasNomPerf = cppcUpdateNomPerfCheck_ ? cppcUpdateNomPerfCheck_->isChecked() : true;
    req.hasDesPerf = cppcUpdateDesPerfCheck_ ? cppcUpdateDesPerfCheck_->isChecked() : true;
    req.hasEpp = cppcUpdateEppCheck_ ? cppcUpdateEppCheck_->isChecked() : true;
    if (!req.hasMaxPerf && !req.hasNomPerf && !req.hasDesPerf && !req.hasEpp) {
        setStatus(QStringLiteral("Select at least one CPPC field to update (MaxPerf, NomPerf, DesPerf, or EPP)."), -EINVAL);
        return false;
    }
    const bool useTargetMhz = req.hasMaxPerf && cppcUseTargetMhzCheck_ && cppcUseTargetMhzCheck_->isChecked();
    if (useTargetMhz) {
        const std::uint32_t targetMhz = static_cast<std::uint32_t>(cppcTargetMhzSpin_->value());
        if (targetMhz == 0u) {
            setStatus(QStringLiteral("Target MHz must be > 0 when 'Use Target MHz -> MaxPerf' is checked."), -EINVAL);
            return false;
        }
        req.freqMhz = targetMhz;
    } else {
        req.freqMhz = 0u;
    }
    req.maxPerf = static_cast<std::uint8_t>(cppcMaxPerfSpin_->value());
    req.nomPerf = static_cast<std::uint8_t>(cppcNomPerfSpin_->value());
    req.desPerf = static_cast<std::uint8_t>(cppcDesPerfSpin_->value());
    req.epp = static_cast<std::uint8_t>(cppcEppSpin_->value());

    QStringList selectedFields;
    if (req.hasMaxPerf) {
        selectedFields << (useTargetMhz
                               ? QStringLiteral("target=%1 MHz->maxPerf").arg(req.freqMhz)
                               : QStringLiteral("max=%1").arg(req.maxPerf));
    }
    if (req.hasNomPerf) selectedFields << QStringLiteral("nom=%1").arg(req.nomPerf);
    if (req.hasDesPerf) selectedFields << QStringLiteral("des=%1").arg(req.desPerf);
    if (req.hasEpp) selectedFields << QStringLiteral("epp=%1").arg(req.epp);

    if (!confirmWrite(QStringLiteral("Write Per-Core CPPC MSR"),
                      QStringLiteral("Write MSR 0xC00102B3 on CPU %1 (%2)?")
                          .arg(cpu).arg(selectedFields.join(QStringLiteral(", "))))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("per-core CPPC write"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    const int rc = core::writePercoreCppc(cpu, req, *ctx_.transports.lowLevel, executionMode());
    if (rc != 0) {
        setStatus(QStringLiteral("CPPC MSR write failed on CPU %1 (errno=%2).").arg(cpu).arg(rc), rc);
        return false;
    }
    setStatus(QStringLiteral("Wrote CPPC MSR 0xC00102B3 on CPU %1 (%2).")
                  .arg(cpu).arg(selectedFields.join(QStringLiteral(", "))),
              0);
    return true;
}

// ============================================================================
// Tab 4: clkstretch (20-Sample Stretch Detector)
// ============================================================================

QWidget *R9D06AmdOcPanel::buildClkStretchTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("r9D06TabClkStretch"));
    auto *layout = new QVBoxLayout(page);

    auto *liveBox = new QGroupBox(
        QStringLiteral("Live Multi-Window Delta APERF/MPERF Sampling (MSR 0xC0010293 + P0 + 0xE7/0xE8)"), page);
    auto *liveRow = new QHBoxLayout(liveBox);
    stretchCpuSpin_ = new QSpinBox(liveBox);
    stretchCpuSpin_->setObjectName(QStringLiteral("r9D06StretchCpuSpin"));
    stretchCpuSpin_->setRange(0, 511);
    stretchCpuSpin_->setValue(static_cast<int>(ctx_.initialCpu));
    stretchLiveSamplesSpin_ = new QSpinBox(liveBox);
    stretchLiveSamplesSpin_->setObjectName(QStringLiteral("r9D06StretchLiveSamplesSpin"));
    stretchLiveSamplesSpin_->setRange(1, 100);
    stretchLiveSamplesSpin_->setValue(20);
    stretchLiveIntervalSpin_ = new QSpinBox(liveBox);
    stretchLiveIntervalSpin_->setObjectName(QStringLiteral("r9D06StretchLiveIntervalSpin"));
    stretchLiveIntervalSpin_->setRange(0, 500);
    stretchLiveIntervalSpin_->setValue(15);
    stretchSampleLiveBtn_ = new QPushButton(QStringLiteral("Sample Live"), liveBox);
    stretchSampleLiveBtn_->setObjectName(QStringLiteral("r9D06StretchSampleLiveBtn"));
    liveRow->addWidget(new QLabel(QStringLiteral("CPU:"), liveBox)); liveRow->addWidget(stretchCpuSpin_);
    liveRow->addWidget(new QLabel(QStringLiteral("Samples (1..100):"), liveBox)); liveRow->addWidget(stretchLiveSamplesSpin_);
    liveRow->addWidget(new QLabel(QStringLiteral("Interval ms (0..500):"), liveBox)); liveRow->addWidget(stretchLiveIntervalSpin_);
    liveRow->addWidget(stretchSampleLiveBtn_);
    liveRow->addStretch(1);
    layout->addWidget(liveBox);

    auto *ctrl = new QHBoxLayout();
    stretchStartBtn_ = new QPushButton(QStringLiteral("Start"), page); stretchStartBtn_->setObjectName(QStringLiteral("r9D06StretchStartBtn"));
    stretchStopBtn_ = new QPushButton(QStringLiteral("Stop"), page); stretchStopBtn_->setObjectName(QStringLiteral("r9D06StretchStopBtn"));
    stretchResetBtn_ = new QPushButton(QStringLiteral("Reset"), page); stretchResetBtn_->setObjectName(QStringLiteral("r9D06StretchResetBtn"));
    ctrl->addWidget(stretchStartBtn_);
    ctrl->addWidget(stretchStopBtn_);
    ctrl->addWidget(stretchResetBtn_);
    ctrl->addStretch(1);
    layout->addLayout(ctrl);

    auto *sampleRow = new QHBoxLayout();
    stretchC0Spin_ = new QDoubleSpinBox(page); stretchC0Spin_->setObjectName(QStringLiteral("r9D06StretchC0Spin")); stretchC0Spin_->setRange(0.0, 100.0); stretchC0Spin_->setValue(98.5);
    stretchSetSpin_ = new QDoubleSpinBox(page); stretchSetSpin_->setObjectName(QStringLiteral("r9D06StretchSetSpin")); stretchSetSpin_->setRange(0.0, 10.0); stretchSetSpin_->setDecimals(3); stretchSetSpin_->setValue(5.400);
    stretchEffSpin_ = new QDoubleSpinBox(page); stretchEffSpin_->setObjectName(QStringLiteral("r9D06StretchEffSpin")); stretchEffSpin_->setRange(0.0, 10.0); stretchEffSpin_->setDecimals(3); stretchEffSpin_->setValue(5.150);
    stretchIngestBtn_ = new QPushButton(QStringLiteral("Ingest Sample"), page); stretchIngestBtn_->setObjectName(QStringLiteral("r9D06StretchIngestBtn"));
    sampleRow->addWidget(new QLabel(QStringLiteral("C0%:"), page)); sampleRow->addWidget(stretchC0Spin_);
    sampleRow->addWidget(new QLabel(QStringLiteral("Set GHz:"), page)); sampleRow->addWidget(stretchSetSpin_);
    sampleRow->addWidget(new QLabel(QStringLiteral("Eff GHz:"), page)); sampleRow->addWidget(stretchEffSpin_);
    sampleRow->addWidget(stretchIngestBtn_);
    layout->addLayout(sampleRow);

    auto *batchRow = new QHBoxLayout();
    stretchBatchEdit_ = new QPlainTextEdit(page);
    stretchBatchEdit_->setObjectName(QStringLiteral("r9D06StretchBatchEdit"));
    stretchBatchEdit_->setMaximumHeight(72);
    stretchBatchEdit_->setPlaceholderText(QStringLiteral("Batch CSV lines: c0_pct,set_ghz,eff_ghz"));
    stretchBatchBtn_ = new QPushButton(QStringLiteral("Ingest Batch"), page);
    stretchBatchBtn_->setObjectName(QStringLiteral("r9D06StretchBatchBtn"));
    batchRow->addWidget(stretchBatchEdit_, 1);
    batchRow->addWidget(stretchBatchBtn_);
    layout->addLayout(batchRow);

    stretchSummaryLbl_ = new QLabel(page);
    stretchSummaryLbl_->setObjectName(QStringLiteral("r9D06StretchSummaryLbl"));
    stretchSummaryLbl_->setFrameShape(QFrame::StyledPanel);
    stretchSummaryLbl_->setMargin(6);
    layout->addWidget(stretchSummaryLbl_);

    QStringList headers;
    headers << QStringLiteral("#") << QStringLiteral("C0 %") << QStringLiteral("Set GHz")
            << QStringLiteral("Eff GHz") << QStringLiteral("Delta MHz");
    stretchTable_ = makeReadOnlyTable(headers, QStringLiteral("r9D06StretchTable"), page);
    layout->addWidget(stretchTable_, 1);

    connect(stretchSampleLiveBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::sampleClkStretchLive);
    connect(stretchStartBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::startClkStretch);
    connect(stretchStopBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::stopClkStretch);
    connect(stretchResetBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::resetClkStretch);
    connect(stretchIngestBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::ingestClkStretchSample);
    connect(stretchBatchBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::ingestClkStretchBatch);
    return page;
}

void R9D06AmdOcPanel::updateClkStretchUi() {
    if (!stretchSummaryLbl_) return;
    const char *stName = "Idle";
    switch (stretchDetector_.state()) {
    case core::ClkStretchDetector::State::Idle: stName = "Idle"; break;
    case core::ClkStretchDetector::State::Sampling: stName = "Sampling"; break;
    case core::ClkStretchDetector::State::Complete: stName = "Complete"; break;
    case core::ClkStretchDetector::State::Stopped: stName = "Stopped"; break;
    }
    stretchSummaryLbl_->setText(
        QStringLiteral("State: %1 | Samples: %2 / 20 | Avg Stretch: %3 MHz | Active Timers: %4 | Leaked Timers: %5")
            .arg(QString::fromLatin1(stName))
            .arg(stretchDetector_.sampleCount())
            .arg(stretchDetector_.averageStretchMhz(), 0, 'f', 2)
            .arg(stretchDetector_.activeTimerCount())
            .arg(stretchDetector_.leakedTimerCount()));
}

void R9D06AmdOcPanel::startClkStretch() {
    stretchDetector_.start();
    if (stretchTable_) stretchTable_->setRowCount(0);
    updateClkStretchUi();
    setStatus(QStringLiteral("Clock Stretch Detector started (0 timers leaked in Safe mode)."), 0);
}

void R9D06AmdOcPanel::stopClkStretch() {
    stretchDetector_.stop();
    updateClkStretchUi();
    setStatus(QStringLiteral("Clock Stretch Detector stopped."), 0);
}

void R9D06AmdOcPanel::resetClkStretch() {
    stretchDetector_.reset();
    if (stretchTable_) stretchTable_->setRowCount(0);
    updateClkStretchUi();
    setStatus(QStringLiteral("Clock Stretch Detector reset."), 0);
}

bool R9D06AmdOcPanel::sampleClkStretchLive() {
    if (!ctx_.transports.hasLowLevel()) {
        setStatus(QStringLiteral("Live clock stretch sampling unavailable: no low-level MSR bus attached."), -ENODEV);
        return false;
    }
    syncPlatformContextFromUi();
    const unsigned cpu = stretchCpuSpin_ ? static_cast<unsigned>(stretchCpuSpin_->value()) : 0u;
    const unsigned sampleCount = stretchLiveSamplesSpin_
        ? static_cast<unsigned>(stretchLiveSamplesSpin_->value()) : 20u;
    const unsigned intervalMs = stretchLiveIntervalSpin_
        ? static_cast<unsigned>(stretchLiveIntervalSpin_->value()) : 15u;
    if (sampleCount == 0u || sampleCount > 100u || intervalMs > 500u) {
        setStatus(QStringLiteral("Invalid live clkstretch parameters (samples 1..100, interval_ms 0..500)."), -EINVAL);
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("live clock stretch sampling"), amdErr)) {
        if (stretchDetector_.state() == core::ClkStretchDetector::State::Sampling) {
            stretchDetector_.stop();
            updateClkStretchUi();
        }
        setStatus(amdErr, -ENODEV);
        return false;
    }

    const core::R84S03Mode mode = executionMode();
    const bool isZen5 = isZen5PlatformContext(platformCtx_) ||
                        core::isAmdZen5Bus(*ctx_.transports.lowLevel, cpu);

    // Optional P0 reference frequency (MPERF increments at P0 nominal clock on AMD).
    bool hasP0 = false;
    std::uint32_t p0Mhz = 0u;
    std::uint64_t msrP0 = 0u;
    if (ctx_.transports.lowLevel->msrRead(cpu, 0xc0010064u, msrP0) == 0 &&
        core::decodePState0FreqMhz(msrP0, mode, p0Mhz, nullptr, isZen5) == 0 &&
        p0Mhz > 0u) {
        hasP0 = true;
    }

    // Initial baseline read (validates MSR 0xC0010293 before delaying).
    std::uint64_t msr293 = 0u;
    const int rc293Init = ctx_.transports.lowLevel->msrRead(cpu, 0xc0010293u, msr293);
    if (rc293Init != 0) {
        setStatus(QStringLiteral("MSR 0xC0010293 read failed on CPU %1 (errno=%2).").arg(cpu).arg(rc293Init), rc293Init);
        return false;
    }
    core::AmdVfCoreSample vfInit;
    const int drcInit = core::decodeAmdMsrC0010293(msr293, vfInit, isZen5);
    if (drcInit != 0) {
        setStatus(isZen5
                      ? QStringLiteral("Invalid MSR 0xC0010293 (fid12==0, errno=%1).").arg(drcInit)
                      : QStringLiteral("Invalid MSR 0xC0010293 (did==0, errno=%1).").arg(drcInit),
                  drcInit);
        return false;
    }

    std::uint64_t prevMperf = 0u, prevAperf = 0u;
    int prevRcm = ctx_.transports.lowLevel->msrRead(cpu, 0x000000e7u, prevMperf);
    int prevRca = ctx_.transports.lowLevel->msrRead(cpu, 0x000000e8u, prevAperf);

    core::R8Clock &clk = ctx_.transports.clock
        ? *ctx_.transports.clock
        : ctx_.transports.lowLevel->clock();

    std::vector<core::ClkStretchSample> samples;
    samples.reserve(sampleCount);
    for (unsigned s = 0u; s < sampleCount; ++s) {
        if (intervalMs > 0u) {
            const int dlyRc = clk.delayUs(static_cast<std::uint32_t>(intervalMs * 1000u));
            if (dlyRc != 0) {
                setStatus(QStringLiteral("Live clkstretch delay failed (errno=%1).").arg(dlyRc), dlyRc);
                return false;
            }
        }
        const int rc293 = ctx_.transports.lowLevel->msrRead(cpu, 0xc0010293u, msr293);
        if (rc293 != 0) {
            setStatus(QStringLiteral("MSR 0xC0010293 read failed on CPU %1 (errno=%2).").arg(cpu).arg(rc293), rc293);
            return false;
        }
        core::AmdVfCoreSample vf;
        const int drc = core::decodeAmdMsrC0010293(msr293, vf, isZen5);
        if (drc != 0) {
            setStatus(isZen5
                          ? QStringLiteral("Invalid MSR 0xC0010293 (fid12==0, errno=%1).").arg(drc)
                          : QStringLiteral("Invalid MSR 0xC0010293 (did==0, errno=%1).").arg(drc),
                      drc);
            return false;
        }
        std::uint64_t curMperf = 0u, curAperf = 0u;
        const int rcm = ctx_.transports.lowLevel->msrRead(cpu, 0x000000e7u, curMperf);
        const int rca = ctx_.transports.lowLevel->msrRead(cpu, 0x000000e8u, curAperf);

        const float setGhz = static_cast<float>(vf.freqMhz) / 1000.0f;
        float effGhz = setGhz;
        float c0Pct = 0.0f;
        if (prevRcm == 0 && prevRca == 0 && rcm == 0 && rca == 0) {
            const std::uint64_t dMperf = curMperf - prevMperf;
            const std::uint64_t dAperf = curAperf - prevAperf;
            if (dMperf > 0u) {
                c0Pct = 100.0f;
                const double refGhz = hasP0
                    ? (static_cast<double>(p0Mhz) / 1000.0)
                    : static_cast<double>(setGhz);
                const double ratio = static_cast<double>(dAperf) / static_cast<double>(dMperf);
                if (std::isfinite(ratio) && ratio > 0.0 && ratio <= 3.0) {
                    effGhz = static_cast<float>(refGhz * ratio);
                }
            }
        }
        prevMperf = curMperf;
        prevAperf = curAperf;
        prevRcm = rcm;
        prevRca = rca;
        samples.push_back(core::ClkStretchSample(c0Pct, setGhz, effGhz));
    }

    stretchDetector_.start();
    if (stretchTable_) stretchTable_->setRowCount(0);
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const std::size_t before = stretchDetector_.sampleCount();
        (void)stretchDetector_.ingest(samples[i]);
        if (stretchTable_) {
            if (stretchDetector_.sampleCount() == 0u) {
                stretchTable_->setRowCount(0);
            } else if (stretchDetector_.sampleCount() > before) {
                const double deltaMhz =
                    (static_cast<double>(samples[i].setGhz) - static_cast<double>(samples[i].effGhz)) * 1000.0;
                QStringList cells;
                cells << QString::number(stretchDetector_.sampleCount())
                      << QString::number(static_cast<double>(samples[i].c0Pct), 'f', 1)
                      << QString::number(static_cast<double>(samples[i].setGhz), 'f', 3)
                      << QString::number(static_cast<double>(samples[i].effGhz), 'f', 3)
                      << QString::number(deltaMhz, 'f', 2);
                setTableRow(stretchTable_, stretchTable_->rowCount(), cells);
            }
        }
    }
    updateClkStretchUi();
    const double lastSetMhz = samples.empty() ? 0.0 : static_cast<double>(samples.back().setGhz) * 1000.0;
    const double lastEffMhz = samples.empty() ? 0.0 : static_cast<double>(samples.back().effGhz) * 1000.0;
    setStatus(QStringLiteral("Live clkstretch CPU %1 (%2 windows @ %3 ms): %4/20 stretch samples, "
                             "avg=%5 MHz, last set=%6 MHz eff=%7 MHz, detected=%8.")
                  .arg(cpu).arg(samples.size()).arg(intervalMs)
                  .arg(stretchDetector_.sampleCount())
                  .arg(stretchDetector_.averageStretchMhz(), 0, 'f', 2)
                  .arg(lastSetMhz, 0, 'f', 1)
                  .arg(lastEffMhz, 0, 'f', 1)
                  .arg(stretchDetector_.stretchDetected() ? QStringLiteral("true") : QStringLiteral("false")),
              0);
    return true;
}

bool R9D06AmdOcPanel::ingestClkStretchSample() {
    if (stretchDetector_.state() == core::ClkStretchDetector::State::Idle) {
        stretchDetector_.start();
    }
    const core::ClkStretchSample sample(
        static_cast<float>(stretchC0Spin_->value()),
        static_cast<float>(stretchSetSpin_->value()),
        static_cast<float>(stretchEffSpin_->value()));
    const std::size_t before = stretchDetector_.sampleCount();
    const bool done = stretchDetector_.ingest(sample);
    if (stretchDetector_.sampleCount() > before && stretchTable_) {
        const double deltaMhz = (static_cast<double>(sample.setGhz) - static_cast<double>(sample.effGhz)) * 1000.0;
        QStringList cells;
        cells << QString::number(stretchDetector_.sampleCount())
              << QString::number(static_cast<double>(sample.c0Pct), 'f', 1)
              << QString::number(static_cast<double>(sample.setGhz), 'f', 3)
              << QString::number(static_cast<double>(sample.effGhz), 'f', 3)
              << QString::number(deltaMhz, 'f', 2);
        setTableRow(stretchTable_, stretchTable_->rowCount(), cells);
    }
    updateClkStretchUi();
    setStatus(done ? QStringLiteral("Clock Stretch complete (20/20 samples, avg %1 MHz).").arg(stretchDetector_.averageStretchMhz(), 0, 'f', 2)
                   : QStringLiteral("Ingested sample (%1/20 valid stretch samples).").arg(stretchDetector_.sampleCount()),
              0);
    return done;
}

bool R9D06AmdOcPanel::ingestClkStretchBatch() {
    const QStringList lines = splitNonEmpty(stretchBatchEdit_->toPlainText(), QLatin1Char('\n'));
    if (lines.isEmpty()) {
        setStatus(QStringLiteral("Batch sample input is empty."), -EINVAL);
        return false;
    }
    if (stretchDetector_.state() == core::ClkStretchDetector::State::Idle) {
        stretchDetector_.start();
    }
    bool completed = false;
    for (int i = 0; i < lines.size(); ++i) {
        std::vector<double> vals;
        if (!parseDoubleList(lines.at(i), vals) || vals.size() != 3u) {
            setStatus(QStringLiteral("Malformed CSV line %1 (expected c0,set,eff).").arg(i + 1), -EINVAL);
            return false;
        }
        const core::ClkStretchSample s(static_cast<float>(vals[0]),
                                       static_cast<float>(vals[1]),
                                       static_cast<float>(vals[2]));
        const std::size_t before = stretchDetector_.sampleCount();
        completed = stretchDetector_.ingest(s);
        if (stretchDetector_.sampleCount() > before && stretchTable_) {
            QStringList cells;
            cells << QString::number(stretchDetector_.sampleCount())
                  << QString::number(vals[0], 'f', 1)
                  << QString::number(vals[1], 'f', 3)
                  << QString::number(vals[2], 'f', 3)
                  << QString::number((vals[1] - vals[2]) * 1000.0, 'f', 2);
            setTableRow(stretchTable_, stretchTable_->rowCount(), cells);
        }
    }
    updateClkStretchUi();
    setStatus(QStringLiteral("Batch ingested (%1/20 samples, avg %2 MHz).")
                  .arg(stretchDetector_.sampleCount())
                  .arg(stretchDetector_.averageStretchMhz(), 0, 'f', 2),
              0);
    return completed;
}

// ============================================================================
// Tab 5: slip (16-CCX OC Slipper Governor + .sav Codec)
// ============================================================================

QWidget *R9D06AmdOcPanel::buildSlipTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("r9D06TabSlip"));
    auto *layout = new QVBoxLayout(page);

    auto *cfgRow = new QHBoxLayout();
    slipVoltSpin_ = new QSpinBox(page); slipVoltSpin_->setObjectName(QStringLiteral("r9D06SlipVoltSpin")); slipVoltSpin_->setRange(0, 1560); slipVoltSpin_->setValue(1250);
    slipLoadThreshSpin_ = new QSpinBox(page); slipLoadThreshSpin_->setObjectName(QStringLiteral("r9D06SlipLoadThreshSpin")); slipLoadThreshSpin_->setRange(0, 100); slipLoadThreshSpin_->setValue(50);
    slipTempThreshSpin_ = new QSpinBox(page); slipTempThreshSpin_->setObjectName(QStringLiteral("r9D06SlipTempThreshSpin")); slipTempThreshSpin_->setRange(0, 130); slipTempThreshSpin_->setValue(85);
    slipManualCheck_ = new QCheckBox(QStringLiteral("Manual Voltage Mode"), page); slipManualCheck_->setObjectName(QStringLiteral("r9D06SlipManualCheck"));
    cfgRow->addWidget(new QLabel(QStringLiteral("VID mV:"), page)); cfgRow->addWidget(slipVoltSpin_);
    cfgRow->addWidget(new QLabel(QStringLiteral("Load Thresh %:"), page)); cfgRow->addWidget(slipLoadThreshSpin_);
    cfgRow->addWidget(new QLabel(QStringLiteral("Temp Thresh C:"), page)); cfgRow->addWidget(slipTempThreshSpin_);
    cfgRow->addWidget(slipManualCheck_);
    layout->addLayout(cfgRow);

    slipSavEdit_ = new QPlainTextEdit(page);
    slipSavEdit_->setObjectName(QStringLiteral("r9D06SlipSavEdit"));
    slipSavEdit_->setPlainText(
        QStringLiteral("5200\n5100\n0\n0\n0\n0\n0\n0\n0\n0\n0\n0\n0\n0\n0\n0\n1250\n50\n0\n85"));
    layout->addWidget(slipSavEdit_, 1);

    auto *savBtns = new QHBoxLayout();
    slipParseBtn_ = new QPushButton(QStringLiteral("Parse .sav Lines"), page); slipParseBtn_->setObjectName(QStringLiteral("r9D06SlipParseBtn"));
    slipSerializeBtn_ = new QPushButton(QStringLiteral("Serialize Profile -> .sav"), page); slipSerializeBtn_->setObjectName(QStringLiteral("r9D06SlipSerializeBtn"));
    savBtns->addWidget(slipParseBtn_);
    savBtns->addWidget(slipSerializeBtn_);
    savBtns->addStretch(1);
    layout->addLayout(savBtns);

    auto *stepRow = new QHBoxLayout();
    slipLiveLoadSpin_ = new QDoubleSpinBox(page); slipLiveLoadSpin_->setObjectName(QStringLiteral("r9D06SlipLiveLoadSpin")); slipLiveLoadSpin_->setRange(0.0, 100.0); slipLiveLoadSpin_->setValue(75.0);
    slipLiveTempSpin_ = new QDoubleSpinBox(page); slipLiveTempSpin_->setObjectName(QStringLiteral("r9D06SlipLiveTempSpin")); slipLiveTempSpin_->setRange(0.0, 130.0); slipLiveTempSpin_->setValue(65.0);
    slipStepBtn_ = new QPushButton(QStringLiteral("Step OC Slipper Governor (Writes SMU)"), page); slipStepBtn_->setObjectName(QStringLiteral("r9D06SlipStepBtn"));
    stepRow->addWidget(new QLabel(QStringLiteral("CPU Load %:"), page)); stepRow->addWidget(slipLiveLoadSpin_);
    stepRow->addWidget(new QLabel(QStringLiteral("Temp C:"), page)); stepRow->addWidget(slipLiveTempSpin_);
    stepRow->addWidget(slipStepBtn_);
    layout->addLayout(stepRow);

    slipReadoutLbl_ = new QLabel(QStringLiteral("Slip Governor: idle."), page);
    slipReadoutLbl_->setObjectName(QStringLiteral("r9D06SlipReadoutLbl"));
    slipReadoutLbl_->setFrameShape(QFrame::StyledPanel);
    slipReadoutLbl_->setMargin(6);
    layout->addWidget(slipReadoutLbl_);

    connect(slipParseBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::parseSlipSavText);
    connect(slipSerializeBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::serializeSlipSavText);
    connect(slipStepBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::stepSlipGovernorLive);
    return page;
}

bool R9D06AmdOcPanel::parseSlipSavText() {
    const QStringList rawLines = splitNonEmpty(slipSavEdit_->toPlainText(), QLatin1Char('\n'));
    std::vector<std::string> lines;
    lines.reserve(static_cast<std::size_t>(rawLines.size()));
    for (int i = 0; i < rawLines.size(); ++i) {
        lines.push_back(rawLines.at(i).toStdString());
    }
    core::SlipProfile prof;
    const int rc = core::parseSlipProfileLines(lines, executionMode(), prof);
    if (rc != 0) {
        setStatus(QStringLiteral("Slip .sav parse failed (errno=%1; Safe mode requires 19 or 20 valid lines).").arg(rc), rc);
        return false;
    }
    if (lines.size() == 19u) {
        prof.tempThresholdC = slipTempThreshSpin_->value();
    }
    lastSlipProfile_ = prof;
    slipVoltSpin_->setValue(prof.voltageMv);
    slipLoadThreshSpin_->setValue(prof.loadThresholdPct);
    if (prof.tempThresholdC > 0) slipTempThreshSpin_->setValue(prof.tempThresholdC);
    slipManualCheck_->setChecked(prof.manualVoltageMode);
    slipReadoutLbl_->setText(
        QStringLiteral("Parsed Slip Profile | CCX0=%1 MHz | VID=%2 mV | Load>%3% | Temp<%4 C | Manual=%5 | 18LineBug=%6")
            .arg(prof.ccxMhz[0]).arg(prof.voltageMv).arg(prof.loadThresholdPct).arg(prof.tempThresholdC)
            .arg(prof.manualVoltageMode ? QStringLiteral("true") : QStringLiteral("false"),
                 prof.legacy18LineBugWitnessed ? QStringLiteral("true") : QStringLiteral("false")));
    setStatus(QStringLiteral("Parsed Slip .sav profile successfully."), 0);
    return true;
}

void R9D06AmdOcPanel::serializeSlipSavText() {
    lastSlipProfile_.voltageMv = slipVoltSpin_->value();
    lastSlipProfile_.loadThresholdPct = slipLoadThreshSpin_->value();
    lastSlipProfile_.tempThresholdC = slipTempThreshSpin_->value();
    lastSlipProfile_.manualVoltageMode = slipManualCheck_->isChecked();
    const std::vector<std::string> lines = core::serializeSlipProfileLines(lastSlipProfile_, true);
    QStringList out;
    out.reserve(static_cast<int>(lines.size()));
    for (std::size_t i = 0; i < lines.size(); ++i) {
        out.push_back(QString::fromStdString(lines[i]));
    }
    slipSavEdit_->setPlainText(out.join(QLatin1Char('\n')));
    setStatus(QStringLiteral("Serialized Slip profile (%1 lines).").arg(lines.size()), 0);
}

bool R9D06AmdOcPanel::stepSlipGovernorLive() {
    if (!parseSlipSavText()) return false;
    lastSlipProfile_.tempThresholdC = slipTempThreshSpin_->value();
    const float loadPct = static_cast<float>(slipLiveLoadSpin_->value());
    const float tempC = static_cast<float>(slipLiveTempSpin_->value());
    if (!confirmWrite(QStringLiteral("Step AMD OC Slipper Governor"),
                      QStringLiteral("Evaluate OC Slipper (load=%1%, temp=%2 C) and write SMU OC frequency/VID/mode?")
                          .arg(static_cast<double>(loadPct), 0, 'f', 1)
                          .arg(static_cast<double>(tempC), 0, 'f', 1))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("Slip governor step"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    bool linuxStub = false;
    const int rc = core::stepSlipGovernor(
        lastSlipProfile_, loadPct, tempC, activeSmu(), executionMode(), slipOcActive_, &linuxStub);
    if (rc != 0) {
        setStatus(QStringLiteral("Slip governor step failed (errno=%1).").arg(rc), rc);
        return false;
    }
    slipReadoutLbl_->setText(
        QStringLiteral("Slip Step Complete | ocActive=%1 | linuxStub0=%2 | load=%3% | temp=%4 C")
            .arg(slipOcActive_ ? QStringLiteral("true") : QStringLiteral("false"),
                 linuxStub ? QStringLiteral("true") : QStringLiteral("false"))
            .arg(static_cast<double>(loadPct), 0, 'f', 1)
            .arg(static_cast<double>(tempC), 0, 'f', 1));
    setStatus(QStringLiteral("Slip governor step complete (ocActive=%1).").arg(slipOcActive_ ? QStringLiteral("true") : QStringLiteral("false")), 0);
    return true;
}

// ============================================================================
// Tab 6: bycore (3-Tab CoreCount / Power / CCX-Temp Governor + CSV Codec)
// ============================================================================

QWidget *R9D06AmdOcPanel::buildByCoreTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("r9D06TabByCore"));
    auto *layout = new QVBoxLayout(page);

    auto *rulesGrid = new QGridLayout();
    byCoreRulesEdit_ = new QPlainTextEdit(QStringLiteral("2,5300,5250,0,0,1280\n6,5100,5050,0,0,1220"), page);
    byCoreRulesEdit_->setObjectName(QStringLiteral("r9D06ByCoreRulesEdit"));
    byCoreRulesEdit_->setMaximumHeight(75);
    byCorePowerRulesEdit_ = new QPlainTextEdit(page);
    byCorePowerRulesEdit_->setObjectName(QStringLiteral("r9D06ByCorePowerRulesEdit"));
    byCorePowerRulesEdit_->setMaximumHeight(75);
    byCorePowerRulesEdit_->setPlaceholderText(QStringLiteral("Optional Power CSV: watts,ccx0,ccx1,ccx2,ccx3,vid"));
    byCoreTempRulesEdit_ = new QPlainTextEdit(page);
    byCoreTempRulesEdit_->setObjectName(QStringLiteral("r9D06ByCoreTempRulesEdit"));
    byCoreTempRulesEdit_->setMaximumHeight(75);
    byCoreTempRulesEdit_->setPlaceholderText(QStringLiteral("Optional Temp CSV: tempC,ccx0,ccx1,ccx2,ccx3,vid"));

    rulesGrid->addWidget(new QLabel(QStringLiteral("Core-Count Rules CSV (thresh,ccx0..3,vid):"), page), 0, 0);
    rulesGrid->addWidget(byCoreRulesEdit_, 1, 0);
    rulesGrid->addWidget(new QLabel(QStringLiteral("Power Rules CSV:"), page), 0, 1);
    rulesGrid->addWidget(byCorePowerRulesEdit_, 1, 1);
    rulesGrid->addWidget(new QLabel(QStringLiteral("CCX-Temp Rules CSV:"), page), 0, 2);
    rulesGrid->addWidget(byCoreTempRulesEdit_, 1, 2);
    layout->addLayout(rulesGrid);

    auto *teleGrid = new QGridLayout();
    byCoreCountSpin_ = new QSpinBox(page); byCoreCountSpin_->setObjectName(QStringLiteral("r9D06ByCoreCountSpin")); byCoreCountSpin_->setRange(1, 16); byCoreCountSpin_->setValue(8);
    byCorePowerSpin_ = new QDoubleSpinBox(page); byCorePowerSpin_->setObjectName(QStringLiteral("r9D06ByCorePowerSpin")); byCorePowerSpin_->setRange(0.0, 1000.0); byCorePowerSpin_->setValue(115.0);
    byCoreC0Edit_ = new QLineEdit(QStringLiteral("85,90,95,88,10,5,8,4"), page); byCoreC0Edit_->setObjectName(QStringLiteral("r9D06ByCoreC0Edit"));
    byCoreTempsEdit_ = new QLineEdit(QStringLiteral("65,67,66,64,58,59,60,57"), page); byCoreTempsEdit_->setObjectName(QStringLiteral("r9D06ByCoreTempsEdit"));
    teleGrid->addWidget(new QLabel(QStringLiteral("Core Count:"), page), 0, 0); teleGrid->addWidget(byCoreCountSpin_, 0, 1);
    teleGrid->addWidget(new QLabel(QStringLiteral("Pkg Power (W):"), page), 0, 2); teleGrid->addWidget(byCorePowerSpin_, 0, 3);
    teleGrid->addWidget(new QLabel(QStringLiteral("Core C0 % (CSV):"), page), 1, 0); teleGrid->addWidget(byCoreC0Edit_, 1, 1, 1, 3);
    teleGrid->addWidget(new QLabel(QStringLiteral("Core Temps C (CSV):"), page), 2, 0); teleGrid->addWidget(byCoreTempsEdit_, 2, 1, 1, 3);
    layout->addLayout(teleGrid);

    auto *btns = new QHBoxLayout();
    byCoreValidateBtn_ = new QPushButton(QStringLiteral("Validate CSV Rules (Read-Only)"), page); byCoreValidateBtn_->setObjectName(QStringLiteral("r9D06ByCoreValidateBtn"));
    byCoreEvalBtn_ = new QPushButton(QStringLiteral("Evaluate & Apply By-Core Step (Writes SMU)"), page); byCoreEvalBtn_->setObjectName(QStringLiteral("r9D06ByCoreEvalBtn"));
    btns->addWidget(byCoreValidateBtn_);
    btns->addWidget(byCoreEvalBtn_);
    btns->addStretch(1);
    layout->addLayout(btns);

    byCoreLogEdit_ = new QPlainTextEdit(page);
    byCoreLogEdit_->setObjectName(QStringLiteral("r9D06ByCoreLogEdit"));
    byCoreLogEdit_->setReadOnly(true);
    layout->addWidget(byCoreLogEdit_, 1);

    connect(byCoreValidateBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::validateByCoreRules);
    connect(byCoreEvalBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::evaluateByCoreLive);
    return page;
}

bool R9D06AmdOcPanel::validateByCoreRules() {
    std::vector<core::ByCoreRuleRow> coreRules;
    std::vector<core::ByCoreRuleRow> powerRules;
    std::vector<core::ByCoreRuleRow> tempRules;
    const QString cText = byCoreRulesEdit_->toPlainText().trimmed();
    const QString pText = byCorePowerRulesEdit_->toPlainText().trimmed();
    const QString tText = byCoreTempRulesEdit_->toPlainText().trimmed();
    if (!cText.isEmpty() && core::parseByCoreCsv(cText.toStdString(), coreRules) != 0) {
        setStatus(QStringLiteral("Invalid Core-Count rules CSV (require 6 non-negative int cols per row)."), -EINVAL);
        return false;
    }
    if (!pText.isEmpty() && core::parseByCoreCsv(pText.toStdString(), powerRules) != 0) {
        setStatus(QStringLiteral("Invalid Power rules CSV."), -EINVAL);
        return false;
    }
    if (!tText.isEmpty() && core::parseByCoreCsv(tText.toStdString(), tempRules) != 0) {
        setStatus(QStringLiteral("Invalid CCX-Temp rules CSV."), -EINVAL);
        return false;
    }
    if (coreRules.empty() && powerRules.empty() && tempRules.empty()) {
        setStatus(QStringLiteral("At least one By-Core rule table must be populated."), -EINVAL);
        return false;
    }
    byCoreLogEdit_->setPlainText(
        QStringLiteral("Validated CSV rules: core=%1 rows, power=%2 rows, temp=%3 rows.")
            .arg(coreRules.size()).arg(powerRules.size()).arg(tempRules.size()));
    setStatus(QStringLiteral("By-Core CSV rules validated."), 0);
    return true;
}

bool R9D06AmdOcPanel::evaluateByCoreLive() {
    std::vector<core::ByCoreRuleRow> coreRules;
    std::vector<core::ByCoreRuleRow> powerRules;
    std::vector<core::ByCoreRuleRow> tempRules;
    const QString cText = byCoreRulesEdit_->toPlainText().trimmed();
    const QString pText = byCorePowerRulesEdit_->toPlainText().trimmed();
    const QString tText = byCoreTempRulesEdit_->toPlainText().trimmed();
    if (!cText.isEmpty() && core::parseByCoreCsv(cText.toStdString(), coreRules) != 0) {
        setStatus(QStringLiteral("Invalid Core-Count rules CSV."), -EINVAL);
        return false;
    }
    if (!pText.isEmpty() && core::parseByCoreCsv(pText.toStdString(), powerRules) != 0) {
        setStatus(QStringLiteral("Invalid Power rules CSV."), -EINVAL);
        return false;
    }
    if (!tText.isEmpty() && core::parseByCoreCsv(tText.toStdString(), tempRules) != 0) {
        setStatus(QStringLiteral("Invalid CCX-Temp rules CSV."), -EINVAL);
        return false;
    }

    syncPlatformContextFromUi();
    core::ByCoreTelemetry tele;
    tele.coreCount = static_cast<unsigned>(byCoreCountSpin_->value());
    tele.ccxCount = std::min<unsigned>(4u, std::max<unsigned>(1u, platformCtx_.ccxCount));
    tele.packagePowerW = static_cast<float>(byCorePowerSpin_->value());
    if (!parseFloatList(byCoreC0Edit_->text(), tele.coreC0Pct)) {
        setStatus(QStringLiteral("Invalid Core C0% CSV list."), -EINVAL);
        return false;
    }
    std::vector<float> temps;
    if (!byCoreTempsEdit_->text().trimmed().isEmpty()) {
        if (!parseFloatList(byCoreTempsEdit_->text(), temps)) {
            setStatus(QStringLiteral("Invalid Core Temps CSV list."), -EINVAL);
            return false;
        }
        for (std::size_t i = 0; i < temps.size() && i < tele.coreTempC.size(); ++i) {
            tele.coreTempC[i] = temps[i];
        }
    }

    if (!confirmWrite(QStringLiteral("Evaluate & Apply AMD By-Core Governor"),
                      QStringLiteral("Evaluate By-Core rules (power=%1 W, %2 cores) and write matched CCX/VID via SMU?")
                          .arg(static_cast<double>(tele.packagePowerW), 0, 'f', 1).arg(tele.coreCount))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("By-Core governor step"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }

    std::string logOut;
    const int rc = core::evaluateByCoreStep(coreRules, powerRules, tempRules, tele, byCoreState_, activeSmu(), logOut);
    if (rc != 0) {
        setStatus(QStringLiteral("By-Core evaluation failed (errno=%1).").arg(rc), rc);
        return false;
    }
    byCoreLogEdit_->setPlainText(QString::fromStdString(logOut));
    setStatus(QStringLiteral("By-Core governor step applied."), 0);
    return true;
}

// ============================================================================
// Tab 7: xfr-sim (92.0C temp_guard, 41/29-LD Models & Safe closeEvent)
// ============================================================================

QWidget *R9D06AmdOcPanel::buildXfrSimTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("r9D06TabXfrSim"));
    auto *layout = new QVBoxLayout(page);

    auto *guardRow = new QHBoxLayout();
    xfrTempSpin_ = new QDoubleSpinBox(page);
    xfrTempSpin_->setObjectName(QStringLiteral("r9D06XfrTempSpin"));
    xfrTempSpin_->setRange(-20.0, 130.0);
    xfrTempSpin_->setValue(75.0);
    xfrStepGuardBtn_ = new QPushButton(QStringLiteral("Step 92.0 C Temp Guard (Writes SMU)"), page);
    xfrStepGuardBtn_->setObjectName(QStringLiteral("r9D06XfrStepGuardBtn"));
    xfrCloseBtn_ = new QPushButton(QStringLiteral("Close / Disconnect XFR Loops"), page);
    xfrCloseBtn_->setObjectName(QStringLiteral("r9D06XfrCloseBtn"));
    guardRow->addWidget(new QLabel(QStringLiteral("Temp (C):"), page));
    guardRow->addWidget(xfrTempSpin_);
    guardRow->addWidget(xfrStepGuardBtn_);
    guardRow->addWidget(xfrCloseBtn_);
    guardRow->addStretch(1);
    layout->addLayout(guardRow);

    auto *modelRow = new QHBoxLayout();
    xfrGt8Check_ = new QCheckBox(QStringLiteral(">8 Cores (41-LD table)"), page);
    xfrGt8Check_->setObjectName(QStringLiteral("r9D06XfrGt8Check"));
    xfrGt8Check_->setChecked(true);
    xfrFeaturesEdit_ = new QLineEdit(
        QStringLiteral("1,1,1,1,1,1,1,1,1,1,1,1,1,1,0.5,0.5,0.5,0.5,0.5,0.5"), page);
    xfrFeaturesEdit_->setObjectName(QStringLiteral("r9D06XfrFeaturesEdit"));
    xfrEvalBtn_ = new QPushButton(QStringLiteral("Evaluate Models (Read-Only)"), page);
    xfrEvalBtn_->setObjectName(QStringLiteral("r9D06XfrEvalBtn"));
    modelRow->addWidget(xfrGt8Check_);
    modelRow->addWidget(new QLabel(QStringLiteral("Features:"), page));
    modelRow->addWidget(xfrFeaturesEdit_, 1);
    modelRow->addWidget(xfrEvalBtn_);
    layout->addLayout(modelRow);

    xfrStateLbl_ = new QLabel(QStringLiteral("XFR State: ocEnabled=false | thermalTripped=false | loop2Connected=false"), page);
    xfrStateLbl_->setObjectName(QStringLiteral("r9D06XfrStateLbl"));
    xfrStateLbl_->setFrameShape(QFrame::StyledPanel);
    xfrStateLbl_->setMargin(6);
    layout->addWidget(xfrStateLbl_);

    QStringList headers;
    headers << QStringLiteral("Model") << QStringLiteral("Output") << QStringLiteral("Provenance");
    xfrModelTable_ = makeReadOnlyTable(headers, QStringLiteral("r9D06XfrModelTable"), page);
    layout->addWidget(xfrModelTable_, 1);

    connect(xfrStepGuardBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::stepXfrTempGuardLive);
    connect(xfrCloseBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::closeXfrSimAction);
    connect(xfrEvalBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::evaluateXfrModelsOffline);
    return page;
}

bool R9D06AmdOcPanel::stepXfrTempGuardLive() {
    const float tempC = static_cast<float>(xfrTempSpin_->value());
    if (!confirmWrite(QStringLiteral("Step XFR 92 C Temp Guard"),
                      QStringLiteral("Step XFR temp guard at %1 C (may toggle OC mode or fallback 3600 MHz / 1280 mV via SMU)?")
                          .arg(static_cast<double>(tempC), 0, 'f', 1))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("XFR temp guard"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    xfrState_.xfrLoopConnected = true;
    xfrState_.xfrLoop2Connected = true;
    const int rc = core::stepXfrTempGuard(tempC, xfrState_, activeSmu());
    if (rc != 0) {
        setStatus(QStringLiteral("XFR temp guard failed (errno=%1).").arg(rc), rc);
        return false;
    }
    xfrStateLbl_->setText(
        QStringLiteral("XFR State: ocEnabled=%1 | thermalTripped=%2 | loop1=%3 | loop2=%4 | loop2Leak=%5")
            .arg(xfrState_.ocEnabled ? QStringLiteral("true") : QStringLiteral("false"),
                 xfrState_.thermalTripped ? QStringLiteral("true") : QStringLiteral("false"),
                 xfrState_.xfrLoopConnected ? QStringLiteral("true") : QStringLiteral("false"),
                 xfrState_.xfrLoop2Connected ? QStringLiteral("true") : QStringLiteral("false"),
                 xfrState_.legacyLoop2LeakWitnessed ? QStringLiteral("true") : QStringLiteral("false")));
    setStatus(xfrState_.thermalTripped
                  ? QStringLiteral("XFR temp guard tripped (>92.0 C): fallback 3600 MHz / 1280 mV, OC off.")
                  : QStringLiteral("XFR temp guard stepped cleanly at %1 C.").arg(static_cast<double>(tempC), 0, 'f', 1),
              0);
    return true;
}

void R9D06AmdOcPanel::evaluateXfrModelsOffline() {
    std::vector<double> feats;
    if (!parseDoubleList(xfrFeaturesEdit_->text(), feats)) {
        setStatus(QStringLiteral("Invalid XFR feature list."), -EINVAL);
        return;
    }
    bool u1 = false, u2 = false, u3 = false, u4 = false;
    const double vid = core::evaluateXfrVidModel(feats, xfrGt8Check_->isChecked(), u1);
    const double freqc = core::evaluateXfrFreqcModel(feats, u2);
    const double voltc = core::evaluateXfrVoltcModel(feats, u3);
    const double freq2 = core::evaluateXfrFreq2Model(feats, u4);

    xfrModelTable_->setRowCount(0);
    auto add = [&](int r, const QString &name, double val, bool unv) {
        QStringList cells;
        cells << name << QString::number(val, 'f', 5)
              << (unv ? QStringLiteral("empirical_model_unverified=true") : QStringLiteral("invalid"));
        setTableRow(xfrModelTable_, r, cells);
    };
    add(0, QStringLiteral("calculate_vid (V, clamped [0,1.55])"), vid, u1);
    add(1, QStringLiteral("calculate_freqc"), freqc, u2);
    add(2, QStringLiteral("calculate_voltc"), voltc, u3);
    add(3, QStringLiteral("calculate_freq2"), freq2, u4);
    setStatus(QStringLiteral("Evaluated XFR regression models (empirical_model_unverified=true)."), 0);
}

bool R9D06AmdOcPanel::closeXfrSimAction() {
    core::R8AmdSmuTransport *smuPtr = nullptr;
    if (xfrState_.ocEnabled) {
        if (!confirmWrite(QStringLiteral("Close XFR Simulator"),
                          QStringLiteral("Disable OC mode via SMU and disconnect XFR loops?"))) {
            return false;
        }
        QString amdErr;
        if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("XFR Simulator OC disable"), amdErr)) {
            setStatus(amdErr, -ENODEV);
            return false;
        }
        smuPtr = &activeSmu();
    }
    core::closeXfrSim(xfrState_, executionMode(), smuPtr);
    xfrStateLbl_->setText(
        QStringLiteral("XFR State: ocEnabled=%1 | thermalTripped=%2 | loop1=%3 | loop2=%4 | loop2Leak=%5")
            .arg(xfrState_.ocEnabled ? QStringLiteral("true") : QStringLiteral("false"),
                 xfrState_.thermalTripped ? QStringLiteral("true") : QStringLiteral("false"),
                 xfrState_.xfrLoopConnected ? QStringLiteral("true") : QStringLiteral("false"),
                 xfrState_.xfrLoop2Connected ? QStringLiteral("true") : QStringLiteral("false"),
                 xfrState_.legacyLoop2LeakWitnessed ? QStringLiteral("true") : QStringLiteral("false")));
    setStatus(QStringLiteral("XFR Simulator closed (loop2Connected=%1).")
                  .arg(xfrState_.xfrLoop2Connected ? QStringLiteral("true") : QStringLiteral("false")),
              0);
    return true;
}

// ============================================================================
// Tab 8: amdvf (V/F Plot via R9SimpleCurveWidget, MSR 0xC0010293, Workers, CSV)
// ============================================================================

QWidget *R9D06AmdOcPanel::buildAmdVfTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("r9D06TabAmdVf"));
    auto *layout = new QVBoxLayout(page);

    auto *dispRow = new QHBoxLayout();
    amdVfButtonCombo_ = new QComboBox(page);
    amdVfButtonCombo_->setObjectName(QStringLiteral("r9D06AmdVfButtonCombo"));
    for (std::size_t i = 0; i < 13u; ++i) {
        amdVfButtonCombo_->addItem(QString::fromLatin1(kAmdVfButtons[i].label), static_cast<int>(i));
    }
    amdVfDispatchLbl_ = new QLabel(page);
    amdVfDispatchLbl_->setObjectName(QStringLiteral("r9D06AmdVfDispatchLbl"));
    dispRow->addWidget(new QLabel(QStringLiteral("Action Dispatch:"), page));
    dispRow->addWidget(amdVfButtonCombo_);
    dispRow->addWidget(amdVfDispatchLbl_, 1);
    layout->addLayout(dispRow);

    auto *msrRow = new QHBoxLayout();
    amdVfReadMsrBtn_ = new QPushButton(QStringLiteral("Sample Live MSR 0xC0010293"), page);
    amdVfReadMsrBtn_->setObjectName(QStringLiteral("r9D06AmdVfReadMsrBtn"));
    amdVfRawMsrEdit_ = new QLineEdit(QStringLiteral("0x001908b0"), page);
    amdVfRawMsrEdit_->setObjectName(QStringLiteral("r9D06AmdVfRawMsrEdit"));
    amdVfOfflineZen5Check_ = new QCheckBox(QStringLiteral("Zen 5 / Granite (--zen5)"), page);
    amdVfOfflineZen5Check_->setObjectName(QStringLiteral("r9D06AmdVfOfflineZen5Check"));
    amdVfOfflineZen5Check_->setChecked(false);
    amdVfDecodeMsrBtn_ = new QPushButton(QStringLiteral("Decode & Plot Point"), page);
    amdVfDecodeMsrBtn_->setObjectName(QStringLiteral("r9D06AmdVfDecodeMsrBtn"));
    amdVfClearPlotBtn_ = new QPushButton(QStringLiteral("Clear Curve"), page);
    amdVfClearPlotBtn_->setObjectName(QStringLiteral("r9D06AmdVfClearPlotBtn"));
    amdVfExportCsvBtn_ = new QPushButton(QStringLiteral("Export V/F CSV..."), page);
    amdVfExportCsvBtn_->setObjectName(QStringLiteral("r9D06AmdVfExportCsvBtn"));
    msrRow->addWidget(amdVfReadMsrBtn_);
    msrRow->addWidget(new QLabel(QStringLiteral("Raw MSR (hex):"), page));
    msrRow->addWidget(amdVfRawMsrEdit_);
    msrRow->addWidget(amdVfOfflineZen5Check_);
    msrRow->addWidget(amdVfDecodeMsrBtn_);
    msrRow->addWidget(amdVfClearPlotBtn_);
    msrRow->addWidget(amdVfExportCsvBtn_);
    layout->addLayout(msrRow);

    auto *modelRow = new QHBoxLayout();
    amdVfElapsedSpin_ = new QDoubleSpinBox(page);
    amdVfElapsedSpin_->setObjectName(QStringLiteral("r9D06AmdVfElapsedSpin"));
    amdVfElapsedSpin_->setRange(0.0, 1000.0);
    amdVfElapsedSpin_->setDecimals(3);
    amdVfElapsedSpin_->setValue(10.0);
    amdVfFeaturesEdit_ = new QLineEdit(QStringLiteral("50,1.2,100,65,1,1,1,1,1,1,1,1"), page);
    amdVfFeaturesEdit_->setObjectName(QStringLiteral("r9D06AmdVfFeaturesEdit"));
    amdVfEvalModelsBtn_ = new QPushButton(QStringLiteral("Evaluate V/F Models"), page);
    amdVfEvalModelsBtn_->setObjectName(QStringLiteral("r9D06AmdVfEvalModelsBtn"));
    amdVfShutdownWorkersBtn_ = new QPushButton(QStringLiteral("Audit Worker Shutdown"), page);
    amdVfShutdownWorkersBtn_->setObjectName(QStringLiteral("r9D06AmdVfShutdownWorkersBtn"));
    modelRow->addWidget(new QLabel(QStringLiteral("Elapsed s:"), page));
    modelRow->addWidget(amdVfElapsedSpin_);
    modelRow->addWidget(new QLabel(QStringLiteral("Model Feats:"), page));
    modelRow->addWidget(amdVfFeaturesEdit_, 1);
    modelRow->addWidget(amdVfEvalModelsBtn_);
    modelRow->addWidget(amdVfShutdownWorkersBtn_);
    layout->addLayout(modelRow);

    amdVfModelLbl_ = new QLabel(QStringLiteral("Models: not evaluated yet (all empirical models carry empirical_model_unverified=true)."), page);
    amdVfModelLbl_->setObjectName(QStringLiteral("r9D06AmdVfModelLbl"));
    amdVfModelLbl_->setWordWrap(true);
    layout->addWidget(amdVfModelLbl_);

    amdVfPlot_ = new R9SimpleCurveWidget(page);
    amdVfPlot_->setObjectName(QStringLiteral("r9D06AmdVfPlot"));
    amdVfPlot_->setTitle(QStringLiteral("AMD V/F Curve (MSR 0xC0010293 / Sweep Points)"));
    amdVfPlot_->setAxisLabels(QStringLiteral("Frequency (MHz)"), QStringLiteral("VID (mV)"));
    layout->addWidget(amdVfPlot_, 2);

    QStringList headers;
    headers << QStringLiteral("Point") << QStringLiteral("Raw MSR") << QStringLiteral("Freq (MHz)")
            << QStringLiteral("VID (mV)") << QStringLiteral("Provenance");
    amdVfTable_ = makeReadOnlyTable(headers, QStringLiteral("r9D06AmdVfTable"), page);
    amdVfTable_->setMaximumHeight(150);
    layout->addWidget(amdVfTable_, 1);

    connect(amdVfButtonCombo_,
            static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this,
            &R9D06AmdOcPanel::updateAmdVfDispatchInfo);
    connect(amdVfReadMsrBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::sampleAmdVfMsrLive);
    connect(amdVfDecodeMsrBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::decodeAndPlotAmdVfMsrOffline);
    connect(amdVfClearPlotBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::clearAmdVfCurve);
    connect(amdVfEvalModelsBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::evaluateAmdVfModelsOffline);
    connect(amdVfShutdownWorkersBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::shutdownAmdVfPoolAction);
    connect(amdVfExportCsvBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::onExportAmdVfCsvClicked);
    return page;
}

void R9D06AmdOcPanel::updateAmdVfDispatchInfo() {
    if (!amdVfButtonCombo_ || !amdVfDispatchLbl_) return;
    syncPlatformContextFromUi();
    const int idx = std::max(0, std::min(12, amdVfButtonCombo_->currentIndex()));
    const core::AmdVfButtonDispatch disp =
        core::resolveAmdVfButtonDispatch(platformCtx_, kAmdVfButtons[idx].button);
    amdVfDispatchLbl_->setText(
        QStringLiteral("helper=%1 | raphael=%2 | tr5=%3 | threads=%4")
            .arg(QString::fromLatin1(disp.helperName),
                 disp.usesRaphaelPath ? QStringLiteral("true") : QStringLiteral("false"),
                 disp.usesTr5Path ? QStringLiteral("true") : QStringLiteral("false"),
                 disp.requiresLiveThreads ? QStringLiteral("true") : QStringLiteral("false")));
}

void R9D06AmdOcPanel::rebuildAmdVfCurvePlot() {
    if (!amdVfPlot_ || !amdVfTable_) return;
    amdVfTable_->setRowCount(0);
    QVector<QPointF> pts;
    pts.reserve(amdVfPoints_.size());
    for (int i = 0; i < amdVfPoints_.size(); ++i) {
        const VfPlotPoint &pt = amdVfPoints_.at(i);
        pts.push_back(QPointF(pt.freqMhz, pt.vidMv));
        QStringList cells;
        cells << pt.label
              << pt.rawHex
              << QString::number(pt.freqMhz, 'f', 1)
              << QString::number(pt.vidMv, 'f', 1)
              << QStringLiteral("empirical_model_unverified=true");
        setTableRow(amdVfTable_, i, cells);
    }
    amdVfPlot_->clearSeries();
    if (!pts.isEmpty()) {
        std::sort(pts.begin(), pts.end(), [](const QPointF &a, const QPointF &b) {
            return a.x() < b.x();
        });
        amdVfPlot_->addSeries(R9SimpleCurveWidget::Series(
            QStringLiteral("V/F (mV vs MHz)"), QColor(0x4f, 0xc3, 0xf7), pts, true));
    }
}

bool R9D06AmdOcPanel::sampleAmdVfMsrLive() {
    if (!ctx_.transports.hasLowLevel()) {
        setStatus(QStringLiteral("Live MSR 0xC0010293 read unavailable: no low-level bus attached."), -ENODEV);
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("AMD V/F MSR read"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    syncPlatformContextFromUi();
    const unsigned cpu = static_cast<unsigned>(cpuSpin_->value());
    std::uint64_t raw = 0;
    const int rc = ctx_.transports.lowLevel->msrRead(cpu, 0xc0010293u, raw);
    if (rc != 0) {
        setStatus(QStringLiteral("MSR 0xC0010293 read failed on CPU %1 (errno=%2).").arg(cpu).arg(rc), rc);
        return false;
    }
    const bool isZen5 = (amdVfOfflineZen5Check_ && amdVfOfflineZen5Check_->isChecked()) ||
                        isZen5PlatformContext(platformCtx_) ||
                        core::isAmdZen5Bus(*ctx_.transports.lowLevel, cpu);
    core::AmdVfCoreSample sample;
    const int drc = core::decodeAmdMsrC0010293(raw, sample, isZen5);
    if (drc != 0) {
        setStatus(isZen5
                      ? QStringLiteral("MSR 0xC0010293 decode rejected (fid12==0, errno=%1).").arg(drc)
                      : QStringLiteral("MSR 0xC0010293 decode rejected (did==0, errno=%1).").arg(drc),
                  drc);
        return false;
    }
    VfPlotPoint pt;
    pt.label = QStringLiteral("CPU%1#%2").arg(cpu).arg(amdVfPoints_.size() + 1);
    pt.rawHex = formatHex(raw, raw > UINT32_MAX ? 16 : 8);
    pt.freqMhz = static_cast<double>(sample.freqMhz);
    pt.vidMv = static_cast<double>(sample.vidMv);
    amdVfPoints_.push_back(pt);
    amdVfRawMsrEdit_->setText(pt.rawHex);
    rebuildAmdVfCurvePlot();
    setStatus(QStringLiteral("Sampled live MSR 0xC0010293 on CPU %1 (%2): %3 MHz @ %4 mV.")
                  .arg(cpu)
                  .arg(isZen5 ? QStringLiteral("Zen5") : QStringLiteral("pre-Zen5"))
                  .arg(sample.freqMhz)
                  .arg(sample.vidMv),
              0);
    return true;
}

bool R9D06AmdOcPanel::decodeAndPlotAmdVfMsrOffline() {
    syncPlatformContextFromUi();
    std::uint64_t raw = 0;
    if (!parseHexU64Strict(amdVfRawMsrEdit_->text(), raw, std::numeric_limits<std::uint64_t>::max())) {
        setStatus(QStringLiteral("Invalid hex MSR 0xC0010293 value."), -EINVAL);
        return false;
    }
    const bool isZen5 = amdVfOfflineZen5Check_
        ? amdVfOfflineZen5Check_->isChecked()
        : isZen5PlatformContext(platformCtx_);
    core::AmdVfCoreSample sample;
    const int rc = core::decodeAmdMsrC0010293(raw, sample, isZen5);
    if (rc != 0) {
        setStatus(isZen5
                      ? QStringLiteral("MSR 0xC0010293 rejected (fid12==0 guard, errno=%1).").arg(rc)
                      : QStringLiteral("MSR 0xC0010293 rejected (did==0 guard, errno=%1).").arg(rc),
                  rc);
        return false;
    }
    VfPlotPoint pt;
    pt.label = QStringLiteral("Point#%1").arg(amdVfPoints_.size() + 1);
    pt.rawHex = formatHex(raw, raw > UINT32_MAX ? 16 : 8);
    pt.freqMhz = static_cast<double>(sample.freqMhz);
    pt.vidMv = static_cast<double>(sample.vidMv);
    amdVfPoints_.push_back(pt);
    rebuildAmdVfCurvePlot();
    setStatus(QStringLiteral("Plotted decoded MSR 0xC0010293 (%1): %2 MHz @ %3 mV.")
                  .arg(isZen5 ? QStringLiteral("Zen5") : QStringLiteral("pre-Zen5"))
                  .arg(sample.freqMhz)
                  .arg(sample.vidMv),
              0);
    return true;
}

void R9D06AmdOcPanel::evaluateAmdVfModelsOffline() {
    std::vector<double> feats;
    if (!parseDoubleList(amdVfFeaturesEdit_->text(), feats)) {
        setStatus(QStringLiteral("Invalid AMD V/F model feature CSV."), -EINVAL);
        return;
    }
    const double score = core::computeAllRoundPerfStepScore(amdVfElapsedSpin_->value());
    bool u1 = false, u2 = false, u3 = false, u4 = false;
    const double thresh = core::computeAmdVfCurrentThresh(feats, u1);
    const double freq2c = core::computeAmdVfFreq2c(feats, u2);
    const double voltc = core::computeAmdVfVoltc(feats, u3);
    const double silQual = core::computeAmdVfSilQuality(feats, u4);
    amdVfModelLbl_->setText(
        QStringLiteral("Score=%1 | CurrentThresh=%2 | Freq2c=%3 | Voltc=%4 mV | SilQuality=%5 | empirical_model_unverified=%6")
            .arg(score, 0, 'f', 3)
            .arg(thresh, 0, 'f', 3)
            .arg(freq2c, 0, 'f', 2)
            .arg(voltc, 0, 'f', 2)
            .arg(silQual, 0, 'f', 4)
            .arg((u1 && u2 && u3 && u4) ? QStringLiteral("true") : QStringLiteral("false")));
    setStatus(QStringLiteral("Evaluated AMD V/F models (empirical_model_unverified=true)."), 0);
}

void R9D06AmdOcPanel::clearAmdVfCurve() {
    amdVfPoints_.clear();
    rebuildAmdVfCurvePlot();
    setStatus(QStringLiteral("Cleared AMD V/F curve points."), 0);
}

void R9D06AmdOcPanel::shutdownAmdVfPoolAction() {
    amdVfPool_.workers.clear();
    for (int i = 0; i < 4; ++i) {
        core::AmdVfWorkerRecord rec;
        rec.kind = core::AmdVfWorkerKind::WorkingThread;
        rec.running = true;
        amdVfPool_.workers.push_back(rec);
    }
    amdVfPool_.threadsLeft.store(4);
    (void)core::completeAmdVfWorkingThread(amdVfPool_);
    core::shutdownAmdVfWorkers(amdVfPool_, executionMode());
    amdVfModelLbl_->setText(
        QStringLiteral("Worker Pool Shutdown | deleted=%1 | leaked=%2 | selfDeleteLater=%3 | threadsLeft=%4")
            .arg(amdVfPool_.deletedWorkerCount)
            .arg(amdVfPool_.leakedWorkerCount)
            .arg(amdVfPool_.selfDeleteLaterCount)
            .arg(amdVfPool_.threadsLeft.load()));
    setStatus(QStringLiteral("Audited AMD V/F worker shutdown (leaked=%1).").arg(amdVfPool_.leakedWorkerCount), 0);
}

core::AmdVfCsvExportResult R9D06AmdOcPanel::exportAmdVfCsv(const QString &filePath) {
    std::vector<std::vector<std::string>> allCoreRows;
    if (!amdVfPoints_.isEmpty()) {
        std::vector<std::string> hdr;
        hdr.push_back("point");
        hdr.push_back("raw_msr");
        hdr.push_back("freq_mhz");
        hdr.push_back("vid_mv");
        allCoreRows.push_back(hdr);
        for (int i = 0; i < amdVfPoints_.size(); ++i) {
            std::vector<std::string> r;
            r.push_back(amdVfPoints_.at(i).label.toStdString());
            r.push_back(amdVfPoints_.at(i).rawHex.toStdString());
            r.push_back(QString::number(amdVfPoints_.at(i).freqMhz, 'f', 1).toStdString());
            r.push_back(QString::number(amdVfPoints_.at(i).vidMv, 'f', 1).toStdString());
            allCoreRows.push_back(r);
        }
    }
    core::AmdVfCsvExportResult res =
        core::exportAmdVfCsvBundle(allCoreRows, std::vector<std::vector<std::string>>(), std::vector<std::vector<std::string>>());
    if (res.error != 0) {
        setStatus(QStringLiteral("AMD V/F CSV export: %1").arg(QString::fromStdString(res.dialogBody)), res.error);
        return res;
    }
    if (!res.writtenPayloads.empty()) {
        QString err;
        const bool saved = r9SaveTextFileOrPrompt(
            this,
            QStringLiteral("Export AMD V/F CSV"),
            QStringLiteral("CSV Files (*.csv);;All Files (*)"),
            QString::fromStdString(res.writtenPayloads.front()),
            filePath,
            ctx_.suppressDialogs,
            &err);
        if (!saved) {
            res.error = -EIO;
            res.dialogTitle = "Error";
            res.dialogBody = err.toStdString();
            setStatus(QStringLiteral("Failed to write AMD V/F CSV: %1").arg(err), -EIO);
            return res;
        }
    }
    setStatus(QStringLiteral("Exported AMD V/F CSV (%1 points).").arg(amdVfPoints_.size()), 0);
    return res;
}

void R9D06AmdOcPanel::onExportAmdVfCsvClicked() {
    (void)exportAmdVfCsv();
}

// ============================================================================
// Tab 9: granite-audit (CRITICAL HONESTY INVARIANT: ALWAYS false!)
// ============================================================================

QWidget *R9D06AmdOcPanel::buildGraniteAuditTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("r9D06TabGraniteAudit"));
    auto *layout = new QVBoxLayout(page);

    graniteHonestyBanner_ = r9MakeStatusBanner(page, QStringLiteral("r9D06GraniteHonestyBanner"));
    layout->addWidget(graniteHonestyBanner_);

    auto *invRow = new QHBoxLayout();
    graniteSameBootLbl_ = new QLabel(QStringLiteral("same_boot_verified=false"), page);
    graniteSameBootLbl_->setObjectName(QStringLiteral("r9D06GraniteSameBootLbl"));
    graniteSameBootLbl_->setFrameShape(QFrame::StyledPanel);
    graniteSameBootLbl_->setMargin(4);

    graniteMp5CommitLbl_ = new QLabel(QStringLiteral("mp5_commit_verified=false"), page);
    graniteMp5CommitLbl_->setObjectName(QStringLiteral("r9D06GraniteMp5CommitLbl"));
    graniteMp5CommitLbl_->setFrameShape(QFrame::StyledPanel);
    graniteMp5CommitLbl_->setMargin(4);

    invRow->addWidget(graniteSameBootLbl_);
    invRow->addWidget(graniteMp5CommitLbl_);
    invRow->addStretch(1);
    layout->addLayout(invRow);

    auto *ctrlRow = new QHBoxLayout();
    graniteVersionCombo_ = new QComboBox(page);
    graniteVersionCombo_->setObjectName(QStringLiteral("r9D06GraniteVersionCombo"));
    graniteVersionCombo_->addItem(QStringLiteral("0x00620105 (1-CCD, 1828 B)"), 0x00620105u);
    graniteVersionCombo_->addItem(QStringLiteral("0x00620205 (2-CCD, 2452 B)"), 0x00620205u);

    graniteFilterCombo_ = new QComboBox(page);
    graniteFilterCombo_->setObjectName(QStringLiteral("r9D06GraniteFilterCombo"));
    graniteFilterCombo_->addItem(QStringLiteral("All 301 Common Words"), 0);
    graniteFilterCombo_->addItem(QStringLiteral("41 Unit-Anchored Static Ref"), 1);
    graniteFilterCombo_->addItem(QStringLiteral("19 Traced Uncalibrated Raw"), 2);
    graniteFilterCombo_->addItem(QStringLiteral("241 Unlabelled Raw"), 3);
    graniteFilterCombo_->addItem(QStringLiteral("30 Array Rows (18 Core + 12 Target)"), 4);
    graniteFilterCombo_->addItem(QStringLiteral("4 Open Boundaries (x-unknown)"), 5);

    graniteAuditBtn_ = new QPushButton(QStringLiteral("Run Granite Audit (Read-Only)"), page);
    graniteAuditBtn_->setObjectName(QStringLiteral("r9D06GraniteAuditBtn"));
    graniteSynthZeroBtn_ = new QPushButton(QStringLiteral("Load Zero Table (Offline)"), page);
    graniteSynthZeroBtn_->setObjectName(QStringLiteral("r9D06GraniteSynthZeroBtn"));
    graniteExportJsonBtn_ = new QPushButton(QStringLiteral("Export Granite Audit JSON..."), page);
    graniteExportJsonBtn_->setObjectName(QStringLiteral("r9D06GraniteExportJsonBtn"));

    ctrlRow->addWidget(new QLabel(QStringLiteral("Version:"), page));
    ctrlRow->addWidget(graniteVersionCombo_);
    ctrlRow->addWidget(new QLabel(QStringLiteral("View:"), page));
    ctrlRow->addWidget(graniteFilterCombo_);
    ctrlRow->addWidget(graniteAuditBtn_);
    ctrlRow->addWidget(graniteSynthZeroBtn_);
    ctrlRow->addWidget(graniteExportJsonBtn_);
    layout->addLayout(ctrlRow);

    graniteRawHexEdit_ = new QPlainTextEdit(page);
    graniteRawHexEdit_->setObjectName(QStringLiteral("r9D06GraniteRawHexEdit"));
    graniteRawHexEdit_->setMaximumHeight(68);
    graniteRawHexEdit_->setPlaceholderText(QStringLiteral("Paste Granite PM raw hex payload (1828 B for 0x620105 or 2452 B for 0x620205)"));
    layout->addWidget(graniteRawHexEdit_);

    graniteSummaryLbl_ = new QLabel(QStringLiteral("Granite Audit: ready (strictly read-only; same_boot_verified=false, mp5_commit_verified=false)."), page);
    graniteSummaryLbl_->setObjectName(QStringLiteral("r9D06GraniteSummaryLbl"));
    graniteSummaryLbl_->setWordWrap(true);
    layout->addWidget(graniteSummaryLbl_);

    QStringList headers;
    headers << QStringLiteral("ID / Index") << QStringLiteral("Classification") << QStringLiteral("Raw / Evidence")
            << QStringLiteral("Value / Unit") << QStringLiteral("Provenance Flags");
    graniteTable_ = makeReadOnlyTable(headers, QStringLiteral("r9D06GraniteTable"), page);
    layout->addWidget(graniteTable_, 1);

    connect(graniteAuditBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::runGraniteAuditFromUi);
    connect(graniteSynthZeroBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::loadSyntheticGraniteZeroTable);
    connect(graniteExportJsonBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::onExportGraniteAuditClicked);
    connect(graniteFilterCombo_,
            static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this,
            &R9D06AmdOcPanel::populateGraniteAuditTable);
    return page;
}

void R9D06AmdOcPanel::updateGraniteHonestyUi() {
    // Non-negotiable honesty invariant: NEVER flip these to true under any path.
    lastGraniteAudit_.sameBootVerified = false;
    lastGraniteAudit_.mp5CommitVerified = false;
    lastGraniteAudit_.physicalCoreBindingVerified = false;
    lastGraniteAudit_.physicalUnitVerified = false;
    lastGraniteAudit_.runtimeWriteEnabled = false;

    const QString bannerText = QStringLiteral(
        "CRITICAL HONESTY INVARIANT (Read-Only): same_boot_verified=false | mp5_commit_verified=false | "
        "physical_core_binding_verified=false | physical_unit_verified=false | runtime_write_enabled=false");
    if (graniteHonestyBanner_) {
        r9SetStatusBanner(graniteHonestyBanner_, bannerText, false);
    }
    if (graniteSameBootLbl_) {
        graniteSameBootLbl_->setText(QStringLiteral("same_boot_verified=false"));
    }
    if (graniteMp5CommitLbl_) {
        graniteMp5CommitLbl_->setText(QStringLiteral("mp5_commit_verified=false"));
    }
}

bool R9D06AmdOcPanel::runGraniteAuditFromBytes(const std::vector<std::uint8_t> &bytes,
                                               std::uint32_t version) {
    core::GranitePmRawAudit audit = core::classifyGranitePmRawAudit(bytes, version);
    // Re-assert mandatory false invariants unconditionally.
    audit.sameBootVerified = false;
    audit.mp5CommitVerified = false;
    audit.physicalCoreBindingVerified = false;
    audit.physicalUnitVerified = false;
    audit.runtimeWriteEnabled = false;

    lastGraniteAudit_ = audit;
    lastGraniteAuditJson_ = QString::fromStdString(core::granitePmRawAuditJson(lastGraniteAudit_));
    updateGraniteHonestyUi();
    populateGraniteAuditTable();

    if (audit.error != 0 && audit.error != -EDOM) {
        graniteSummaryLbl_->setText(
            QStringLiteral("Audit rejected (errno=%1): %2 | same_boot_verified=false | mp5_commit_verified=false")
                .arg(audit.error).arg(QString::fromStdString(audit.detail)));
        setStatus(QStringLiteral("Granite PM raw audit failed (errno=%1): %2")
                      .arg(audit.error).arg(QString::fromStdString(audit.detail)),
                  audit.error);
        return false;
    }

    graniteSummaryLbl_->setText(
        QStringLiteral("Version %1 | %2 B | Common %3 (unit=%4, traced=%5, unlabelled=%6) | "
                       "Array %7 (unit=%8, traced=%9) | Non-finite(-EDOM)=%10 | "
                       "same_boot_verified=false | mp5_commit_verified=false")
            .arg(formatHex(audit.version, 8))
            .arg(audit.capturedBytes)
            .arg(audit.commonWordCount)
            .arg(audit.unitAnchoredCommonCount)
            .arg(audit.tracedUncalibratedCommonCount)
            .arg(audit.unlabelledCommonCount)
            .arg(audit.arrayRowCount)
            .arg(audit.unitAnchoredArrayRowCount)
            .arg(audit.tracedUncalibratedArrayRowCount)
            .arg(audit.nonFiniteWordCount));
    setStatus(QStringLiteral("Granite PM raw audit complete (same_boot_verified=false, mp5_commit_verified=false)."), 0);
    return true;
}

bool R9D06AmdOcPanel::runGraniteAuditFromUi() {
    const std::uint32_t ver = graniteVersionCombo_->currentData().toUInt();
    std::vector<std::uint8_t> bytes;
    if (!parseHexBytesStrict(graniteRawHexEdit_->toPlainText(), bytes)) {
        updateGraniteHonestyUi();
        setStatus(QStringLiteral("Invalid hex payload for Granite PM raw audit."), -EINVAL);
        return false;
    }
    return runGraniteAuditFromBytes(bytes, ver);
}

void R9D06AmdOcPanel::loadSyntheticGraniteZeroTable() {
    const std::uint32_t ver = graniteVersionCombo_->currentData().toUInt();
    const std::size_t expectedLen = core::amdPmTableSize(ver);
    if (expectedLen == 0u) {
        setStatus(QStringLiteral("Unsupported Granite table version."), -ENOTSUP);
        return;
    }
    const std::vector<std::uint8_t> zeros(expectedLen, 0u);
    graniteRawHexEdit_->setPlainText(QString(static_cast<int>(expectedLen * 2u), QLatin1Char('0')));
    (void)runGraniteAuditFromBytes(zeros, ver);
}

void R9D06AmdOcPanel::populateGraniteAuditTable() {
    if (!graniteTable_) return;
    graniteTable_->setRowCount(0);
    const int filterMode = graniteFilterCombo_ ? graniteFilterCombo_->currentIndex() : 0;
    const QString invFlags = QStringLiteral("same_boot_verified=false; mp5_commit_verified=false; calibrated=false");
    int row = 0;

    if (filterMode == 5 || lastGraniteAudit_.commonWords.empty()) {
        const std::vector<core::GraniteOpenBoundaryRecord> &bounds =
            lastGraniteAudit_.openBoundaries.empty()
                ? core::r8GraniteXUnknownBoundaries()
                : lastGraniteAudit_.openBoundaries;
        for (std::size_t i = 0; i < bounds.size(); ++i) {
            QStringList cells;
            cells << QString::fromStdString(bounds[i].gapId)
                  << QStringLiteral("open_boundary (unresolved)")
                  << QString::fromStdString(bounds[i].staticEvidence)
                  << QString::fromStdString(bounds[i].title)
                  << QStringLiteral("same_boot_verified=false; mp5_commit_verified=false; resolved=false");
            setTableRow(graniteTable_, row++, cells);
        }
        return;
    }

    if (filterMode == 4) {
        for (std::size_t i = 0; i < lastGraniteAudit_.arrayRows.size(); ++i) {
            const core::GranitePmArrayRowAuditEntry &r = lastGraniteAudit_.arrayRows[i];
            QStringList cells;
            cells << QStringLiteral("%1[%2]").arg(r.isTarget ? QStringLiteral("target") : QStringLiteral("core")).arg(r.row)
                  << QString::fromLatin1(graniteClassLabel(r.classification))
                  << QStringLiteral("%1 slots @ word %2").arg(r.slotCount).arg(r.firstWordIndex)
                  << QStringLiteral("%1 (%2)").arg(QString::fromStdString(r.name), QString::fromStdString(r.unit))
                  << invFlags;
            setTableRow(graniteTable_, row++, cells);
        }
        return;
    }

    for (std::size_t i = 0; i < lastGraniteAudit_.commonWords.size(); ++i) {
        const core::GranitePmCommonAuditEntry &e = lastGraniteAudit_.commonWords[i];
        if (filterMode == 1 && e.classification != core::GranitePmWordClass::CalibratedFirmwareUnit) continue;
        if (filterMode == 2 && e.classification != core::GranitePmWordClass::TracedUncalibratedRaw) continue;
        if (filterMode == 3 && e.classification != core::GranitePmWordClass::UnlabelledRawWord) continue;
        QStringList cells;
        cells << QStringLiteral("word[%1] (%2)").arg(e.index).arg(formatHex(e.byteOffset, 4))
              << QString::fromLatin1(graniteClassLabel(e.classification))
              << QString::fromStdString(e.rawHex)
              << (e.error == 0
                      ? QStringLiteral("%1 [%2] %3")
                            .arg(e.value, 0, 'g', 8)
                            .arg(QString::fromStdString(e.unit), QString::fromStdString(e.name))
                      : QStringLiteral("NON-FINITE (-EDOM) [%1]").arg(QString::fromStdString(e.unit)))
              << invFlags;
        setTableRow(graniteTable_, row++, cells);
    }
}

bool R9D06AmdOcPanel::exportGraniteAuditJson(const QString &filePath) {
    updateGraniteHonestyUi();
    lastGraniteAuditJson_ = QString::fromStdString(core::granitePmRawAuditJson(lastGraniteAudit_));
    QString err;
    const bool ok = r9SaveTextFileOrPrompt(
        this,
        QStringLiteral("Export Granite PM Raw Audit JSON"),
        QStringLiteral("JSON Files (*.json);;All Files (*)"),
        lastGraniteAuditJson_,
        filePath,
        ctx_.suppressDialogs,
        &err);
    if (!ok) {
        setStatus(QStringLiteral("Failed to export Granite audit JSON: %1").arg(err), -EIO);
        return false;
    }
    setStatus(QStringLiteral("Exported Granite PM Raw Audit JSON (same_boot_verified=false, mp5_commit_verified=false)."), 0);
    return true;
}

void R9D06AmdOcPanel::onExportGraniteAuditClicked() {
    (void)exportGraniteAuditJson();
}

// ============================================================================
// Tab 10: tr5-fallback (tr5_mb, tr5_mb2, rw_ecram, WRX90E mbec-1405)
// ============================================================================

QWidget *R9D06AmdOcPanel::buildTr5FallbackTab() {
    auto *inner = new QWidget(this);
    inner->setObjectName(QStringLiteral("r9D06TabTr5Fallback"));
    auto *layout = new QVBoxLayout(inner);

    auto *cfgBox = new QGroupBox(QStringLiteral("TR5 / WRX90E Panel Configuration"), inner);
    auto *cfgRow = new QHBoxLayout(cfgBox);
    tr5UseMb2Check_ = new QCheckBox(QStringLiteral("Use Named tr5_mb2"), cfgBox); tr5UseMb2Check_->setObjectName(QStringLiteral("r9D06Tr5UseMb2Check"));
    tr5Probe6cCheck_ = new QCheckBox(QStringLiteral("probe_6c"), cfgBox); tr5Probe6cCheck_->setObjectName(QStringLiteral("r9D06Tr5Probe6cCheck"));
    tr5ProbeD2Check_ = new QCheckBox(QStringLiteral("probe_d2"), cfgBox); tr5ProbeD2Check_->setObjectName(QStringLiteral("r9D06Tr5ProbeD2Check"));
    tr5Probe88Check_ = new QCheckBox(QStringLiteral("probe_88 (0x88 else 0x84)"), cfgBox); tr5Probe88Check_->setObjectName(QStringLiteral("r9D06Tr5Probe88Check")); tr5Probe88Check_->setChecked(true);
    tr5ProbeA0Check_ = new QCheckBox(QStringLiteral("probe_a0 (0xa0 else 0x90)"), cfgBox); tr5ProbeA0Check_->setObjectName(QStringLiteral("r9D06Tr5ProbeA0Check")); tr5ProbeA0Check_->setChecked(true);
    tr5ParentLlCheck_ = new QCheckBox(QStringLiteral("vrmParentTr5LlFlag"), cfgBox); tr5ParentLlCheck_->setObjectName(QStringLiteral("r9D06Tr5ParentLlCheck"));
    cfgRow->addWidget(tr5UseMb2Check_);
    cfgRow->addWidget(tr5Probe6cCheck_);
    cfgRow->addWidget(tr5ProbeD2Check_);
    cfgRow->addWidget(tr5Probe88Check_);
    cfgRow->addWidget(tr5ProbeA0Check_);
    cfgRow->addWidget(tr5ParentLlCheck_);
    layout->addWidget(cfgBox);

    // First Apply (12 rails + Enable)
    auto *firstBox = new QGroupBox(QStringLiteral("First Apply (12 Voltage/Offset Rails + Bank 2 Enable)"), inner);
    auto *fg = new QGridLayout(firstBox);
    for (std::size_t i = 0; i < 12u; ++i) {
        const int r = static_cast<int>(i / 3u);
        const int c = static_cast<int>((i % 3u) * 2u);
        fg->addWidget(new QLabel(QString::fromLatin1(kTr5FirstFields[i].label), firstBox), r, c);
        tr5FirstEdits_[i] = new QLineEdit(firstBox);
        tr5FirstEdits_[i]->setObjectName(QStringLiteral("r9D06Tr5_%1").arg(QString::fromLatin1(kTr5FirstFields[i].control)));
        fg->addWidget(tr5FirstEdits_[i], r, c + 1);
    }
    tr5EnableCheck_ = new QCheckBox(QStringLiteral("Enable (Bank 2 0x5c/0x5d)"), firstBox);
    tr5EnableCheck_->setObjectName(QStringLiteral("r9D06Tr5EnableCheck"));
    tr5ApplyFirstBtn_ = new QPushButton(QStringLiteral("Apply TR5 First (Writes EC/VRM)"), firstBox);
    tr5ApplyFirstBtn_->setObjectName(QStringLiteral("r9D06Tr5ApplyFirstBtn"));
    fg->addWidget(tr5EnableCheck_, 4, 0, 1, 3);
    fg->addWidget(tr5ApplyFirstBtn_, 4, 3, 1, 3);
    layout->addWidget(firstBox);

    // Second Apply (8 LL/OCP fields)
    auto *secBox = new QGroupBox(QStringLiteral("Second Apply (Load-Line 1..8 & OCP Limits)"), inner);
    auto *sg = new QGridLayout(secBox);
    for (std::size_t i = 0; i < 8u; ++i) {
        const int r = static_cast<int>(i / 4u);
        const int c = static_cast<int>((i % 4u) * 2u);
        sg->addWidget(new QLabel(QString::fromLatin1(kTr5SecondFields[i].label), secBox), r, c);
        tr5SecondEdits_[i] = new QLineEdit(secBox);
        tr5SecondEdits_[i]->setObjectName(QStringLiteral("r9D06Tr5_%1").arg(QString::fromLatin1(kTr5SecondFields[i].control)));
        sg->addWidget(tr5SecondEdits_[i], r, c + 1);
    }
    tr5ApplySecondBtn_ = new QPushButton(QStringLiteral("Apply TR5 Second (Writes VRM LL/OCP)"), secBox);
    tr5ApplySecondBtn_->setObjectName(QStringLiteral("r9D06Tr5ApplySecondBtn"));
    sg->addWidget(tr5ApplySecondBtn_, 2, 0, 1, 8);
    layout->addWidget(secBox);

    // BCLK + rw_ecram + mbec-1405
    auto *miscRow = new QHBoxLayout();
    auto *bclkBox = new QGroupBox(QStringLiteral("TR5 BCLK (FCH MMIO or Ext 0xd2)"), inner);
    auto *bh = new QHBoxLayout(bclkBox);
    tr5BclkClk1Edit_ = new QLineEdit(bclkBox); tr5BclkClk1Edit_->setObjectName(QStringLiteral("r9D06Tr5BclkClk1Edit")); tr5BclkClk1Edit_->setPlaceholderText(QStringLiteral("CLK1 MHz (d1_5)"));
    tr5BclkClk0Edit_ = new QLineEdit(bclkBox); tr5BclkClk0Edit_->setObjectName(QStringLiteral("r9D06Tr5BclkClk0Edit")); tr5BclkClk0Edit_->setPlaceholderText(QStringLiteral("CLK0 MHz (d1_6)"));
    tr5ApplyBclkBtn_ = new QPushButton(QStringLiteral("Apply TR5 BCLK"), bclkBox); tr5ApplyBclkBtn_->setObjectName(QStringLiteral("r9D06Tr5ApplyBclkBtn"));
    bh->addWidget(tr5BclkClk1Edit_); bh->addWidget(tr5BclkClk0Edit_); bh->addWidget(tr5ApplyBclkBtn_);
    miscRow->addWidget(bclkBox, 1);

    auto *ecBox = new QGroupBox(QStringLiteral("WRX90E rw_ecram Write (Hex)"), inner);
    auto *eh = new QHBoxLayout(ecBox);
    tr5EcramOffEdit_ = new QLineEdit(ecBox); tr5EcramOffEdit_->setObjectName(QStringLiteral("r9D06Tr5EcramOffEdit")); tr5EcramOffEdit_->setPlaceholderText(QStringLiteral("Off"));
    tr5EcramValEdit_ = new QLineEdit(ecBox); tr5EcramValEdit_->setObjectName(QStringLiteral("r9D06Tr5EcramValEdit")); tr5EcramValEdit_->setPlaceholderText(QStringLiteral("Val"));
    tr5EcramBankEdit_ = new QLineEdit(ecBox); tr5EcramBankEdit_->setObjectName(QStringLiteral("r9D06Tr5EcramBankEdit")); tr5EcramBankEdit_->setPlaceholderText(QStringLiteral("Bank"));
    tr5EcramWriteBtn_ = new QPushButton(QStringLiteral("Write EC RAM"), ecBox); tr5EcramWriteBtn_->setObjectName(QStringLiteral("r9D06Tr5EcramWriteBtn"));
    eh->addWidget(tr5EcramOffEdit_); eh->addWidget(tr5EcramValEdit_); eh->addWidget(tr5EcramBankEdit_); eh->addWidget(tr5EcramWriteBtn_);
    miscRow->addWidget(ecBox, 1);

    tr5ShowMbecBtn_ = new QPushButton(QStringLiteral("Show mbec-1405 Boundaries (RO)"), inner);
    tr5ShowMbecBtn_->setObjectName(QStringLiteral("r9D06Tr5ShowMbecBtn"));
    miscRow->addWidget(tr5ShowMbecBtn_);
    layout->addLayout(miscRow);

    QStringList headers;
    headers << QStringLiteral("Control / Gap ID") << QStringLiteral("Label")
            << QStringLiteral("Target / Evidence") << QStringLiteral("Encoded / Status");
    tr5ResultTable_ = makeReadOnlyTable(headers, QStringLiteral("r9D06Tr5ResultTable"), inner);
    tr5ResultTable_->setMinimumHeight(140);
    layout->addWidget(tr5ResultTable_, 1);

    connect(tr5ApplyFirstBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::applyTr5FirstLive);
    connect(tr5ApplySecondBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::applyTr5SecondLive);
    connect(tr5ApplyBclkBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::applyTr5BclkLive);
    connect(tr5EcramWriteBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::applyRwEcramWriteLive);
    connect(tr5ShowMbecBtn_, &QPushButton::clicked, this, &R9D06AmdOcPanel::showMbec1405Boundaries);

    return wrapInScrollArea(inner, this);
}

void R9D06AmdOcPanel::populateTr5FieldEvents(const QString &opName,
                                             const std::vector<core::R8Tr5FieldEvent> &events,
                                             const QString &summary) {
    if (!tr5ResultTable_) return;
    tr5ResultTable_->setRowCount(0);
    QStringList sumRow;
    sumRow << opName << QStringLiteral("Summary") << summary << QStringLiteral("done");
    setTableRow(tr5ResultTable_, 0, sumRow);
    for (std::size_t i = 0; i < events.size(); ++i) {
        const core::R8Tr5FieldEvent &ev = events[i];
        QStringList cells;
        cells << QString::fromStdString(ev.control)
              << QString::fromStdString(ev.label)
              << (ev.blocked ? QStringLiteral("blocked by %1").arg(QString::fromStdString(ev.blocker))
                             : QString::fromStdString(ev.target))
              << QStringLiteral("%1 (err=%2)").arg(formatHex(ev.encodedValue, 4)).arg(ev.error);
        setTableRow(tr5ResultTable_, static_cast<int>(i + 1u), cells);
    }
}

bool R9D06AmdOcPanel::applyTr5FirstLive() {
    if (!ctx_.hasEc()) {
        setStatus(QStringLiteral("TR5 First Apply unavailable: no EC transport attached."), -ENODEV);
        return false;
    }
    std::map<std::string, std::string> edits;
    for (std::size_t i = 0; i < 12u; ++i) {
        const QString t = tr5FirstEdits_[i]->text().trimmed();
        if (!t.isEmpty()) {
            edits[kTr5FirstFields[i].control] = t.toStdString();
        }
    }
    const bool useMb2 = tr5UseMb2Check_->isChecked();
    if (!confirmWrite(QStringLiteral("TR5 First Apply"),
                      QStringLiteral("Apply %1 non-empty rails + Bank 2 Enable (%2) via %3?")
                          .arg(edits.size())
                          .arg(tr5EnableCheck_->isChecked() ? QStringLiteral("checked") : QStringLiteral("unchecked"),
                               useMb2 ? QStringLiteral("tr5_mb2") : QStringLiteral("tr5_mb")))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("TR5 First Apply"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }

    if (useMb2) {
        core::R8Clock *clk = ctx_.transports.clock
                                 ? ctx_.transports.clock.get()
                                 : (ctx_.transports.lowLevel ? &ctx_.transports.lowLevel->clock() : nullptr);
        if (!clk) {
            setStatus(QStringLiteral("tr5_mb2 unavailable: no clock attached."), -ENODEV);
            return false;
        }
        core::R8Tr5Mb2Controller ctrl(*ctx_.transports.ec, *clk, tr5Probe6cCheck_->isChecked(), gapsExecMode());
        core::R8Tr5Mb2FirstRequest req;
        req.edits = edits;
        req.enableChecked = tr5EnableCheck_->isChecked();
        const core::R8Tr5Mb2FirstResult res = ctrl.applyFirst(req);
        populateTr5FieldEvents(QStringLiteral("tr5_mb2.applyFirst"), res.fieldEvents, QString::fromStdString(res.detail));
        if (res.error != 0) {
            setStatus(QStringLiteral("tr5_mb2 First Apply failed (errno=%1): %2").arg(res.error).arg(QString::fromStdString(res.detail)), res.error);
            return false;
        }
        setStatus(QStringLiteral("tr5_mb2 First Apply succeeded (%1 events).").arg(res.fieldEvents.size()), 0);
        return true;
    }

    syncPlatformContextFromUi();
    int fchErr = 0;
    core::R8SmbusI2cTransport *fchSmb = resolveTr5FchSmb(ctx_.transports, platformCtx_.isAmd, &fchErr);
    if (!fchSmb || !ctx_.transports.hasLowLevel()) {
        const int err = (fchErr != 0) ? fchErr : -ENODEV;
        setStatus(QStringLiteral("tr5_mb fallback unavailable: requires EC, AMD FCH SMBus (never Intel 0xefa0 on AMD), and LowLevelBus."), err);
        return false;
    }
    core::R8Tr5MbFallbackConfig cfg;
    cfg.probe6c = tr5Probe6cCheck_->isChecked();
    cfg.probeD2 = tr5ProbeD2Check_->isChecked();
    cfg.probe88 = tr5Probe88Check_->isChecked();
    cfg.probeA0 = tr5ProbeA0Check_->isChecked();
    cfg.vrmParentTr5LlFlag = tr5ParentLlCheck_->isChecked();
    cfg.mode = gapsExecMode();

    core::R8Tr5MbFallbackController ctrl(*ctx_.transports.ec, *fchSmb, *ctx_.transports.lowLevel, cfg);
    core::R8Tr5MbFirstRequest req;
    req.edits = edits;
    req.enableChecked = tr5EnableCheck_->isChecked();
    lastTr5First_ = ctrl.applyFirst(req);
    populateTr5FieldEvents(QStringLiteral("tr5_mb.applyFirst"), lastTr5First_.fieldEvents, QString::fromStdString(lastTr5First_.detail));
    const int err = lastTr5First_.error != 0 ? lastTr5First_.error : lastTr5First_.resumeError;
    if (err != 0) {
        setStatus(QStringLiteral("tr5_mb First Apply failed (errno=%1): %2").arg(err).arg(QString::fromStdString(lastTr5First_.detail)), err);
        return false;
    }
    setStatus(QStringLiteral("tr5_mb First Apply succeeded (primary=%1, secondary=%2).")
                  .arg(formatHex(lastTr5First_.primaryAddr, 2), formatHex(lastTr5First_.secondaryAddr, 2)),
              0);
    return true;
}

bool R9D06AmdOcPanel::applyTr5SecondLive() {
    if (!ctx_.hasEc()) {
        setStatus(QStringLiteral("TR5 Second Apply unavailable: no EC transport attached."), -ENODEV);
        return false;
    }
    std::map<std::string, std::string> edits;
    for (std::size_t i = 0; i < 8u; ++i) {
        const QString t = tr5SecondEdits_[i]->text().trimmed();
        if (!t.isEmpty()) {
            edits[kTr5SecondFields[i].control] = t.toStdString();
        }
    }
    const bool useMb2 = tr5UseMb2Check_->isChecked();
    if (!confirmWrite(QStringLiteral("TR5 Second Apply (LL / OCP)"),
                      QStringLiteral("Write %1 load-line / OCP fields via %2?")
                          .arg(edits.size())
                          .arg(useMb2 ? QStringLiteral("tr5_mb2") : QStringLiteral("tr5_mb")))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("TR5 Second Apply"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }

    if (useMb2) {
        core::R8Clock *clk = ctx_.transports.clock
                                 ? ctx_.transports.clock.get()
                                 : (ctx_.transports.lowLevel ? &ctx_.transports.lowLevel->clock() : nullptr);
        if (!clk) {
            setStatus(QStringLiteral("tr5_mb2 unavailable: no clock attached."), -ENODEV);
            return false;
        }
        core::R8Tr5Mb2Controller ctrl(*ctx_.transports.ec, *clk, tr5Probe6cCheck_->isChecked(), gapsExecMode());
        const core::R8Tr5Mb2SecondResult res = ctrl.applySecond(
            tr5SecondEdits_[0]->text().trimmed().toStdString(),
            tr5SecondEdits_[4]->text().trimmed().toStdString());
        populateTr5FieldEvents(QStringLiteral("tr5_mb2.applySecond"), res.fieldEvents, QString::fromStdString(res.detail));
        const int err = res.error != 0 ? res.error : res.resumeError;
        if (err != 0) {
            setStatus(QStringLiteral("tr5_mb2 Second Apply failed (errno=%1): %2").arg(err).arg(QString::fromStdString(res.detail)), err);
            return false;
        }
        setStatus(QStringLiteral("tr5_mb2 Second Apply succeeded."), 0);
        return true;
    }

    syncPlatformContextFromUi();
    int fchErr = 0;
    core::R8SmbusI2cTransport *fchSmb = resolveTr5FchSmb(ctx_.transports, platformCtx_.isAmd, &fchErr);
    if (!fchSmb || !ctx_.transports.hasLowLevel()) {
        const int err = (fchErr != 0) ? fchErr : -ENODEV;
        setStatus(QStringLiteral("tr5_mb Second Apply unavailable: requires EC, AMD FCH SMBus (never Intel 0xefa0 on AMD), and LowLevelBus."), err);
        return false;
    }
    core::R8Tr5MbFallbackConfig cfg;
    cfg.probe6c = tr5Probe6cCheck_->isChecked();
    cfg.probeD2 = tr5ProbeD2Check_->isChecked();
    cfg.probe88 = tr5Probe88Check_->isChecked();
    cfg.probeA0 = tr5ProbeA0Check_->isChecked();
    cfg.vrmParentTr5LlFlag = tr5ParentLlCheck_->isChecked();
    cfg.mode = gapsExecMode();

    core::R8Tr5MbFallbackController ctrl(*ctx_.transports.ec, *fchSmb, *ctx_.transports.lowLevel, cfg);
    core::R8Tr5MbSecondRequest req;
    req.edits = edits;
    lastTr5Second_ = ctrl.applySecond(req);
    populateTr5FieldEvents(QStringLiteral("tr5_mb.applySecond"), lastTr5Second_.fieldEvents, QString::fromStdString(lastTr5Second_.detail));
    const int err = lastTr5Second_.error != 0 ? lastTr5Second_.error : lastTr5Second_.resumeError;
    if (err != 0) {
        setStatus(QStringLiteral("tr5_mb Second Apply failed (errno=%1): %2").arg(err).arg(QString::fromStdString(lastTr5Second_.detail)), err);
        return false;
    }
    setStatus(QStringLiteral("tr5_mb Second Apply succeeded (v0=%1, v1=%2, legacyLineEdit15Bug=%3).")
                  .arg(formatHex(lastTr5Second_.v0AddrUsed, 2),
                       formatHex(lastTr5Second_.v1AddrUsed, 2),
                       lastTr5Second_.legacyLineEdit15BugTriggered ? QStringLiteral("true") : QStringLiteral("false")),
              0);
    return true;
}

bool R9D06AmdOcPanel::applyTr5BclkLive() {
    if (!ctx_.hasEc() || !ctx_.transports.hasLowLevel()) {
        setStatus(QStringLiteral("TR5 BCLK unavailable: requires EC, AMD FCH SMBus, and LowLevelBus."), -ENODEV);
        return false;
    }
    const QString clk1 = tr5BclkClk1Edit_->text().trimmed();
    const QString clk0 = tr5BclkClk0Edit_->text().trimmed();
    if (!confirmWrite(QStringLiteral("Apply TR5 BCLK"),
                      QStringLiteral("Program TR5 BCLK CLK1='%1' CLK0='%2' (probe_d2=%3)?")
                          .arg(clk1, clk0, tr5ProbeD2Check_->isChecked() ? QStringLiteral("external 0xd2") : QStringLiteral("internal FCH")))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("TR5 BCLK"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    syncPlatformContextFromUi();
    int fchErr = 0;
    core::R8SmbusI2cTransport *fchSmb = resolveTr5FchSmb(ctx_.transports, platformCtx_.isAmd, &fchErr);
    if (!fchSmb) {
        const int err = (fchErr != 0) ? fchErr : -ENODEV;
        setStatus(QStringLiteral("TR5 BCLK unavailable: AMD FCH SMBus discovery failed (refusing Intel 0xefa0 fallback on AMD)."), err);
        return false;
    }
    // D06-R10-11: lock_tsc() (MSR 0xC0010015 bit 21) before TR5 BCLK writes
    const int lrc = core::lockAmdTscAllThreads(*ctx_.transports.lowLevel, platformCtx_.logicalCpus);
    if (lrc != 0) {
        setStatus(QStringLiteral("TR5 BCLK lock_tsc failed (errno=%1).").arg(lrc), lrc);
        return false;
    }
    core::R8Tr5MbFallbackConfig cfg;
    cfg.probeD2 = tr5ProbeD2Check_->isChecked();
    cfg.mode = gapsExecMode();
    core::R8Tr5MbFallbackController ctrl(*ctx_.transports.ec, *fchSmb, *ctx_.transports.lowLevel, cfg);
    lastTr5Bclk_ = ctrl.applyBclk(clk1.toStdString(), clk0.toStdString());
    if (tr5ResultTable_) {
        tr5ResultTable_->setRowCount(0);
        QStringList row;
        row << QStringLiteral("tr5_mb.applyBclk")
            << (lastTr5Bclk_.usedExternalClockGen ? QStringLiteral("External 0xd2") : QStringLiteral("Internal FCH"))
            << QString::fromStdString(lastTr5Bclk_.detail)
            << (lastTr5Bclk_.usedExternalClockGen
                    ? QStringLiteral("sc0=%1 sc1=%2").arg(formatHex(lastTr5Bclk_.scratch0Word, 8), formatHex(lastTr5Bclk_.scratch1Word, 8))
                    : QStringLiteral("fch10=%1").arg(formatHex(lastTr5Bclk_.fchReg10After, 8)));
        setTableRow(tr5ResultTable_, 0, row);
    }
    if (lastTr5Bclk_.error != 0) {
        setStatus(QStringLiteral("TR5 BCLK write failed (errno=%1): %2")
                      .arg(lastTr5Bclk_.error).arg(QString::fromStdString(lastTr5Bclk_.detail)),
                  lastTr5Bclk_.error);
        return false;
    }
    setStatus(QStringLiteral("TR5 BCLK programmed successfully."), 0);
    return true;
}

bool R9D06AmdOcPanel::applyRwEcramWriteLive() {
    if (!ctx_.hasEc()) {
        setStatus(QStringLiteral("rw_ecram write unavailable: no EC transport attached."), -ENODEV);
        return false;
    }
    const QString offText = tr5EcramOffEdit_->text().trimmed();
    const QString valText = tr5EcramValEdit_->text().trimmed();
    const QString bankText = tr5EcramBankEdit_->text().trimmed();
    if (!confirmWrite(QStringLiteral("WRX90E Raw EC RAM Write"),
                      QStringLiteral("Write EC RAM bank=%1 offset=%2 value=%3?")
                          .arg(bankText, offText, valText))) {
        return false;
    }
    QString amdErr;
    if (!requireAmdLiveHost(ctx_.transports, QStringLiteral("WRX90E rw_ecram write"), amdErr)) {
        setStatus(amdErr, -ENODEV);
        return false;
    }
    core::R8RwEcramController ctrl(*ctx_.transports.ec, gapsExecMode());
    lastRwEcram_ = ctrl.clickWrite(offText.toStdString(), valText.toStdString(), bankText.toStdString(), true);
    if (tr5ResultTable_) {
        tr5ResultTable_->setRowCount(0);
        QStringList row;
        row << QStringLiteral("rw_ecram")
            << QString::fromStdString(lastRwEcram_.modalTitle)
            << QString::fromStdString(lastRwEcram_.detail)
            << QStringLiteral("written=%1 (%2,%3,%4)")
                   .arg(lastRwEcram_.ecWriteIssued ? QStringLiteral("true") : QStringLiteral("false"),
                        formatHex(lastRwEcram_.wireBank, 2),
                        formatHex(lastRwEcram_.wireOffset, 2),
                        formatHex(lastRwEcram_.wireValue, 2));
        setTableRow(tr5ResultTable_, 0, row);
    }
    if (lastRwEcram_.error != 0) {
        setStatus(QStringLiteral("rw_ecram write failed (errno=%1): %2")
                      .arg(lastRwEcram_.error).arg(QString::fromStdString(lastRwEcram_.detail)),
                  lastRwEcram_.error);
        return false;
    }
    if (!lastRwEcram_.emptyShortCircuitWidget.empty()) {
        setStatus(QStringLiteral("rw_ecram empty field: %1").arg(QString::fromStdString(lastRwEcram_.emptyShortCircuitWidget)), -EINVAL);
        return false;
    }
    setStatus(QStringLiteral("rw_ecram write completed (%1:%2 = %3).")
                  .arg(formatHex(lastRwEcram_.wireBank, 2), formatHex(lastRwEcram_.wireOffset, 2), formatHex(lastRwEcram_.wireValue, 2)),
              0);
    return true;
}

void R9D06AmdOcPanel::showMbec1405Boundaries() {
    const std::vector<core::R8Mbec1405BoundaryRecord> &recs = core::r8Wrx90Mbec1405Boundaries();
    if (!tr5ResultTable_) return;
    tr5ResultTable_->setRowCount(0);
    for (std::size_t i = 0; i < recs.size(); ++i) {
        QStringList cells;
        cells << QString::fromStdString(recs[i].gapId)
              << QString::fromStdString(recs[i].title)
              << QString::fromStdString(recs[i].openBoundaryReason)
              << (recs[i].resolved ? QStringLiteral("resolved") : QStringLiteral("unresolved (external firmware boundary)"));
        setTableRow(tr5ResultTable_, static_cast<int>(i), cells);
    }
    setStatus(QStringLiteral("Loaded %1 read-only WRX90E mbec-1405 boundary records.").arg(recs.size()), 0);
}

// ============================================================================
// Offline Capture JSON Load & Workbench State JSON Export
// ============================================================================

bool R9D06AmdOcPanel::loadOfflineCaptureJson(const QString &jsonText) {
    if (jsonText.trimmed().isEmpty()) {
        setStatus(QStringLiteral("Empty capture JSON."), -EINVAL);
        return false;
    }

    QJsonParseError parseErr;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonText.toUtf8(), &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        setStatus(QStringLiteral("Invalid JSON capture: %1").arg(parseErr.errorString()), -EINVAL);
        return false;
    }
    const QJsonObject rootObj = doc.object();

    // Critical Honesty Guard: reject any JSON asserting any of the 5 forbidden
    // Granite provenance flags at either root or nested `inputs`!
    static const char *const kForbiddenTrue[5] = {
        "same_boot_verified",
        "mp5_commit_verified",
        "physical_core_binding_verified",
        "physical_unit_verified",
        "runtime_write_enabled"
    };
    const bool hasInputsObj = rootObj.contains(QStringLiteral("inputs")) &&
                              rootObj.value(QStringLiteral("inputs")).isObject();
    const QJsonObject nestedInputsObj = hasInputsObj
                                            ? rootObj.value(QStringLiteral("inputs")).toObject()
                                            : QJsonObject();
    for (std::size_t i = 0; i < 5u; ++i) {
        const QString key = QString::fromLatin1(kForbiddenTrue[i]);
        const bool rootTrue = rootObj.value(key).isBool() && rootObj.value(key).toBool(false);
        const bool nestedTrue = hasInputsObj && nestedInputsObj.value(key).isBool() &&
                                nestedInputsObj.value(key).toBool(false);
        if (rootTrue || nestedTrue) {
            updateGraniteHonestyUi();
            setStatus(QStringLiteral("Rejected capture attempting to assert %1=true.").arg(key), -EINVAL);
            return false;
        }
    }

    // Format A: Standard OCTool BoardPanel capture (`board` + `action` + `inputs`)
    if (rootObj.contains(QStringLiteral("board")) && rootObj.contains(QStringLiteral("action"))) {
        const core::BoardPanelResult res = core::decodeBoardPanelCapture(jsonText.toStdString());
        if (res.error != 0) {
            setStatus(QStringLiteral("Offline capture decode failed (errno=%1): %2")
                          .arg(res.error).arg(QString::fromStdString(res.detail)),
                      res.error);
            return false;
        }
        // Route Granite audit captures straight into the Granite Audit tab too
        if (res.action == "r8-granite-pm-raw-audit" && rootObj.contains(QStringLiteral("inputs"))) {
            const QJsonObject inputs = rootObj.value(QStringLiteral("inputs")).toObject();
            std::uint64_t ver = 0;
            std::vector<std::uint8_t> rawBytes;
            if (parseHexU64Strict(inputs.value(QStringLiteral("version")).toString(), ver, UINT32_MAX) &&
                parseHexBytesStrict(inputs.value(QStringLiteral("raw_hex")).toString(), rawBytes)) {
                graniteRawHexEdit_->setPlainText(inputs.value(QStringLiteral("raw_hex")).toString());
                const int vIdx = graniteVersionCombo_->findData(static_cast<uint>(ver));
                if (vIdx >= 0) graniteVersionCombo_->setCurrentIndex(vIdx);
                (void)runGraniteAuditFromBytes(rawBytes, static_cast<std::uint32_t>(ver));
                tabs_->setCurrentIndex(9);
                return true;
            }
        }
        // Populate detectTable_ with decoded capture fields for immediate inspection
        detectTable_->setRowCount(0);
        for (std::size_t i = 0; i < res.fields.size(); ++i) {
            QStringList cells;
            cells << QString::fromStdString(res.fields[i].control)
                  << QString::fromStdString(res.panel)
                  << (res.fields[i].visible ? QStringLiteral("true") : QStringLiteral("false"))
                  << QString::fromStdString(res.fields[i].raw)
                  << QStringLiteral("-")
                  << QString::fromStdString(res.fields[i].display);
            setTableRow(detectTable_, static_cast<int>(i), cells);
        }
        updateGraniteHonestyUi();
        setStatus(QStringLiteral("Decoded offline board capture '%1/%2' (%3 fields).")
                      .arg(QString::fromStdString(res.board),
                           QString::fromStdString(res.action))
                      .arg(res.fields.size()),
                  0);
        return true;
    }

    // Format B: Direct Granite PM raw JSON (`version` + `raw_hex`)
    if (rootObj.contains(QStringLiteral("version")) && rootObj.contains(QStringLiteral("raw_hex"))) {
        std::uint64_t ver = 0;
        if (rootObj.value(QStringLiteral("version")).isString()) {
            if (!parseHexU64Strict(rootObj.value(QStringLiteral("version")).toString(), ver, UINT32_MAX)) {
                setStatus(QStringLiteral("Invalid Granite capture version hex."), -EINVAL);
                return false;
            }
        } else {
            const double dver = rootObj.value(QStringLiteral("version")).toDouble(-1.0);
            if (!std::isfinite(dver) || dver < 0.0 || dver > static_cast<double>(UINT32_MAX)) {
                setStatus(QStringLiteral("Invalid Granite capture version number."), -EINVAL);
                return false;
            }
            ver = static_cast<std::uint64_t>(dver);
        }
        std::vector<std::uint8_t> bytes;
        const QString hexStr = rootObj.value(QStringLiteral("raw_hex")).toString();
        if (!parseHexBytesStrict(hexStr, bytes)) {
            setStatus(QStringLiteral("Invalid Granite capture raw_hex."), -EINVAL);
            return false;
        }
        graniteRawHexEdit_->setPlainText(hexStr);
        const int vIdx = graniteVersionCombo_->findData(static_cast<uint>(ver));
        if (vIdx >= 0) graniteVersionCombo_->setCurrentIndex(vIdx);
        tabs_->setCurrentIndex(9);
        return runGraniteAuditFromBytes(bytes, static_cast<std::uint32_t>(ver));
    }

    // Format C: Direct AMD V/F points capture (`vf_points`)
    if (rootObj.contains(QStringLiteral("vf_points")) && rootObj.value(QStringLiteral("vf_points")).isArray()) {
        const QJsonArray arr = rootObj.value(QStringLiteral("vf_points")).toArray();
        amdVfPoints_.clear();
        for (int i = 0; i < arr.size(); ++i) {
            if (!arr.at(i).isObject()) continue;
            const QJsonObject p = arr.at(i).toObject();
            VfPlotPoint pt;
            pt.label = p.value(QStringLiteral("label")).toString(QStringLiteral("Pt#%1").arg(i + 1));
            pt.rawHex = p.value(QStringLiteral("raw_msr")).toString(QStringLiteral("0x00000000"));
            pt.freqMhz = p.value(QStringLiteral("freq_mhz")).toDouble(0.0);
            pt.vidMv = p.value(QStringLiteral("vid_mv")).toDouble(0.0);
            if (std::isfinite(pt.freqMhz) && std::isfinite(pt.vidMv) && pt.freqMhz > 0.0 && pt.vidMv > 0.0) {
                amdVfPoints_.push_back(pt);
            }
        }
        rebuildAmdVfCurvePlot();
        tabs_->setCurrentIndex(8);
        setStatus(QStringLiteral("Loaded %1 offline V/F points into curve plot.").arg(amdVfPoints_.size()), 0);
        return true;
    }

    setStatus(QStringLiteral("Unrecognized D06 offline capture JSON schema."), -EINVAL);
    return false;
}

bool R9D06AmdOcPanel::loadOfflineCaptureFile(const QString &filePath) {
    QString text;
    QString err;
    if (!r9ReadBoundedUtf8File(filePath, text, 4u * 1024u * 1024u, &err)) {
        setStatus(QStringLiteral("Failed to read capture file: %1").arg(err), -ENOENT);
        return false;
    }
    return loadOfflineCaptureJson(text);
}

QString R9D06AmdOcPanel::exportStateJson() const {
    QJsonObject root;
    root.insert(QStringLiteral("feature_id"), QStringLiteral("r9.d06.amd_oc"));
    root.insert(QStringLiteral("gui_object_name"), objectName());
    root.insert(QStringLiteral("cli_command"), QStringLiteral("r9-amd-oc"));
    root.insert(QStringLiteral("execution_mode"),
                executionMode() == core::R84S03Mode::SafeHardwareWrite
                    ? QStringLiteral("safe") : QStringLiteral("replay"));

    QJsonObject plat;
    plat.insert(QStringLiteral("is_amd"), platformCtx_.isAmd);
    plat.insert(QStringLiteral("is_strix_halo"), platformCtx_.isStrixHalo);
    plat.insert(QStringLiteral("is_gpt"), platformCtx_.isGpt);
    plat.insert(QStringLiteral("is_shimada"), platformCtx_.isShimada);
    plat.insert(QStringLiteral("is_granite"), platformCtx_.isGranite);
    plat.insert(QStringLiteral("is_phoenix"), platformCtx_.isPhoenix);
    plat.insert(QStringLiteral("is_raphael"), platformCtx_.isRaphael);
    plat.insert(QStringLiteral("is_tr5"), platformCtx_.isTr5);
    plat.insert(QStringLiteral("logical_cpus"), static_cast<int>(platformCtx_.logicalCpus));
    plat.insert(QStringLiteral("physical_cores"), static_cast<int>(platformCtx_.physicalCores));
    plat.insert(QStringLiteral("ccx_count"), static_cast<int>(platformCtx_.ccxCount));
    plat.insert(QStringLiteral("l3_per_ccd_bytes"), static_cast<qint64>(platformCtx_.l3PerCcdBytes));
    plat.insert(QStringLiteral("l3_total_bytes"), static_cast<qint64>(platformCtx_.l3TotalBytes));
    plat.insert(QStringLiteral("is_x3d"), platformCtx_.isX3d);
    plat.insert(QStringLiteral("is_dual_x3d"), platformCtx_.isDualX3d);
    plat.insert(QStringLiteral("cpu_brand"), QString::fromStdString(platformCtx_.cpuBrand));
    root.insert(QStringLiteral("detect"), plat);

    QJsonObject strix;
    strix.insert(QStringLiteral("same_boot_verified"), false);
    strix.insert(QStringLiteral("physical_unit_verified"), false);
    strix.insert(QStringLiteral("table_version"), formatHex(lastStrixPm_.tableVersion, 8));
    strix.insert(QStringLiteral("am3_rail_count"), static_cast<int>(lastAm3View_.railLabels.size()));
    strix.insert(QStringLiteral("am3_throttle_count"), static_cast<int>(lastAm3View_.throttleResidencies.size()));
    root.insert(QStringLiteral("strix_pm"), strix);

    QJsonObject cppc;
    cppc.insert(QStringLiteral("p0_freq_mhz"), static_cast<int>(lastCppc_.p0FreqMhz));
    cppc.insert(QStringLiteral("freq_mhz"), static_cast<int>(lastCppc_.freqMhz));
    cppc.insert(QStringLiteral("max_perf"), static_cast<int>(lastCppc_.maxPerf));
    cppc.insert(QStringLiteral("nom_perf"), static_cast<int>(lastCppc_.nomPerf));
    root.insert(QStringLiteral("percore_cppc"), cppc);

    QJsonObject stretch;
    stretch.insert(QStringLiteral("samples"), static_cast<int>(stretchDetector_.sampleCount()));
    stretch.insert(QStringLiteral("avg_stretch_mhz"), stretchDetector_.averageStretchMhz());
    stretch.insert(QStringLiteral("leaked_timers"), static_cast<int>(stretchDetector_.leakedTimerCount()));
    root.insert(QStringLiteral("clkstretch"), stretch);

    QJsonObject slip;
    slip.insert(QStringLiteral("oc_active"), slipOcActive_);
    slip.insert(QStringLiteral("manual_voltage_mode"), lastSlipProfile_.manualVoltageMode);
    slip.insert(QStringLiteral("legacy_18_line_bug"), lastSlipProfile_.legacy18LineBugWitnessed);
    root.insert(QStringLiteral("slip"), slip);

    QJsonObject xfr;
    xfr.insert(QStringLiteral("oc_enabled"), xfrState_.ocEnabled);
    xfr.insert(QStringLiteral("thermal_tripped"), xfrState_.thermalTripped);
    xfr.insert(QStringLiteral("xfrloop2_connected"), xfrState_.xfrLoop2Connected);
    xfr.insert(QStringLiteral("empirical_model_unverified"), true);
    root.insert(QStringLiteral("xfr_sim"), xfr);

    QJsonArray vfArr;
    for (int i = 0; i < amdVfPoints_.size(); ++i) {
        QJsonObject p;
        p.insert(QStringLiteral("label"), amdVfPoints_.at(i).label);
        p.insert(QStringLiteral("raw_msr"), amdVfPoints_.at(i).rawHex);
        p.insert(QStringLiteral("freq_mhz"), amdVfPoints_.at(i).freqMhz);
        p.insert(QStringLiteral("vid_mv"), amdVfPoints_.at(i).vidMv);
        vfArr.append(p);
    }
    QJsonObject vfObj;
    vfObj.insert(QStringLiteral("point_count"), amdVfPoints_.size());
    vfObj.insert(QStringLiteral("empirical_model_unverified"), true);
    vfObj.insert(QStringLiteral("vf_points"), vfArr);
    root.insert(QStringLiteral("amdvf"), vfObj);

    // CRITICAL HONESTY INVARIANT: ALWAYS explicitly false in every exported payload!
    QJsonObject granite;
    granite.insert(QStringLiteral("same_boot_verified"), false);
    granite.insert(QStringLiteral("mp5_commit_verified"), false);
    granite.insert(QStringLiteral("physical_core_binding_verified"), false);
    granite.insert(QStringLiteral("physical_unit_verified"), false);
    granite.insert(QStringLiteral("runtime_write_enabled"), false);
    granite.insert(QStringLiteral("version"), formatHex(lastGraniteAudit_.version, 8));
    granite.insert(QStringLiteral("common_words"), static_cast<int>(lastGraniteAudit_.commonWordCount));
    granite.insert(QStringLiteral("array_rows"), static_cast<int>(lastGraniteAudit_.arrayRowCount));
    root.insert(QStringLiteral("granite_audit"), granite);

    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented));
}

bool R9D06AmdOcPanel::exportStateJsonToFile(const QString &filePath) {
    QString err;
    const bool ok = r9SaveTextFileOrPrompt(
        this,
        QStringLiteral("Export D06 AMD OC State JSON"),
        QStringLiteral("JSON Files (*.json);;All Files (*)"),
        exportStateJson(),
        filePath,
        ctx_.suppressDialogs,
        &err);
    if (!ok) {
        setStatus(QStringLiteral("Failed to export D06 state JSON: %1").arg(err), -EIO);
        return false;
    }
    setStatus(QStringLiteral("Exported D06 AMD OC state JSON."), 0);
    return true;
}

void R9D06AmdOcPanel::onLoadCaptureClicked() {
    if (ctx_.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) {
        setStatus(QStringLiteral("File dialog suppressed; call loadOfflineCaptureFile(path) directly."), -ECANCELED);
        return;
    }
    const QString path = QFileDialog::getOpenFileName(
        this,
        QStringLiteral("Load Offline D06 Capture JSON"),
        QString(),
        QStringLiteral("JSON Files (*.json);;All Files (*)"));
    if (path.isEmpty()) return;
    (void)loadOfflineCaptureFile(path);
}

void R9D06AmdOcPanel::onExportStateClicked() {
    (void)exportStateJsonToFile();
}

} } // namespace octool::gui
