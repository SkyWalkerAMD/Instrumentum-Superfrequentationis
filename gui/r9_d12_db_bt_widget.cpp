// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d12_db_bt_widget.h"

#include <QAbstractItemView>
#include <QCheckBox>
#include <QCloseEvent>
#include <QColor>
#include <QComboBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPointF>
#include <QPushButton>
#include <QSpinBox>
#include <QSplitter>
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
#include <cstdlib>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace octool { namespace gui {

namespace {

// ---------------------------------------------------------------------------
// Pure C++11 / Qt 5.12-Safe Helpers (zero deprecated or Qt 5.14+-only APIs)
// ---------------------------------------------------------------------------

QString formatHexUint32(std::uint32_t value) {
    return QStringLiteral("0x") + QString::number(value, 16).rightJustified(8, QLatin1Char('0'));
}

QString formatHexUint8(std::uint8_t value) {
    return QStringLiteral("0x") + QString::number(value, 16).rightJustified(2, QLatin1Char('0'));
}

QString formatBytesToHex(const std::vector<std::uint8_t> &bytes, bool spaced) {
    if (bytes.empty()) return QString();
    static const char kHex[] = "0123456789abcdef";
    QString out;
    out.reserve(static_cast<int>(bytes.size() * (spaced ? 3u : 2u)));
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if (spaced && i > 0u) out.append(QLatin1Char(' '));
        const std::uint8_t b = bytes[i];
        out.append(QLatin1Char(kHex[(b >> 4u) & 0x0fu]));
        out.append(QLatin1Char(kHex[b & 0x0fu]));
    }
    return out;
}

int hexNibble(QChar ch) {
    const ushort u = ch.unicode();
    if (u >= '0' && u <= '9') return static_cast<int>(u - '0');
    if (u >= 'a' && u <= 'f') return static_cast<int>(10 + (u - 'a'));
    if (u >= 'A' && u <= 'F') return static_cast<int>(10 + (u - 'A'));
    return -1;
}

int parseHexBytesStrict(const QString &text,
                        std::vector<std::uint8_t> &out,
                        std::size_t maxBytes,
                        QString *errorOut) {
    out.clear();
    if (errorOut) errorOut->clear();

    QString cleaned;
    cleaned.reserve(text.size());
    const int n = text.size();
    int i = 0;
    while (i < n) {
        const QChar c = text.at(i);
        if (c.isSpace() || c == QLatin1Char(':') || c == QLatin1Char(',') || c == QLatin1Char('-')) {
            ++i;
            continue;
        }
        if (c == QLatin1Char('0') && (i + 1 < n) &&
            (text.at(i + 1) == QLatin1Char('x') || text.at(i + 1) == QLatin1Char('X'))) {
            i += 2;
            continue;
        }
        if (hexNibble(c) < 0) {
            if (errorOut) *errorOut = QStringLiteral("Invalid non-hex character in payload");
            return -EINVAL;
        }
        cleaned.append(c);
        ++i;
    }

    if (cleaned.isEmpty()) {
        if (errorOut) *errorOut = QStringLiteral("Empty hex payload");
        return -EINVAL;
    }
    if ((cleaned.size() % 2) != 0) {
        if (errorOut) *errorOut = QStringLiteral("Odd number of hex nibbles");
        return -EINVAL;
    }
    const std::size_t byteCount = static_cast<std::size_t>(cleaned.size() / 2);
    if (byteCount > maxBytes) {
        if (errorOut) {
            *errorOut = QStringLiteral("Frame exceeds safe limit (%1 > %2 bytes)")
                            .arg(static_cast<qulonglong>(byteCount))
                            .arg(static_cast<qulonglong>(maxBytes));
        }
        return -EMSGSIZE;
    }
    out.resize(byteCount);
    for (std::size_t b = 0; b < byteCount; ++b) {
        const int hi = hexNibble(cleaned.at(static_cast<int>(b * 2u)));
        const int lo = hexNibble(cleaned.at(static_cast<int>(b * 2u + 1u)));
        out[b] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return 0;
}

bool parseFlexibleUint32(const QString &text, std::uint32_t &out) {
    const QString t = text.trimmed();
    if (t.isEmpty()) return false;
    bool ok = false;
    int base = 10;
    QString digits = t;
    if (t.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)) {
        base = 16;
        digits = t.mid(2);
    }
    const qulonglong v = digits.toULongLong(&ok, base);
    if (!ok || v > 0xffffffffULL) return false;
    out = static_cast<std::uint32_t>(v);
    return true;
}

bool parseCsvNumericMatrix(const QString &csvText,
                           std::vector<std::vector<double>> &matOut) {
    matOut.clear();
    const QStringList lines = csvText.split(QLatin1Char('\n'));
    std::size_t expectedCols = 0u;
    for (int r = 0; r < lines.size(); ++r) {
        const QString line = lines.at(r).trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#'))) continue;
        const QStringList parts = line.split(QLatin1Char(','));
        std::vector<double> row;
        row.reserve(static_cast<std::size_t>(parts.size()));
        bool rowValid = true;
        for (int c = 0; c < parts.size(); ++c) {
            const QString cell = parts.at(c).trimmed();
            if (cell.isEmpty()) {
                rowValid = false;
                break;
            }
            bool ok = false;
            const double val = cell.toDouble(&ok);
            if (!ok || !std::isfinite(val)) {
                rowValid = false;
                break;
            }
            row.push_back(val);
        }
        if (!rowValid) {
            // Skip a single text header row if nothing has been parsed yet.
            if (matOut.empty()) continue;
            return false;
        }
        if (row.empty()) continue;
        if (expectedCols == 0u) {
            expectedCols = row.size();
        } else if (row.size() != expectedCols) {
            return false;
        }
        matOut.push_back(row);
    }
    return !matOut.empty();
}

bool parseEffBenchmarkJsonValue(const QJsonValue &val, int &indexOut) {
    indexOut = 0;
    if (val.isDouble()) {
        const double d = val.toDouble(-1.0);
        const int idx = static_cast<int>(d);
        if (std::isfinite(d) && static_cast<double>(idx) == d && idx >= 0 && idx <= 9) {
            indexOut = idx;
            return true;
        }
        return false;
    }
    if (!val.isString()) return false;
    const QString s = val.toString().trimmed().toLower();
    bool ok = false;
    const unsigned u = s.toUInt(&ok, 10);
    if (ok && u <= 9u) {
        indexOut = static_cast<int>(u);
        return true;
    }
    if (s == QStringLiteral("cb11.5") || s == QStringLiteral("r11.5") ||
        s == QStringLiteral("cinebench-r11.5") || s == QStringLiteral("cinebench r11.5")) {
        indexOut = static_cast<int>(core::R84EffBenchmark::CinebenchR11_5);
        return true;
    }
    if (s == QStringLiteral("cb15") || s == QStringLiteral("r15") ||
        s == QStringLiteral("cinebench-r15") || s == QStringLiteral("cinebench r15")) {
        indexOut = static_cast<int>(core::R84EffBenchmark::CinebenchR15);
        return true;
    }
    if (s == QStringLiteral("gb3") || s == QStringLiteral("geekbench3") ||
        s == QStringLiteral("geekbench3-multi") || s == QStringLiteral("geekbench 3 multi")) {
        indexOut = static_cast<int>(core::R84EffBenchmark::Geekbench3Multi);
        return true;
    }
    if (s == QStringLiteral("gpupi") || s == QStringLiteral("gpupi-1b") ||
        s == QStringLiteral("gpupi 1b")) {
        indexOut = static_cast<int>(core::R84EffBenchmark::GpuPi1B);
        return true;
    }
    if (s == QStringLiteral("pifast")) {
        indexOut = static_cast<int>(core::R84EffBenchmark::PiFast);
        return true;
    }
    if (s == QStringLiteral("spi1m") || s == QStringLiteral("superpi-1m") ||
        s == QStringLiteral("superpi 1m")) {
        indexOut = static_cast<int>(core::R84EffBenchmark::SuperPi1M);
        return true;
    }
    if (s == QStringLiteral("spi32m") || s == QStringLiteral("superpi-32m") ||
        s == QStringLiteral("superpi 32m")) {
        indexOut = static_cast<int>(core::R84EffBenchmark::SuperPi32M);
        return true;
    }
    if (s == QStringLiteral("wprime32m") || s == QStringLiteral("wprime-32m") ||
        s == QStringLiteral("wprime 32m")) {
        indexOut = static_cast<int>(core::R84EffBenchmark::WPrime32M);
        return true;
    }
    if (s == QStringLiteral("wprime1024m") || s == QStringLiteral("wprime-1024m") ||
        s == QStringLiteral("wprime 1024m")) {
        indexOut = static_cast<int>(core::R84EffBenchmark::WPrime1024M);
        return true;
    }
    if (s == QStringLiteral("x265") || s == QStringLiteral("x265-4k") ||
        s == QStringLiteral("x265 4k")) {
        indexOut = static_cast<int>(core::R84EffBenchmark::X265_4K);
        return true;
    }
    return false;
}

bool parseEffVendorJsonValue(const QJsonValue &val, int &indexOut) {
    indexOut = 0;
    if (val.isDouble()) {
        const double d = val.toDouble(-1.0);
        if (d == 0.0) { indexOut = 0; return true; }
        if (d == 1.0) { indexOut = 1; return true; }
        return false;
    }
    if (!val.isString()) return false;
    const QString s = val.toString().trimmed().toLower();
    if (s == QStringLiteral("intel") || s == QStringLiteral("0")) {
        indexOut = 0;
        return true;
    }
    if (s == QStringLiteral("amd") || s == QStringLiteral("1")) {
        indexOut = 1;
        return true;
    }
    return false;
}

QString btSessionStateName(core::R8BtSessionState st) {
    switch (st) {
    case core::R8BtSessionState::Idle:
        return QStringLiteral("Idle");
    case core::R8BtSessionState::Discovering:
        return QStringLiteral("Discovering");
    case core::R8BtSessionState::ServiceReady:
        return QStringLiteral("ServiceReady");
    case core::R8BtSessionState::Connecting:
        return QStringLiteral("Connecting");
    case core::R8BtSessionState::Connected:
        return QStringLiteral("Connected");
    case core::R8BtSessionState::Reconnecting:
        return QStringLiteral("Reconnecting");
    case core::R8BtSessionState::Closed:
        return QStringLiteral("Closed");
    }
    return QStringLiteral("Unknown");
}

// ---------------------------------------------------------------------------
// Offline Pure-C++11 Virtual Clock, Bus, EC, and Sample Source for D12
// ---------------------------------------------------------------------------

class D12VirtualClock final : public core::R8Clock {
public:
    D12VirtualClock() : now_(0u) {}
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        now_ += us;
        return 0;
    }

private:
    std::uint64_t now_;
};

class D12OfflineMockBus final : public core::R8LowLevelBus {
public:
    D12OfflineMockBus()
        : domain0_(0x12345678u),
          domain5_(0x22334455u),
          domain2_(0x33445566u),
          misc18_(0x00000003u),
          lastReadVal_(0u) {}

    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override { out = 0; return -ENOTSUP; }
    int ioWrite(std::uint16_t, int, std::uint32_t) override { return -ENOTSUP; }
    int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0; return -ENOTSUP; }
    int ecWrite(std::uint8_t, std::uint8_t) override { return -ENOTSUP; }
    int memRead(std::uint64_t, int, std::uint64_t &out) override { out = 0; return -ENOTSUP; }
    int memWrite(std::uint64_t, int, std::uint64_t) override { return -ENOTSUP; }
    int pciRead(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t &out) override {
        out = 0;
        return -ENOTSUP;
    }
    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override {
        return -ENOTSUP;
    }
    int msrRead(unsigned, std::uint32_t reg, std::uint64_t &out) override {
        out = (reg == 0x150u) ? static_cast<std::uint64_t>(lastReadVal_) : 0ULL;
        return 0;
    }
    int msrWrite(unsigned, std::uint32_t reg, std::uint64_t value) override {
        if (reg == 0x150u) {
            const std::uint32_t cmd = static_cast<std::uint32_t>(value >> 32u);
            const std::uint32_t dat = static_cast<std::uint32_t>(value & 0xffffffffu);
            if (cmd == 0x80000010u) lastReadVal_ = domain0_;
            else if (cmd == 0x80000011u) domain0_ = dat;
            else if (cmd == 0x80000510u) lastReadVal_ = domain5_;
            else if (cmd == 0x80000511u) domain5_ = dat;
            else if (cmd == 0x80000210u) lastReadVal_ = domain2_;
            else if (cmd == 0x80000211u) domain2_ = dat;
            else if (cmd == 0x80000018u) lastReadVal_ = misc18_;
            else if (cmd == 0x80000019u) misc18_ = dat;
        }
        return 0;
    }
    core::CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override {
        core::CpuIdReply r;
        r.error = -ENOTSUP;
        return r;
    }
    core::R8Clock &clock() override { return clock_; }

private:
    D12VirtualClock clock_;
    std::uint32_t domain0_;
    std::uint32_t domain5_;
    std::uint32_t domain2_;
    std::uint32_t misc18_;
    std::uint32_t lastReadVal_;
};

class D12OfflineMockEc final : public core::R8EcTransport {
public:
    explicit D12OfflineMockEc(std::uint8_t ecF1 = 0x10u,
                              std::uint8_t ecBank1Off45 = 0x10u,
                              std::uint8_t ecBank4Off5 = 1u)
        : ecF1_(ecF1), ecBank1Off45_(ecBank1Off45), ecBank4Off5_(ecBank4Off5) {}

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        if (bank == 0u && offset == 0xf1u) {
            out = ecF1_;
            return 0;
        }
        // Real ELF _Z11get_ecram45v reads EC Bank 1, offset 0x45 (HEDT BIOS CPU SKU recog).
        if (bank == 1u && offset == 0x45u) {
            out = ecBank1Off45_;
            return 0;
        }
        // IntelVF EC_RAM0_OV_MODE_STATUS reads EC Bank 4, offset 5.
        if (bank == 4u && offset == 5u) {
            out = ecBank4Off5_;
            return 0;
        }
        out = 0u;
        return 0;
    }
    int writeEcRamByte(std::uint8_t, std::uint8_t, std::uint8_t) override { return 0; }
    int readEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t &out) override {
        out = 0u;
        return 0;
    }
    int writeEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t) override { return 0; }
    int stopEc() override { return 0; }
    int startEc() override { return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override {
        return -ENOTSUP;
    }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override {
        return -ENOTSUP;
    }

private:
    std::uint8_t ecF1_;
    std::uint8_t ecBank1Off45_;
    std::uint8_t ecBank4Off5_;
};

class D12SampleSourceAdapter final : public core::R8SampleSource {
public:
    D12SampleSourceAdapter(int fallbackVidMv,
                           int fallbackCurrentA,
                           const std::vector<int> &datasetVids,
                           const std::vector<int> &datasetCurrents,
                           core::R8LowLevelBus *liveBus = nullptr,
                           unsigned cpu = 0u)
        : fallbackVidMv_(fallbackVidMv),
          fallbackCurrentA_(fallbackCurrentA),
          datasetVids_(datasetVids),
          datasetCurrents_(datasetCurrents),
          liveBus_(liveBus),
          cpu_(cpu) {}

    int sampleVidMv(unsigned sampleIndex, int &vidMvOut) override {
        if (!datasetVids_.empty()) {
            vidMvOut = datasetVids_[sampleIndex % datasetVids_.size()];
            return 0;
        }
        if (liveBus_) {
            std::uint64_t perfStatus = 0ULL;
            if (liveBus_->msrRead(cpu_, 0x198u, perfStatus) == 0) {
                const std::uint64_t vidRaw = (perfStatus >> 32u) & 0xffffULL;
                if (vidRaw > 0ULL) {
                    const int mv = static_cast<int>((vidRaw * 1000ULL) / 8192ULL);
                    if (mv >= 500 && mv <= 2200) {
                        vidMvOut = mv;
                        return 0;
                    }
                }
            }
        }
        vidMvOut = fallbackVidMv_;
        return 0;
    }

    int sampleCurrentA(unsigned sampleIndex, int &currentAOut) override {
        if (!datasetCurrents_.empty()) {
            currentAOut = datasetCurrents_[sampleIndex % datasetCurrents_.size()];
            return 0;
        }
        currentAOut = fallbackCurrentA_;
        return 0;
    }

private:
    int fallbackVidMv_;
    int fallbackCurrentA_;
    std::vector<int> datasetVids_;
    std::vector<int> datasetCurrents_;
    core::R8LowLevelBus *liveBus_;
    unsigned cpu_;
};

} // namespace

// ============================================================================
// R9D12DbQueryPanel::LocalCsvSource
// ============================================================================

struct R9D12DbQueryPanel::LocalCsvSource final : public core::R8CsvFileSource {
    std::map<std::string, std::vector<std::vector<double>>> overrides;
    std::map<std::string, std::string> writtenFiles;

    int loadMatrix(const std::string &path,
                   std::vector<std::vector<double>> &out) const override {
        // Enforce HEDT_EQ/ prefix strictly so S08-B6 replay witness remains intact.
        if (path.compare(0u, 8u, "HEDT_EQ/") != 0) {
            return -ENOENT;
        }
        const std::map<std::string, std::vector<std::vector<double>>>::const_iterator it =
            overrides.find(path);
        if (it != overrides.end()) {
            out = it->second;
            return 0;
        }
        // Built-in deterministic fallback models matching 8-row scaler.csv & exact ELF q[] layout.
        if (path == "HEDT_EQ/scaler.csv") {
            out.assign(8u, std::vector<double>(21u, 1.0));
            out[0].assign(21u, 0.0);
            out[2].assign(21u, 0.0);
            out[4].assign(21u, 0.0);
            out[6].assign(21u, 0.0);
            return 0;
        }
        out.assign(24u, std::vector<double>(1u, 0.0));
        out[0][0] = 10000.0; out[1][0] = -10000.0;
        out[2][0] = 10000.0; out[3][0] = -10000.0;
        out[4][0] = 10000.0; out[5][0] = -10000.0;
        if (path == "HEDT_EQ/allcore_freq.csv") {
            out[7][0] = 1.0;
        } else if (path == "HEDT_EQ/AVX.csv") {
            out[7][0] = 0.92;
        } else if (path == "HEDT_EQ/percore_freq.csv") {
            out[7][0] = 1.0;
            out[12][0] = 50.0;
        } else if (path == "HEDT_EQ/V.csv") {
            out[7][0] = 0.20;
            out[11][0] = 0.25;
        } else if (path == "HEDT_EQ/SP.csv") {
            out[12][0] = 25.0;
        } else {
            out[15][0] = 0.04;
        }
        return 0;
    }

    int writeText(const std::string &path, const std::string &content) override {
        writtenFiles[path] = content;
        return 0;
    }
};

// ============================================================================
// R9D12DbQueryPanel Implementation
// ============================================================================

R9D12DbQueryPanel::R9D12DbQueryPanel(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      confirmHook_(),
      suppressDialogs_(ctx.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")),
      defaultConfirmWhenSuppressed_(true),
      customSampler_(),
      builtInCsvSource_(std::make_shared<LocalCsvSource>()),
      activeCsvSource_(builtInCsvSource_),
      loadedDatasetVids_(),
      loadedDatasetCurrents_(),
      clientCachedBus_(),
      clientCachedSampler_(),
      clientController_(),
      lastDialogTitle_(),
      lastDialogMessage_(),
      lastGeneratedVidCsv_(),
      policyCombo_(nullptr),
      liveModeCheck_(nullptr),
      loadDatasetBtn_(nullptr),
      loadHedtDirBtn_(nullptr),
      exportCsvBtn_(nullptr),
      exportJsonBtn_(nullptr),
      statusBanner_(nullptr),
      subTabs_(nullptr),
      curveWidget_(nullptr),
      resultsTable_(nullptr),
      logView_(nullptr),
      dsFreqEdit_(nullptr),
      dsVidEdit_(nullptr),
      dsAcdcEdit_(nullptr),
      dsVrmEdit_(nullptr),
      dsCoresEdit_(nullptr),
      dsTpcEdit_(nullptr),
      dsCoolerEdit_(nullptr),
      dsRunBtn_(nullptr),
      dsSweepBtn_(nullptr),
      effBenchCombo_(nullptr),
      effVendorCombo_(nullptr),
      effCoresEdit_(nullptr),
      effFreqEdit_(nullptr),
      effScoreEdit_(nullptr),
      effMinutesEdit_(nullptr),
      effSecondsEdit_(nullptr),
      effRunBtn_(nullptr),
      vfIsAdlCheck_(nullptr),
      vfAvxCheck_(nullptr),
      vfBrandEdit_(nullptr),
      vfVrmTypeSpin_(nullptr),
      vfVrmLevelSpin_(nullptr),
      vfAcLlSpin_(nullptr),
      vfDcLlSpin_(nullptr),
      vfSimVidSpin_(nullptr),
      vfSimCurrentSpin_(nullptr),
      vfRunBtn_(nullptr),
      vfCompareBtn_(nullptr),
      hedtMoboEdit_(nullptr),
      hedtBrandEdit_(nullptr),
      hedtScalerCombo_(nullptr),
      hedtP0Spin_(nullptr),
      hedtP1Spin_(nullptr),
      hedtTargetSpin_(nullptr),
      hedtCoolerSpin_(nullptr),
      hedtCoresSpin_(nullptr),
      hedtWorstVidSpin_(nullptr),
      hedtAvgVidSpin_(nullptr),
      hedtHtCheck_(nullptr),
      hedtEcRam45Edit_(nullptr),
      hedtArmWriteCheck_(nullptr),
      hedtOutputsBtn_(nullptr),
      hedtCheckVfsBtn_(nullptr),
      hedtMode0Btn_(nullptr),
      hedtMode1Btn_(nullptr),
      hedtMode2Btn_(nullptr),
      hedtClearBtn_(nullptr),
      clientIsAmdCheck_(nullptr),
      clientIsAdlCheck_(nullptr),
      clientBrandEdit_(nullptr),
      clientCoolerSpin_(nullptr),
      clientLoadlineSpin_(nullptr),
      clientPCoresSpin_(nullptr),
      clientSamplesSpin_(nullptr),
      clientSimVidSpin_(nullptr),
      clientGetBtn_(nullptr),
      clientPlotBtn_(nullptr),
      clientResetBtn_(nullptr) {
    setObjectName(QStringLiteral("r9D12DbQueryPanel"));
    setWindowTitle(QStringLiteral("Predictive DB Query Suite (D12)"));
    buildUi();
}

R9D12DbQueryPanel::~R9D12DbQueryPanel() {
    clientController_.reset();
    clientCachedSampler_.reset();
    clientCachedBus_.reset();
}

void R9D12DbQueryPanel::setConfirmHook(R9ConfirmHook hook) {
    confirmHook_ = std::move(hook);
}

void R9D12DbQueryPanel::setSuppressDialogs(bool suppress) {
    suppressDialogs_ = suppress;
}

void R9D12DbQueryPanel::setDefaultConfirmWhenSuppressed(bool allow) {
    defaultConfirmWhenSuppressed_ = allow;
}

void R9D12DbQueryPanel::setSampleSource(std::shared_ptr<core::R8SampleSource> sampler) {
    clientController_.reset();
    customSampler_ = std::move(sampler);
}

void R9D12DbQueryPanel::setCsvSource(std::shared_ptr<core::R8CsvFileSource> csvSource) {
    activeCsvSource_ = csvSource ? std::move(csvSource)
                                 : std::static_pointer_cast<core::R8CsvFileSource>(builtInCsvSource_);
}

core::R84S08S09Policy R9D12DbQueryPanel::currentPolicy() const {
    return (policyCombo_ && policyCombo_->currentIndex() == 1)
               ? core::R84S08S09Policy::FaithfulElfReplay
               : core::R84S08S09Policy::SafeHardwareWrite;
}

bool R9D12DbQueryPanel::isLiveHardwareMode() const {
    return liveModeCheck_ && liveModeCheck_->isChecked();
}

QString R9D12DbQueryPanel::statusText() const {
    return statusBanner_ ? statusBanner_->text() : QString();
}

QString R9D12DbQueryPanel::logText() const {
    return logView_ ? logView_->toPlainText() : QString();
}

void R9D12DbQueryPanel::buildUi() {
    auto *root = new QVBoxLayout(this);

    // Top control bar
    auto *toolbar = new QHBoxLayout();
    auto *policyLabel = new QLabel(QStringLiteral("Policy:"), this);
    policyCombo_ = new QComboBox(this);
    policyCombo_->setObjectName(QStringLiteral("r9D12DbPolicyCombo"));
    policyCombo_->addItem(QStringLiteral("SafeHardwareWrite (Bug Fixes S08-B1..B6)"));
    policyCombo_->addItem(QStringLiteral("FaithfulElfReplay (Witness Mode)"));
    toolbar->addWidget(policyLabel);
    toolbar->addWidget(policyCombo_);

    liveModeCheck_ = new QCheckBox(QStringLiteral("Live Hardware Sampling (Gated)"), this);
    liveModeCheck_->setObjectName(QStringLiteral("r9D12DbLiveModeCheck"));
    liveModeCheck_->setChecked(false);
    toolbar->addWidget(liveModeCheck_);

    loadDatasetBtn_ = new QPushButton(QStringLiteral("Load CSV/JSON Dataset"), this);
    loadDatasetBtn_->setObjectName(QStringLiteral("r9D12DbLoadDatasetBtn"));
    loadHedtDirBtn_ = new QPushButton(QStringLiteral("Load HEDT_EQ Dir"), this);
    loadHedtDirBtn_->setObjectName(QStringLiteral("r9D12DbLoadHedtDirBtn"));
    exportCsvBtn_ = new QPushButton(QStringLiteral("Export CSV"), this);
    exportCsvBtn_->setObjectName(QStringLiteral("r9D12DbExportCsvBtn"));
    exportJsonBtn_ = new QPushButton(QStringLiteral("Export JSON"), this);
    exportJsonBtn_->setObjectName(QStringLiteral("r9D12DbExportJsonBtn"));

    toolbar->addWidget(loadDatasetBtn_);
    toolbar->addWidget(loadHedtDirBtn_);
    toolbar->addWidget(exportCsvBtn_);
    toolbar->addWidget(exportJsonBtn_);
    toolbar->addStretch(1);
    root->addLayout(toolbar);

    statusBanner_ = r9MakeStatusBanner(
        this,
        QStringLiteral("r9D12DbStatusBanner"),
        ctx_.transports.hasLowLevel()
            ? QStringLiteral("Ready (Offline/Dataset default; Live HW transport available, write-gated)")
            : QStringLiteral("Ready (Offline/Dataset mode; no live low-level bus bound)"));
    r9SetStatusBanner(statusBanner_, statusBanner_->text(), false);
    root->addWidget(statusBanner_);

    auto *splitter = new QSplitter(Qt::Vertical, this);

    // Top half: 5 subcommand tabs
    subTabs_ = new QTabWidget(splitter);
    subTabs_->setObjectName(QStringLiteral("r9D12DbSubTabs"));
    subTabs_->addTab(buildDieSenseTab(subTabs_), QStringLiteral("Die Sense (diesense)"));
    subTabs_->addTab(buildEffEvalTab(subTabs_), QStringLiteral("Eff Eval (eff-eval)"));
    subTabs_->addTab(buildIntelVfTab(subTabs_), QStringLiteral("Intel VF (intelvf)"));
    subTabs_->addTab(buildHedtQueryTab(subTabs_), QStringLiteral("HEDT Query (hedt-query)"));
    subTabs_->addTab(buildIntelClientTab(subTabs_), QStringLiteral("Intel Client (intel-client)"));
    splitter->addWidget(subTabs_);

    // Bottom half: Curve widget + Results Table + Log
    auto *outputContainer = new QWidget(splitter);
    auto *outLayout = new QVBoxLayout(outputContainer);
    outLayout->setContentsMargins(0, 0, 0, 0);

    curveWidget_ = new R9SimpleCurveWidget(outputContainer);
    curveWidget_->setObjectName(QStringLiteral("r9D12DbCurveWidget"));
    curveWidget_->setTitle(QStringLiteral("Silicon V/F & Efficiency Curve"));
    curveWidget_->setAxisLabels(QStringLiteral("Frequency (MHz)"), QStringLiteral("Voltage (mV) / Eff"));
    outLayout->addWidget(curveWidget_, 2);

    auto *bottomSplit = new QSplitter(Qt::Horizontal, outputContainer);
    resultsTable_ = new QTableWidget(0, 4, bottomSplit);
    resultsTable_->setObjectName(QStringLiteral("r9D12DbResultsTable"));
    resultsTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    resultsTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    resultsTable_->horizontalHeader()->setStretchLastSection(true);
    setTableHeaders(QStringList() << QStringLiteral("Metric / Point")
                                  << QStringLiteral("Primary")
                                  << QStringLiteral("Secondary")
                                  << QStringLiteral("Notes"));
    bottomSplit->addWidget(resultsTable_);

    logView_ = new QPlainTextEdit(bottomSplit);
    logView_->setObjectName(QStringLiteral("r9D12DbLogView"));
    logView_->setReadOnly(true);
    bottomSplit->addWidget(logView_);

    outLayout->addWidget(bottomSplit, 2);
    splitter->addWidget(outputContainer);
    root->addWidget(splitter, 1);

    connect(loadDatasetBtn_, &QPushButton::clicked, this, &R9D12DbQueryPanel::onLoadDatasetClicked);
    connect(loadHedtDirBtn_, &QPushButton::clicked, this, &R9D12DbQueryPanel::onLoadHedtDirClicked);
    connect(exportCsvBtn_, &QPushButton::clicked, this, &R9D12DbQueryPanel::onExportCsvClicked);
    connect(exportJsonBtn_, &QPushButton::clicked, this, &R9D12DbQueryPanel::onExportJsonClicked);
}

QWidget *R9D12DbQueryPanel::buildDieSenseTab(QWidget *parent) {
    auto *w = new QWidget(parent);
    auto *layout = new QVBoxLayout(w);
    auto *form = new QGridLayout();

    dsFreqEdit_ = new QLineEdit(QStringLiteral("5000"), w);
    dsFreqEdit_->setObjectName(QStringLiteral("r9D12DieSenseFreqEdit"));
    dsFreqEdit_->setPlaceholderText(QStringLiteral("5000 (empty = default)"));

    dsVidEdit_ = new QLineEdit(QStringLiteral("1250"), w);
    dsVidEdit_->setObjectName(QStringLiteral("r9D12DieSenseVidEdit"));
    dsVidEdit_->setPlaceholderText(QStringLiteral("1250"));

    dsAcdcEdit_ = new QLineEdit(QStringLiteral("0.99"), w);
    dsAcdcEdit_->setObjectName(QStringLiteral("r9D12DieSenseAcdcEdit"));
    dsAcdcEdit_->setPlaceholderText(QStringLiteral("0.99"));

    dsVrmEdit_ = new QLineEdit(QStringLiteral("0.99"), w);
    dsVrmEdit_->setObjectName(QStringLiteral("r9D12DieSenseVrmEdit"));
    dsVrmEdit_->setPlaceholderText(QStringLiteral("0.99"));

    dsCoresEdit_ = new QLineEdit(QStringLiteral("10"), w);
    dsCoresEdit_->setObjectName(QStringLiteral("r9D12DieSenseCoresEdit"));
    dsCoresEdit_->setPlaceholderText(QStringLiteral("10"));

    dsTpcEdit_ = new QLineEdit(QStringLiteral("2"), w);
    dsTpcEdit_->setObjectName(QStringLiteral("r9D12DieSenseTpcEdit"));
    dsTpcEdit_->setPlaceholderText(QStringLiteral("2"));

    dsCoolerEdit_ = new QLineEdit(QStringLiteral("163.0"), w);
    dsCoolerEdit_->setObjectName(QStringLiteral("r9D12DieSenseCoolerEdit"));
    dsCoolerEdit_->setPlaceholderText(QStringLiteral("163.0"));

    form->addWidget(new QLabel(QStringLiteral("Frequency (MHz):"), w), 0, 0);
    form->addWidget(dsFreqEdit_, 0, 1);
    form->addWidget(new QLabel(QStringLiteral("VID (mV):"), w), 0, 2);
    form->addWidget(dsVidEdit_, 0, 3);
    form->addWidget(new QLabel(QStringLiteral("AC/DC LL (mOhm):"), w), 1, 0);
    form->addWidget(dsAcdcEdit_, 1, 1);
    form->addWidget(new QLabel(QStringLiteral("VRM LL (mOhm):"), w), 1, 2);
    form->addWidget(dsVrmEdit_, 1, 3);
    form->addWidget(new QLabel(QStringLiteral("Cores:"), w), 2, 0);
    form->addWidget(dsCoresEdit_, 2, 1);
    form->addWidget(new QLabel(QStringLiteral("Threads/Core:"), w), 2, 2);
    form->addWidget(dsTpcEdit_, 2, 3);
    form->addWidget(new QLabel(QStringLiteral("Cooler Score:"), w), 3, 0);
    form->addWidget(dsCoolerEdit_, 3, 1);

    layout->addLayout(form);

    auto *btns = new QHBoxLayout();
    dsRunBtn_ = new QPushButton(QStringLiteral("Predict Die Sense"), w);
    dsRunBtn_->setObjectName(QStringLiteral("r9D12DieSenseRunBtn"));
    dsSweepBtn_ = new QPushButton(QStringLiteral("Plot Frequency Sweep"), w);
    dsSweepBtn_->setObjectName(QStringLiteral("r9D12DieSenseSweepBtn"));
    btns->addWidget(dsRunBtn_);
    btns->addWidget(dsSweepBtn_);
    btns->addStretch(1);
    layout->addLayout(btns);
    layout->addStretch(1);

    connect(dsRunBtn_, &QPushButton::clicked, this, &R9D12DbQueryPanel::onDieSenseRunClicked);
    connect(dsSweepBtn_, &QPushButton::clicked, this, &R9D12DbQueryPanel::onDieSenseSweepClicked);
    return w;
}

QWidget *R9D12DbQueryPanel::buildEffEvalTab(QWidget *parent) {
    auto *w = new QWidget(parent);
    auto *layout = new QVBoxLayout(w);

    auto *hint = new QLabel(QString::fromLatin1(core::R84EffEvaluator::initialHintText()), w);
    hint->setWordWrap(true);
    layout->addWidget(hint);

    auto *form = new QGridLayout();
    effBenchCombo_ = new QComboBox(w);
    effBenchCombo_->setObjectName(QStringLiteral("r9D12EffBenchCombo"));
    const std::vector<const char *> &names = core::r84EffBenchmarkNames();
    for (std::size_t i = 0; i < names.size(); ++i) {
        effBenchCombo_->addItem(QString::fromLatin1(names[i]));
    }
    effBenchCombo_->setCurrentIndex(static_cast<int>(core::R84EffBenchmark::CinebenchR15));

    effVendorCombo_ = new QComboBox(w);
    effVendorCombo_->setObjectName(QStringLiteral("r9D12EffVendorCombo"));
    effVendorCombo_->addItem(QStringLiteral("Intel"));
    effVendorCombo_->addItem(QStringLiteral("AMD (No-Op)"));

    effCoresEdit_ = new QLineEdit(QStringLiteral("8"), w);
    effCoresEdit_->setObjectName(QStringLiteral("r9D12EffCoresEdit"));
    effFreqEdit_ = new QLineEdit(QStringLiteral("5000"), w);
    effFreqEdit_->setObjectName(QStringLiteral("r9D12EffFreqEdit"));
    effScoreEdit_ = new QLineEdit(QStringLiteral("2300"), w);
    effScoreEdit_->setObjectName(QStringLiteral("r9D12EffScoreEdit"));
    effMinutesEdit_ = new QLineEdit(QStringLiteral("0"), w);
    effMinutesEdit_->setObjectName(QStringLiteral("r9D12EffMinutesEdit"));
    effSecondsEdit_ = new QLineEdit(QStringLiteral("7.18"), w);
    effSecondsEdit_->setObjectName(QStringLiteral("r9D12EffSecondsEdit"));

    form->addWidget(new QLabel(QStringLiteral("Benchmark:"), w), 0, 0);
    form->addWidget(effBenchCombo_, 0, 1);
    form->addWidget(new QLabel(QStringLiteral("Vendor:"), w), 0, 2);
    form->addWidget(effVendorCombo_, 0, 3);
    form->addWidget(new QLabel(QStringLiteral("Cores:"), w), 1, 0);
    form->addWidget(effCoresEdit_, 1, 1);
    form->addWidget(new QLabel(QStringLiteral("Frequency (MHz):"), w), 1, 2);
    form->addWidget(effFreqEdit_, 1, 3);
    form->addWidget(new QLabel(QStringLiteral("Score:"), w), 2, 0);
    form->addWidget(effScoreEdit_, 2, 1);
    form->addWidget(new QLabel(QStringLiteral("Minutes:"), w), 2, 2);
    form->addWidget(effMinutesEdit_, 2, 3);
    form->addWidget(new QLabel(QStringLiteral("Seconds:"), w), 3, 0);
    form->addWidget(effSecondsEdit_, 3, 1);

    layout->addLayout(form);

    auto *btns = new QHBoxLayout();
    effRunBtn_ = new QPushButton(QStringLiteral("Evaluate Efficiency"), w);
    effRunBtn_->setObjectName(QStringLiteral("r9D12EffRunBtn"));
    btns->addWidget(effRunBtn_);
    btns->addStretch(1);
    layout->addLayout(btns);
    layout->addStretch(1);

    onEffBenchmarkChanged(effBenchCombo_->currentIndex());

    connect(effBenchCombo_,
            static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
            this,
            &R9D12DbQueryPanel::onEffBenchmarkChanged);
    connect(effRunBtn_, &QPushButton::clicked, this, &R9D12DbQueryPanel::onEffRunClicked);
    return w;
}

QWidget *R9D12DbQueryPanel::buildIntelVfTab(QWidget *parent) {
    auto *w = new QWidget(parent);
    auto *layout = new QVBoxLayout(w);
    auto *form = new QGridLayout();

    vfIsAdlCheck_ = new QCheckBox(QStringLiteral("ADL+ Path (is_adl)"), w);
    vfIsAdlCheck_->setObjectName(QStringLiteral("r9D12VfIsAdlCheck"));
    vfIsAdlCheck_->setChecked(true);

    vfAvxCheck_ = new QCheckBox(QStringLiteral("AVX Curve (+20 mV)"), w);
    vfAvxCheck_->setObjectName(QStringLiteral("r9D12VfAvxCheck"));
    vfAvxCheck_->setChecked(false);

    vfBrandEdit_ = new QLineEdit(QStringLiteral("Intel Core i9-12900K"), w);
    vfBrandEdit_->setObjectName(QStringLiteral("r9D12VfBrandEdit"));

    vfVrmTypeSpin_ = new QSpinBox(w);
    vfVrmTypeSpin_->setObjectName(QStringLiteral("r9D12VfVrmTypeSpin"));
    vfVrmTypeSpin_->setRange(0, 8);
    vfVrmTypeSpin_->setValue(5);

    vfVrmLevelSpin_ = new QSpinBox(w);
    vfVrmLevelSpin_->setObjectName(QStringLiteral("r9D12VfVrmLevelSpin"));
    vfVrmLevelSpin_->setRange(1, 8);
    vfVrmLevelSpin_->setValue(4);

    vfAcLlSpin_ = new QDoubleSpinBox(w);
    vfAcLlSpin_->setObjectName(QStringLiteral("r9D12VfAcLlSpin"));
    vfAcLlSpin_->setRange(0.0, 10.0);
    vfAcLlSpin_->setDecimals(3);
    vfAcLlSpin_->setSingleStep(0.05);
    vfAcLlSpin_->setValue(0.45);

    vfDcLlSpin_ = new QDoubleSpinBox(w);
    vfDcLlSpin_->setObjectName(QStringLiteral("r9D12VfDcLlSpin"));
    vfDcLlSpin_->setRange(0.0, 10.0);
    vfDcLlSpin_->setDecimals(3);
    vfDcLlSpin_->setSingleStep(0.05);
    vfDcLlSpin_->setValue(0.99);

    vfSimVidSpin_ = new QSpinBox(w);
    vfSimVidSpin_->setObjectName(QStringLiteral("r9D12VfSimVidSpin"));
    vfSimVidSpin_->setRange(500, 2200);
    vfSimVidSpin_->setValue(1180);

    vfSimCurrentSpin_ = new QSpinBox(w);
    vfSimCurrentSpin_->setObjectName(QStringLiteral("r9D12VfSimCurrentSpin"));
    vfSimCurrentSpin_->setRange(0, 500);
    vfSimCurrentSpin_->setValue(120);

    form->addWidget(vfIsAdlCheck_, 0, 0, 1, 2);
    form->addWidget(vfAvxCheck_, 0, 2, 1, 2);
    form->addWidget(new QLabel(QStringLiteral("CPU Brand:"), w), 1, 0);
    form->addWidget(vfBrandEdit_, 1, 1, 1, 3);
    form->addWidget(new QLabel(QStringLiteral("VRM Type (0..8):"), w), 2, 0);
    form->addWidget(vfVrmTypeSpin_, 2, 1);
    form->addWidget(new QLabel(QStringLiteral("VRM Level (1..8):"), w), 2, 2);
    form->addWidget(vfVrmLevelSpin_, 2, 3);
    form->addWidget(new QLabel(QStringLiteral("AC LL (mOhm):"), w), 3, 0);
    form->addWidget(vfAcLlSpin_, 3, 1);
    form->addWidget(new QLabel(QStringLiteral("DC LL (mOhm):"), w), 3, 2);
    form->addWidget(vfDcLlSpin_, 3, 3);
    form->addWidget(new QLabel(QStringLiteral("Nominal/Offline VID (mV):"), w), 4, 0);
    form->addWidget(vfSimVidSpin_, 4, 1);
    form->addWidget(new QLabel(QStringLiteral("Nominal/Offline Current (A):"), w), 4, 2);
    form->addWidget(vfSimCurrentSpin_, 4, 3);

    layout->addLayout(form);

    auto *btns = new QHBoxLayout();
    vfRunBtn_ = new QPushButton(QStringLiteral("Run Sample & Plot Curve"), w);
    vfRunBtn_->setObjectName(QStringLiteral("r9D12VfRunBtn"));
    vfCompareBtn_ = new QPushButton(QStringLiteral("Plot Non-AVX + AVX Compare"), w);
    vfCompareBtn_->setObjectName(QStringLiteral("r9D12VfCompareBtn"));
    btns->addWidget(vfRunBtn_);
    btns->addWidget(vfCompareBtn_);
    btns->addStretch(1);
    layout->addLayout(btns);
    layout->addStretch(1);

    connect(vfRunBtn_, &QPushButton::clicked, this, &R9D12DbQueryPanel::onIntelVfRunClicked);
    connect(vfCompareBtn_, &QPushButton::clicked, this, &R9D12DbQueryPanel::onIntelVfCompareClicked);
    return w;
}

QWidget *R9D12DbQueryPanel::buildHedtQueryTab(QWidget *parent) {
    auto *w = new QWidget(parent);
    auto *layout = new QVBoxLayout(w);
    auto *form = new QGridLayout();

    hedtMoboEdit_ = new QLineEdit(QStringLiteral("ROG RAMPAGE VI EXTREME ENCORE"), w);
    hedtMoboEdit_->setObjectName(QStringLiteral("r9D12HedtMoboEdit"));

    hedtBrandEdit_ = new QLineEdit(QStringLiteral("Intel Core i9-10980XE"), w);
    hedtBrandEdit_->setObjectName(QStringLiteral("r9D12HedtBrandEdit"));

    hedtScalerCombo_ = new QComboBox(w);
    hedtScalerCombo_->setObjectName(QStringLiteral("r9D12HedtScalerCombo"));
    const std::vector<const char *> &scalers = core::r84HedtScalerItems();
    for (std::size_t i = 0; i < scalers.size(); ++i) {
        hedtScalerCombo_->addItem(QString::fromLatin1(scalers[i]));
    }

    hedtP0Spin_ = new QSpinBox(w);
    hedtP0Spin_->setObjectName(QStringLiteral("r9D12HedtP0Spin"));
    hedtP0Spin_->setRange(1000, 7000);
    hedtP0Spin_->setValue(4000);

    hedtP1Spin_ = new QSpinBox(w);
    hedtP1Spin_->setObjectName(QStringLiteral("r9D12HedtP1Spin"));
    hedtP1Spin_->setRange(1000, 7000);
    hedtP1Spin_->setValue(3600);

    hedtTargetSpin_ = new QSpinBox(w);
    hedtTargetSpin_->setObjectName(QStringLiteral("r9D12HedtTargetSpin"));
    hedtTargetSpin_->setRange(1000, 7000);
    hedtTargetSpin_->setValue(4500);

    hedtCoolerSpin_ = new QSpinBox(w);
    hedtCoolerSpin_->setObjectName(QStringLiteral("r9D12HedtCoolerSpin"));
    hedtCoolerSpin_->setRange(1, 1000);
    hedtCoolerSpin_->setValue(163);

    hedtCoresSpin_ = new QSpinBox(w);
    hedtCoresSpin_->setObjectName(QStringLiteral("r9D12HedtCoresSpin"));
    hedtCoresSpin_->setRange(1, 64);
    hedtCoresSpin_->setValue(10);

    hedtWorstVidSpin_ = new QSpinBox(w);
    hedtWorstVidSpin_->setObjectName(QStringLiteral("r9D12HedtWorstVidSpin"));
    hedtWorstVidSpin_->setRange(500, 2000);
    hedtWorstVidSpin_->setValue(1150);

    hedtAvgVidSpin_ = new QSpinBox(w);
    hedtAvgVidSpin_->setObjectName(QStringLiteral("r9D12HedtAvgVidSpin"));
    hedtAvgVidSpin_->setRange(500, 2000);
    hedtAvgVidSpin_->setValue(1100);

    hedtHtCheck_ = new QCheckBox(QStringLiteral("HT Enabled"), w);
    hedtHtCheck_->setObjectName(QStringLiteral("r9D12HedtHtCheck"));
    hedtHtCheck_->setChecked(true);

    hedtEcRam45Edit_ = new QLineEdit(QStringLiteral("0x10"), w);
    hedtEcRam45Edit_->setObjectName(QStringLiteral("r9D12HedtEcRam45Edit"));

    hedtArmWriteCheck_ = new QCheckBox(QStringLiteral("Arm X2999 Mode 1 HW Write (MSR 0x1AD/0x150)"), w);
    hedtArmWriteCheck_->setObjectName(QStringLiteral("r9D12HedtArmWriteCheck"));
    hedtArmWriteCheck_->setChecked(false);

    form->addWidget(new QLabel(QStringLiteral("Motherboard:"), w), 0, 0);
    form->addWidget(hedtMoboEdit_, 0, 1, 1, 3);
    form->addWidget(new QLabel(QStringLiteral("CPU Brand:"), w), 1, 0);
    form->addWidget(hedtBrandEdit_, 1, 1);
    form->addWidget(new QLabel(QStringLiteral("Scaler:"), w), 1, 2);
    form->addWidget(hedtScalerCombo_, 1, 3);
    form->addWidget(new QLabel(QStringLiteral("P0 Freq (MHz):"), w), 2, 0);
    form->addWidget(hedtP0Spin_, 2, 1);
    form->addWidget(new QLabel(QStringLiteral("P1 Freq (MHz):"), w), 2, 2);
    form->addWidget(hedtP1Spin_, 2, 3);
    form->addWidget(new QLabel(QStringLiteral("Target Freq (MHz):"), w), 3, 0);
    form->addWidget(hedtTargetSpin_, 3, 1);
    form->addWidget(new QLabel(QStringLiteral("Cooler Score:"), w), 3, 2);
    form->addWidget(hedtCoolerSpin_, 3, 3);
    form->addWidget(new QLabel(QStringLiteral("Cores:"), w), 4, 0);
    form->addWidget(hedtCoresSpin_, 4, 1);
    form->addWidget(new QLabel(QStringLiteral("Worst / Avg VID (mV):"), w), 4, 2);
    auto *vidPair = new QHBoxLayout();
    vidPair->setContentsMargins(0, 0, 0, 0);
    vidPair->addWidget(hedtWorstVidSpin_);
    vidPair->addWidget(hedtAvgVidSpin_);
    form->addLayout(vidPair, 4, 3);
    form->addWidget(hedtHtCheck_, 5, 0, 1, 2);
    form->addWidget(new QLabel(QStringLiteral("ECRAM 45 (hex/dec):"), w), 5, 2);
    form->addWidget(hedtEcRam45Edit_, 5, 3);
    form->addWidget(hedtArmWriteCheck_, 6, 0, 1, 4);

    layout->addLayout(form);

    auto *btns = new QHBoxLayout();
    hedtOutputsBtn_ = new QPushButton(QStringLiteral("Get Outputs"), w);
    hedtOutputsBtn_->setObjectName(QStringLiteral("r9D12HedtOutputsBtn"));
    hedtCheckVfsBtn_ = new QPushButton(QStringLiteral("Check V/F (15pt)"), w);
    hedtCheckVfsBtn_->setObjectName(QStringLiteral("r9D12HedtCheckVfsBtn"));
    hedtMode0Btn_ = new QPushButton(QStringLiteral("X2999 Predict"), w);
    hedtMode0Btn_->setObjectName(QStringLiteral("r9D12HedtMode0Btn"));
    hedtMode1Btn_ = new QPushButton(QStringLiteral("X2999 Apply HW"), w);
    hedtMode1Btn_->setObjectName(QStringLiteral("r9D12HedtMode1Btn"));
    hedtMode2Btn_ = new QPushButton(QStringLiteral("X2999 Check BIOS"), w);
    hedtMode2Btn_->setObjectName(QStringLiteral("r9D12HedtMode2Btn"));
    hedtClearBtn_ = new QPushButton(QStringLiteral("Clear"), w);
    hedtClearBtn_->setObjectName(QStringLiteral("r9D12HedtClearBtn"));

    btns->addWidget(hedtOutputsBtn_);
    btns->addWidget(hedtCheckVfsBtn_);
    btns->addWidget(hedtMode0Btn_);
    btns->addWidget(hedtMode1Btn_);
    btns->addWidget(hedtMode2Btn_);
    btns->addWidget(hedtClearBtn_);
    btns->addStretch(1);
    layout->addLayout(btns);
    layout->addStretch(1);

    connect(hedtOutputsBtn_, &QPushButton::clicked, this, &R9D12DbQueryPanel::onHedtOutputsClicked);
    connect(hedtCheckVfsBtn_, &QPushButton::clicked, this, &R9D12DbQueryPanel::onHedtCheckVfsClicked);
    connect(hedtMode0Btn_, &QPushButton::clicked, this, &R9D12DbQueryPanel::onHedtMode0Clicked);
    connect(hedtMode1Btn_, &QPushButton::clicked, this, &R9D12DbQueryPanel::onHedtMode1Clicked);
    connect(hedtMode2Btn_, &QPushButton::clicked, this, &R9D12DbQueryPanel::onHedtMode2Clicked);
    connect(hedtClearBtn_, &QPushButton::clicked, this, &R9D12DbQueryPanel::onHedtClearClicked);
    return w;
}

QWidget *R9D12DbQueryPanel::buildIntelClientTab(QWidget *parent) {
    auto *w = new QWidget(parent);
    auto *layout = new QVBoxLayout(w);
    auto *form = new QGridLayout();

    clientIsAmdCheck_ = new QCheckBox(QStringLiteral("Simulate AMD Host (Rejection Gate)"), w);
    clientIsAmdCheck_->setObjectName(QStringLiteral("r9D12ClientIsAmdCheck"));
    clientIsAmdCheck_->setChecked(false);

    clientIsAdlCheck_ = new QCheckBox(QStringLiteral("ADL+ Client"), w);
    clientIsAdlCheck_->setObjectName(QStringLiteral("r9D12ClientIsAdlCheck"));
    clientIsAdlCheck_->setChecked(true);

    clientBrandEdit_ = new QLineEdit(QStringLiteral("Intel Core i9-12900K"), w);
    clientBrandEdit_->setObjectName(QStringLiteral("r9D12ClientBrandEdit"));

    clientCoolerSpin_ = new QDoubleSpinBox(w);
    clientCoolerSpin_->setObjectName(QStringLiteral("r9D12ClientCoolerSpin"));
    clientCoolerSpin_->setRange(1.0, 1000.0);
    clientCoolerSpin_->setDecimals(1);
    clientCoolerSpin_->setValue(163.0);

    clientLoadlineSpin_ = new QDoubleSpinBox(w);
    clientLoadlineSpin_->setObjectName(QStringLiteral("r9D12ClientLoadlineSpin"));
    clientLoadlineSpin_->setRange(0.0, 10.0);
    clientLoadlineSpin_->setDecimals(2);
    clientLoadlineSpin_->setValue(4.0);

    clientPCoresSpin_ = new QSpinBox(w);
    clientPCoresSpin_->setObjectName(QStringLiteral("r9D12ClientPCoresSpin"));
    clientPCoresSpin_->setRange(1, 32);
    clientPCoresSpin_->setValue(8);

    clientSamplesSpin_ = new QSpinBox(w);
    clientSamplesSpin_->setObjectName(QStringLiteral("r9D12ClientSamplesSpin"));
    clientSamplesSpin_->setRange(0, 500);
    clientSamplesSpin_->setValue(100);

    clientSimVidSpin_ = new QSpinBox(w);
    clientSimVidSpin_->setObjectName(QStringLiteral("r9D12ClientSimVidSpin"));
    clientSimVidSpin_->setRange(500, 2200);
    clientSimVidSpin_->setValue(1210);

    form->addWidget(clientIsAmdCheck_, 0, 0, 1, 2);
    form->addWidget(clientIsAdlCheck_, 0, 2, 1, 2);
    form->addWidget(new QLabel(QStringLiteral("CPU Brand:"), w), 1, 0);
    form->addWidget(clientBrandEdit_, 1, 1, 1, 3);
    form->addWidget(new QLabel(QStringLiteral("Cooler Score:"), w), 2, 0);
    form->addWidget(clientCoolerSpin_, 2, 1);
    form->addWidget(new QLabel(QStringLiteral("Loadline:"), w), 2, 2);
    form->addWidget(clientLoadlineSpin_, 2, 3);
    form->addWidget(new QLabel(QStringLiteral("P-Cores:"), w), 3, 0);
    form->addWidget(clientPCoresSpin_, 3, 1);
    form->addWidget(new QLabel(QStringLiteral("Sample Count:"), w), 3, 2);
    form->addWidget(clientSamplesSpin_, 3, 3);
    form->addWidget(new QLabel(QStringLiteral("Nominal/Offline VID (mV):"), w), 4, 0);
    form->addWidget(clientSimVidSpin_, 4, 1);

    layout->addLayout(form);

    auto *btns = new QHBoxLayout();
    clientGetBtn_ = new QPushButton(QStringLiteral("Run Get (Sample & Predict)"), w);
    clientGetBtn_->setObjectName(QStringLiteral("r9D12ClientGetBtn"));
    clientPlotBtn_ = new QPushButton(QStringLiteral("Plot 3 Curves (Non-AVX/AVX/Cache)"), w);
    clientPlotBtn_->setObjectName(QStringLiteral("r9D12ClientPlotBtn"));
    clientResetBtn_ = new QPushButton(QStringLiteral("Reset Session"), w);
    clientResetBtn_->setObjectName(QStringLiteral("r9D12ClientResetBtn"));
    btns->addWidget(clientGetBtn_);
    btns->addWidget(clientPlotBtn_);
    btns->addWidget(clientResetBtn_);
    btns->addStretch(1);
    layout->addLayout(btns);
    layout->addStretch(1);

    connect(clientGetBtn_, &QPushButton::clicked, this, &R9D12DbQueryPanel::onClientGetClicked);
    connect(clientPlotBtn_, &QPushButton::clicked, this, &R9D12DbQueryPanel::onClientPlotClicked);
    connect(clientResetBtn_, &QPushButton::clicked, this, &R9D12DbQueryPanel::onClientResetClicked);
    return w;
}

void R9D12DbQueryPanel::setTableHeaders(const QStringList &headers) {
    if (!resultsTable_) return;
    resultsTable_->clearContents();
    resultsTable_->setRowCount(0);
    resultsTable_->setColumnCount(headers.size());
    resultsTable_->setHorizontalHeaderLabels(headers);
}

void R9D12DbQueryPanel::appendTableRow(const QStringList &cells) {
    if (!resultsTable_) return;
    const int row = resultsTable_->rowCount();
    resultsTable_->insertRow(row);
    const int cols = resultsTable_->columnCount();
    for (int c = 0; c < cols; ++c) {
        const QString text = (c < cells.size()) ? cells.at(c) : QString();
        resultsTable_->setItem(row, c, new QTableWidgetItem(text));
    }
}

void R9D12DbQueryPanel::setStatus(const QString &text, bool isError) {
    r9SetStatusBanner(statusBanner_, text, isError);
}

void R9D12DbQueryPanel::recordDialogNotice(const core::R84S08S09Status &st) {
    if (st.showsDialog) {
        lastDialogTitle_ = QString::fromStdString(st.dialogTitle);
        lastDialogMessage_ = QString::fromStdString(st.dialogText);
    } else {
        lastDialogTitle_.clear();
        lastDialogMessage_.clear();
    }
}

bool R9D12DbQueryPanel::confirmLiveHardwareAction(const QString &title, const QString &details) {
    return r9ConfirmHardwareWrite(
        this,
        title,
        details,
        suppressDialogs_,
        defaultConfirmWhenSuppressed_,
        confirmHook_);
}

core::R84HedtQueryInputs R9D12DbQueryPanel::readHedtInputs() const {
    core::R84HedtQueryInputs in;
    in.p0FreqMhz = hedtP0Spin_->value();
    in.p1FreqMhz = hedtP1Spin_->value();
    in.targetFreqMhz = hedtTargetSpin_->value();
    in.coolerScore = hedtCoolerSpin_->value();
    in.numberCores = hedtCoresSpin_->value();
    in.worstCoreVidMv = hedtWorstVidSpin_->value();
    in.avgCoreVidMv = hedtAvgVidSpin_->value();
    in.htEnabled = hedtHtCheck_->isChecked() ? 1 : 0;
    in.scalerIndex = hedtScalerCombo_->currentIndex();
    return in;
}

core::R84HedtX2999Context R9D12DbQueryPanel::readHedtContext(
    const core::R84HedtQueryInputs &in) const {
    core::R84HedtX2999Context ctx;
    ctx.moboName = hedtMoboEdit_->text().toStdString();
    ctx.cpuBrand = hedtBrandEdit_->text().toStdString();
    ctx.coreCount = in.numberCores;
    ctx.logicalCpus = in.numberCores * (in.htEnabled ? 2 : 1);
    ctx.avxOffsetLive = 2;
    if (!loadedDatasetVids_.empty()) {
        ctx.coreVidsMv = loadedDatasetVids_;
    } else {
        ctx.coreVidsMv.push_back(in.avgCoreVidMv);
        ctx.coreVidsMv.push_back(in.worstCoreVidMv);
    }
    std::uint32_t ec45 = 0u;
    if (parseFlexibleUint32(hedtEcRam45Edit_->text(), ec45) && ec45 <= 0xffu) {
        ctx.ecRam45Actual = static_cast<std::uint8_t>(ec45);
    } else {
        ctx.ecRam45Actual = core::r84HedtExpectedBiosRecog(ctx.cpuBrand, ctx.logicalCpus);
    }
    return ctx;
}

core::R84IntelClientConfig R9D12DbQueryPanel::readIntelClientConfig() const {
    core::R84IntelClientConfig cfg;
    cfg.isAmd = clientIsAmdCheck_->isChecked();
    cfg.isAdl = clientIsAdlCheck_->isChecked();
    cfg.brandString = clientBrandEdit_->text().toStdString();
    cfg.coolerScore = clientCoolerSpin_->value();
    cfg.loadline = clientLoadlineSpin_->value();
    cfg.pCoreCount = clientPCoresSpin_->value();
    cfg.sampleCount = static_cast<unsigned>(std::max(0, clientSamplesSpin_->value()));
    return cfg;
}

// ---------------------------------------------------------------------------
// Subcommand 1: diesense
// ---------------------------------------------------------------------------

core::R84DieSenseResult R9D12DbQueryPanel::runDieSensePredict() {
    core::R84DieSenseStringInputs s;
    s.freqMhz = dsFreqEdit_->text().toStdString();
    s.vidMv = dsVidEdit_->text().toStdString();
    s.acdcLoadlineMohm = dsAcdcEdit_->text().toStdString();
    s.vrmLoadlineMohm = dsVrmEdit_->text().toStdString();
    s.cores = dsCoresEdit_->text().toStdString();
    s.threadsPerCore = dsTpcEdit_->text().toStdString();
    s.coolerScore = dsCoolerEdit_->text().toStdString();

    const core::R84DieSensePredictor predictor(currentPolicy());
    const core::R84DieSenseResult res = predictor.predictFromStrings(s);
    recordDialogNotice(res.status);

    setTableHeaders(QStringList() << QStringLiteral("Metric")
                                  << QStringLiteral("Value")
                                  << QStringLiteral("Unit / Type")
                                  << QStringLiteral("Diagnostic"));

    if (res.status.error != 0) {
        const QString errMsg = QStringLiteral("DieSense error (%1): %2")
                                   .arg(res.status.error)
                                   .arg(QString::fromStdString(res.status.detail));
        appendTableRow(QStringList() << QStringLiteral("error")
                                     << QString::number(res.status.error)
                                     << QStringLiteral("errno")
                                     << QString::fromStdString(res.status.detail));
        logView_->setPlainText(errMsg);
        setStatus(errMsg, true);
        return res;
    }

    appendTableRow(QStringList() << QStringLiteral("Die Sense Voltage")
                                 << QString::number(res.predictedDieSenseMv)
                                 << QStringLiteral("mV")
                                 << QStringLiteral("VID=%1 mV").arg(res.resolvedInputs.vidMv));
    appendTableRow(QStringList() << QStringLiteral("Predicted Current")
                                 << QString::number(res.predictedCurrentA)
                                 << QStringLiteral("A")
                                 << (res.currentFloorApplied ? QStringLiteral("Floor 5A applied")
                                                             : QStringLiteral("Normal")));
    appendTableRow(QStringList() << QStringLiteral("Branch Taken")
                                 << QString::number(res.branchTaken)
                                 << QStringLiteral("1..3")
                                 << QStringLiteral("r1=%1, r2=%2, r3=%3")
                                        .arg(res.r1Linear)
                                        .arg(QString::number(res.r2Poly, 'f', 2))
                                        .arg(res.r3LowFreq));
    appendTableRow(QStringList() << QStringLiteral("S08-B2 Empty C2 Halving")
                                 << (res.legacyEmptyC2HalvingWitnessed ? QStringLiteral("true")
                                                                       : QStringLiteral("false"))
                                 << QStringLiteral("flag")
                                 << (currentPolicy() == core::R84S08S09Policy::SafeHardwareWrite
                                         ? QStringLiteral("Safe poly4 active")
                                         : QStringLiteral("Replay witness")));

    logView_->setPlainText(QString::fromStdString(res.formattedOutput));
    setStatus(QStringLiteral("DieSense: %1 mV @ %2 A (Branch %3)")
                  .arg(res.predictedDieSenseMv)
                  .arg(res.predictedCurrentA)
                  .arg(res.branchTaken),
              false);

    // Plot a contextual frequency curve around the operating point.
    QVector<QPointF> voltPts;
    QVector<QPointF> currPts;
    for (unsigned f = 3800u; f <= 5600u; f += 100u) {
        core::R84DieSenseInputs ptIn = res.resolvedInputs;
        ptIn.freqMhz = f;
        const core::R84DieSenseResult ptRes = predictor.predict(ptIn);
        if (ptRes.status.error == 0) {
            voltPts.push_back(QPointF(static_cast<double>(f), static_cast<double>(ptRes.predictedDieSenseMv)));
            currPts.push_back(QPointF(static_cast<double>(f), static_cast<double>(ptRes.predictedCurrentA)));
        }
    }
    curveWidget_->setTitle(QStringLiteral("Die Sense Predict Curve (3800..5600 MHz)"));
    curveWidget_->setAxisLabels(QStringLiteral("Frequency (MHz)"), QStringLiteral("Die Sense (mV) / Current (A)"));
    curveWidget_->setAutoBounds(true);
    QVector<R9SimpleCurveWidget::Series> series;
    series.push_back(R9SimpleCurveWidget::Series(QStringLiteral("Die Sense (mV)"), QColor(0x4f, 0xc3, 0xf7), voltPts, true));
    series.push_back(R9SimpleCurveWidget::Series(QStringLiteral("Current (A)"), QColor(0xff, 0xb7, 0x4d), currPts, true));
    curveWidget_->setSeries(series);
    return res;
}

int R9D12DbQueryPanel::runDieSenseSweep() {
    const core::R84DieSenseResult base = runDieSensePredict();
    if (base.status.error != 0) return base.status.error;

    const core::R84DieSensePredictor predictor(currentPolicy());
    setTableHeaders(QStringList() << QStringLiteral("Freq (MHz)")
                                  << QStringLiteral("Die Sense (mV)")
                                  << QStringLiteral("Current (A)")
                                  << QStringLiteral("Branch"));
    for (unsigned f = 3800u; f <= 5600u; f += 100u) {
        core::R84DieSenseInputs ptIn = base.resolvedInputs;
        ptIn.freqMhz = f;
        const core::R84DieSenseResult r = predictor.predict(ptIn);
        if (r.status.error != 0) continue;
        appendTableRow(QStringList() << QString::number(f)
                                     << QString::number(r.predictedDieSenseMv)
                                     << QString::number(r.predictedCurrentA)
                                     << QString::number(r.branchTaken));
    }
    setStatus(QStringLiteral("DieSense sweep complete (3800..5600 MHz, 19 points)"), false);
    return 0;
}

// ---------------------------------------------------------------------------
// Subcommand 2: eff-eval
// ---------------------------------------------------------------------------

core::R84EffResult R9D12DbQueryPanel::runEffEval() {
    core::R84EffInputs in;
    in.benchmark = static_cast<core::R84EffBenchmark>(std::max(0, effBenchCombo_->currentIndex()));
    in.vendor = (effVendorCombo_->currentIndex() == 1) ? core::R84EffVendor::Amd
                                                       : core::R84EffVendor::Intel;

    const QString coresText = effCoresEdit_->text().trimmed();
    in.hasCoresField = !coresText.isEmpty();
    if (in.hasCoresField) {
        bool ok = false;
        const unsigned v = coresText.toUInt(&ok);
        if (!ok) {
            core::R84EffResult bad;
            bad.status.error = -EINVAL;
            bad.status.detail = "Invalid cores value";
            setStatus(QStringLiteral("Eff Eval error: invalid cores field"), true);
            return bad;
        }
        in.cores = v;
    }

    const QString freqText = effFreqEdit_->text().trimmed();
    in.hasFreqField = !freqText.isEmpty();
    if (in.hasFreqField) {
        bool ok = false;
        const unsigned v = freqText.toUInt(&ok);
        if (!ok) {
            core::R84EffResult bad;
            bad.status.error = -EINVAL;
            bad.status.detail = "Invalid frequency value";
            setStatus(QStringLiteral("Eff Eval error: invalid frequency field"), true);
            return bad;
        }
        in.freqMhz = v;
    }

    const QString scoreText = effScoreEdit_->text().trimmed();
    in.hasScoreField = !scoreText.isEmpty();
    if (in.hasScoreField) {
        bool ok = false;
        in.score = scoreText.toDouble(&ok);
        if (!ok) {
            core::R84EffResult bad;
            bad.status.error = -EINVAL;
            bad.status.detail = "Invalid score value";
            setStatus(QStringLiteral("Eff Eval error: invalid score field"), true);
            return bad;
        }
    }

    const QString minText = effMinutesEdit_->text().trimmed();
    in.hasMinutesField = !minText.isEmpty();
    if (in.hasMinutesField) {
        bool ok = false;
        in.minutes = minText.toDouble(&ok);
        if (!ok) {
            core::R84EffResult bad;
            bad.status.error = -EINVAL;
            bad.status.detail = "Invalid minutes value";
            setStatus(QStringLiteral("Eff Eval error: invalid minutes field"), true);
            return bad;
        }
    }

    const QString secText = effSecondsEdit_->text().trimmed();
    in.hasSecondsField = !secText.isEmpty();
    if (in.hasSecondsField) {
        bool ok = false;
        in.seconds = secText.toDouble(&ok);
        if (!ok) {
            core::R84EffResult bad;
            bad.status.error = -EINVAL;
            bad.status.detail = "Invalid seconds value";
            setStatus(QStringLiteral("Eff Eval error: invalid seconds field"), true);
            return bad;
        }
    }

    const core::R84EffEvaluator evaluator(currentPolicy());
    const core::R84EffResult res = evaluator.evaluate(in);
    recordDialogNotice(res.status);

    setTableHeaders(QStringList() << QStringLiteral("Benchmark / Field")
                                  << QStringLiteral("Value")
                                  << QStringLiteral("Status")
                                  << QStringLiteral("Detail"));

    appendTableRow(QStringList() << QStringLiteral("Benchmark")
                                 << effBenchCombo_->currentText()
                                 << effVendorCombo_->currentText()
                                 << (core::r84EffIsTimeBased(in.benchmark)
                                         ? QStringLiteral("Time-based (%1 s)").arg(QString::number(res.totalSeconds, 'f', 3))
                                         : QStringLiteral("Score-based (%1)").arg(QString::number(in.score, 'g', 6))));
    appendTableRow(QStringList() << QStringLiteral("Efficiency")
                                 << (res.computed ? QString::number(res.efficiency, 'g', 6) : QStringLiteral("N/A"))
                                 << (res.computed ? QStringLiteral("Computed") : QStringLiteral("Not Computed"))
                                 << QString::fromStdString(res.status.detail));
    appendTableRow(QStringList() << QStringLiteral("S08-B3 Zero-Freq Guard")
                                 << (res.zeroFreqGuarded ? QStringLiteral("guarded")
                                                         : (res.legacyZeroFreqUnguardedWitnessed
                                                                ? QStringLiteral("replay_witnessed")
                                                                : QStringLiteral("not_triggered")))
                                 << (res.amdUnimplementedNoOp ? QStringLiteral("AMD no-op") : QStringLiteral("Active"))
                                 << (res.status.showsDialog ? QString::fromStdString(res.status.dialogText)
                                                            : QStringLiteral("OK")));

    if (res.status.error != 0) {
        const QString errMsg = QStringLiteral("Eff Eval error (%1): %2")
                                   .arg(res.status.error)
                                   .arg(QString::fromStdString(res.status.detail));
        logView_->setPlainText(errMsg);
        setStatus(errMsg, true);
        return res;
    }

    if (res.amdUnimplementedNoOp) {
        logView_->setPlainText(QString::fromStdString(res.status.detail));
        setStatus(QStringLiteral("Eff Eval: AMD vendor path is unimplemented no-op (ELF parity)"), false);
        return res;
    }

    logView_->setPlainText(QString::fromStdString(res.formattedOutput));
    setStatus(QString::fromStdString(res.formattedOutput), false);

    // Plot efficiency sensitivity curve around the selected frequency.
    QVector<QPointF> pts;
    const int centerF = static_cast<int>(std::min<unsigned>(in.freqMhz, 20000u));
    const int loF = std::max(1000, centerF - 800);
    const int hiF = centerF + 800;
    for (int f = loF; f <= hiF; f += 100) {
        core::R84EffInputs sweepIn = in;
        sweepIn.freqMhz = static_cast<unsigned>(f);
        const core::R84EffResult sr = evaluator.evaluate(sweepIn);
        if (sr.status.error == 0 && sr.computed && std::isfinite(sr.efficiency)) {
            pts.push_back(QPointF(static_cast<double>(f), sr.efficiency));
        }
    }
    curveWidget_->setTitle(QStringLiteral("Efficiency vs Frequency (%1)").arg(effBenchCombo_->currentText()));
    curveWidget_->setAxisLabels(QStringLiteral("Frequency (MHz)"), QStringLiteral("Efficiency Ratio"));
    curveWidget_->setAutoBounds(true);
    QVector<R9SimpleCurveWidget::Series> series;
    series.push_back(R9SimpleCurveWidget::Series(effBenchCombo_->currentText(), QColor(0x81, 0xc7, 0x84), pts, true));
    curveWidget_->setSeries(series);
    return res;
}

// ---------------------------------------------------------------------------
// Subcommand 3: intelvf (Gated Live Sampling + Offline Simulation)
// ---------------------------------------------------------------------------

core::R84IntelVfPlotResult R9D12DbQueryPanel::runIntelVf(bool avxOverride, bool useAvxOverride) {
    const bool avx = useAvxOverride ? avxOverride : vfAvxCheck_->isChecked();
    core::R84IntelVfConfig cfg;
    cfg.isAdl = vfIsAdlCheck_->isChecked();
    cfg.brandString = vfBrandEdit_->text().toStdString();
    cfg.vrmType = vfVrmTypeSpin_->value();
    cfg.vrmDirectLevel = vfVrmLevelSpin_->value();
    cfg.acLlMohm = vfAcLlSpin_->value();
    cfg.dcLlMohm = vfDcLlSpin_->value();

    const bool live = isLiveHardwareMode();
    if (live) {
        if (!ctx_.transports.lowLevel) {
            core::R84IntelVfPlotResult err;
            err.status.error = -ENODEV;
            err.status.detail = "Live Intel VF requires a bound R8LowLevelBus";
            setStatus(QString::fromStdString(err.status.detail), true);
            return err;
        }
        const QString details = QStringLiteral(
            "Intel VF live sampling temporarily modifies MSR 0x1AD, MSR 0x650, EC RAM, "
            "and OC Mailbox MSR 0x150 domains 0/5/2/0x18 (restored via RAII guard).\n\n"
            "Proceed with live hardware sampling?");
        if (!confirmLiveHardwareAction(QStringLiteral("Confirm Live Intel VF Sampling"), details)) {
            core::R84IntelVfPlotResult cancelled;
            cancelled.status.error = -ECANCELED;
            cancelled.status.detail = "Live Intel VF sampling cancelled by user";
            setStatus(QString::fromStdString(cancelled.status.detail), false);
            return cancelled;
        }
        std::string cpuVendor;
        const int intelRc = core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor);
        if (intelRc != 0) {
            core::R84IntelVfPlotResult err;
            err.avx = avx;
            err.status.error = intelRc;
            err.status.detail = "Intel-only live Intel VF refused on non-Intel host (" +
                                (cpuVendor.empty() ? std::string("unknown") : cpuVendor) + ")";
            const QString msg = QString::fromStdString(err.status.detail);
            logView_->setPlainText(msg);
            setStatus(msg, true);
            return err;
        }
    }

    D12OfflineMockBus offlineBus;
    D12OfflineMockEc offlineEc;
    core::R8LowLevelBus &busRef = live ? *ctx_.transports.lowLevel : static_cast<core::R8LowLevelBus &>(offlineBus);
    core::R8EcTransport *ecPtr = live ? ctx_.transports.ec.get() : static_cast<core::R8EcTransport *>(&offlineEc);

    D12SampleSourceAdapter defaultSampler(
        vfSimVidSpin_->value(),
        vfSimCurrentSpin_->value(),
        loadedDatasetVids_,
        loadedDatasetCurrents_,
        live ? ctx_.transports.lowLevel.get() : nullptr,
        ctx_.initialCpu);
    core::R8SampleSource &samplerRef = customSampler_
                                           ? *customSampler_
                                           : static_cast<core::R8SampleSource &>(defaultSampler);

    core::R84IntelVfController ctl(busRef, ecPtr, samplerRef, cfg, currentPolicy());
    const core::R84IntelVfPlotResult res = ctl.plotCurve(avx);
    recordDialogNotice(res.status);

    setTableHeaders(QStringList() << QStringLiteral("Freq (MHz)")
                                  << QStringLiteral("VID (mV)")
                                  << QStringLiteral("Die Sense (mV)")
                                  << QStringLiteral("Mode / Diagnostics"));

    if (res.status.error != 0) {
        const QString errMsg = QStringLiteral("Intel VF error (%1): %2")
                                   .arg(res.status.error)
                                   .arg(QString::fromStdString(res.status.detail));
        logView_->setPlainText(errMsg);
        setStatus(errMsg, true);
        return res;
    }

    QVector<QPointF> vidPts;
    QVector<QPointF> diePts;
    for (std::size_t i = 0; i < res.curve.size(); ++i) {
        const core::R84IntelVfPoint &pt = res.curve[i];
        vidPts.push_back(QPointF(static_cast<double>(pt.freqMhz), static_cast<double>(pt.vidMv)));
        diePts.push_back(QPointF(static_cast<double>(pt.freqMhz), static_cast<double>(pt.dieSenseMv)));
        appendTableRow(QStringList() << QString::number(pt.freqMhz)
                                     << QString::number(pt.vidMv)
                                     << QString::number(pt.dieSenseMv)
                                     << (i == 0u
                                             ? QStringLiteral("Dom5=%1 Intact=%2")
                                                   .arg(formatHexUint32(res.pass2.restoredDomain5Cmd))
                                                   .arg(res.pass2.domain5RestoredIntact ? QStringLiteral("true")
                                                                                        : QStringLiteral("false"))
                                             : (avx ? QStringLiteral("AVX") : QStringLiteral("Non-AVX"))));
    }

    curveWidget_->setTitle(avx ? QStringLiteral("Intel VF Curve (AVX, 4000..5500 MHz)")
                               : QStringLiteral("Intel VF Curve (Non-AVX, 4000..5500 MHz)"));
    curveWidget_->setAxisLabels(QStringLiteral("Frequency (MHz)"), QStringLiteral("Voltage (mV)"));
    curveWidget_->setAutoBounds(true);
    QVector<R9SimpleCurveWidget::Series> series;
    series.push_back(R9SimpleCurveWidget::Series(QStringLiteral("VID (mV)"), QColor(0x4f, 0xc3, 0xf7), vidPts, true));
    series.push_back(R9SimpleCurveWidget::Series(QStringLiteral("Die Sense (mV)"), QColor(0xe5, 0x73, 0x73), diePts, true));
    curveWidget_->setSeries(series);

    const QString fullLog =
        QString::fromStdString(res.logText) +
        QStringLiteral("\nDomain5 Restore Cmd: %1 (intact=%2)\nADL B1 Guard: %3 | S08-B5 Uninit Witness: %4 | Delay: %5 us")
            .arg(formatHexUint32(res.pass2.restoredDomain5Cmd))
            .arg(res.pass2.domain5RestoredIntact ? QStringLiteral("true") : QStringLiteral("false"))
            .arg(res.pass1.scaler390AdlGuarded ? QStringLiteral("true") : QStringLiteral("false"))
            .arg(res.legacyUninitStackAccWitnessed ? QStringLiteral("true") : QStringLiteral("false"))
            .arg(static_cast<qulonglong>(res.totalVirtualDelayUs));
    logView_->setPlainText(fullLog);
    setStatus(QStringLiteral("Intel VF %1 complete (%2 pts, Dom5=%3, %4)")
                  .arg(avx ? QStringLiteral("AVX") : QStringLiteral("Non-AVX"))
                  .arg(static_cast<int>(res.curve.size()))
                  .arg(formatHexUint32(res.pass2.restoredDomain5Cmd))
                  .arg(live ? QStringLiteral("LIVE") : QStringLiteral("OFFLINE")),
              false);
    return res;
}

int R9D12DbQueryPanel::runIntelVfCompare() {
    core::R84IntelVfConfig cfg;
    cfg.isAdl = vfIsAdlCheck_->isChecked();
    cfg.brandString = vfBrandEdit_->text().toStdString();
    cfg.vrmType = vfVrmTypeSpin_->value();
    cfg.vrmDirectLevel = vfVrmLevelSpin_->value();
    cfg.acLlMohm = vfAcLlSpin_->value();
    cfg.dcLlMohm = vfDcLlSpin_->value();

    const bool live = isLiveHardwareMode();
    if (live) {
        if (!ctx_.transports.lowLevel) {
            setStatus(QStringLiteral("Live Intel VF compare requires a bound R8LowLevelBus"), true);
            return -ENODEV;
        }
        const QString details = QStringLiteral(
            "Intel VF Non-AVX + AVX compare performs one live hardware sampling sweep "
            "(MSR 0x1AD/0x650/0x150 + EC RAM, restored via RAII guard).\n\nProceed?");
        if (!confirmLiveHardwareAction(QStringLiteral("Confirm Live Intel VF Compare"), details)) {
            setStatus(QStringLiteral("Live Intel VF compare cancelled by user"), false);
            return -ECANCELED;
        }
        std::string cpuVendor;
        const int intelRc = core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor);
        if (intelRc != 0) {
            const QString msg = QStringLiteral("Intel-only live Intel VF compare refused on non-Intel host (%1)")
                                    .arg(QString::fromStdString(cpuVendor.empty() ? std::string("unknown") : cpuVendor));
            logView_->setPlainText(msg);
            setStatus(msg, true);
            return intelRc;
        }
    }

    D12OfflineMockBus offlineBus;
    D12OfflineMockEc offlineEc;
    core::R8LowLevelBus &busRef = live ? *ctx_.transports.lowLevel : static_cast<core::R8LowLevelBus &>(offlineBus);
    core::R8EcTransport *ecPtr = live ? ctx_.transports.ec.get() : static_cast<core::R8EcTransport *>(&offlineEc);

    D12SampleSourceAdapter defaultSampler(
        vfSimVidSpin_->value(),
        vfSimCurrentSpin_->value(),
        loadedDatasetVids_,
        loadedDatasetCurrents_,
        live ? ctx_.transports.lowLevel.get() : nullptr,
        ctx_.initialCpu);
    core::R8SampleSource &samplerRef = customSampler_
                                           ? *customSampler_
                                           : static_cast<core::R8SampleSource &>(defaultSampler);

    core::R84IntelVfController ctl(busRef, ecPtr, samplerRef, cfg, currentPolicy());
    const core::R84IntelVfPlotResult nonAvx = ctl.plotCurve(false);
    if (nonAvx.status.error != 0) {
        setStatus(QStringLiteral("Intel VF compare Non-AVX failed (%1)").arg(nonAvx.status.error), true);
        return nonAvx.status.error;
    }
    const core::R84IntelVfPlotResult avx = ctl.plotCurve(true);
    if (avx.status.error != 0) {
        setStatus(QStringLiteral("Intel VF compare AVX failed (%1)").arg(avx.status.error), true);
        return avx.status.error;
    }

    setTableHeaders(QStringList() << QStringLiteral("Freq (MHz)")
                                  << QStringLiteral("Non-AVX VID (mV)")
                                  << QStringLiteral("AVX VID (mV)")
                                  << QStringLiteral("Delta (mV)"));
    QVector<QPointF> nonAvxPts;
    QVector<QPointF> avxPts;
    for (std::size_t i = 0; i < nonAvx.curve.size(); ++i) {
        const int f = nonAvx.curve[i].freqMhz;
        const int v0 = nonAvx.curve[i].vidMv;
        const int v1 = (i < avx.curve.size()) ? avx.curve[i].vidMv : v0;
        nonAvxPts.push_back(QPointF(static_cast<double>(f), static_cast<double>(v0)));
        avxPts.push_back(QPointF(static_cast<double>(f), static_cast<double>(v1)));
        appendTableRow(QStringList() << QString::number(f)
                                     << QString::number(v0)
                                     << QString::number(v1)
                                     << QString::number(v1 - v0));
    }
    curveWidget_->setTitle(QStringLiteral("Intel VF Compare: Non-AVX vs AVX (4000..5500 MHz)"));
    curveWidget_->setAxisLabels(QStringLiteral("Frequency (MHz)"), QStringLiteral("VID (mV)"));
    curveWidget_->setAutoBounds(true);
    QVector<R9SimpleCurveWidget::Series> series;
    series.push_back(R9SimpleCurveWidget::Series(QStringLiteral("Non-AVX VID"), QColor(0x4f, 0xc3, 0xf7), nonAvxPts, true));
    series.push_back(R9SimpleCurveWidget::Series(QStringLiteral("AVX VID (+20mV)"), QColor(0xff, 0x8a, 0x65), avxPts, true));
    curveWidget_->setSeries(series);
    logView_->setPlainText(QString::fromStdString(nonAvx.logText) + QStringLiteral("\n---\n") +
                           QString::fromStdString(avx.logText));
    setStatus(QStringLiteral("Intel VF Non-AVX vs AVX comparison plotted (16 pts each)"), false);
    return 0;
}

// ---------------------------------------------------------------------------
// Subcommand 4: hedt-query
// ---------------------------------------------------------------------------

core::R84HedtOutputsResult R9D12DbQueryPanel::runHedtOutputs() {
    const core::R84HedtQueryInputs in = readHedtInputs();
    const std::string mobo = hedtMoboEdit_->text().toStdString();
    core::R84HedtQueryController ctl(*activeCsvSource_, nullptr, currentPolicy());
    const core::R84HedtOutputsResult res = ctl.getOutputs(in, mobo);
    recordDialogNotice(res.status);

    setTableHeaders(QStringList() << QStringLiteral("HEDT Metric")
                                  << QStringLiteral("Value")
                                  << QStringLiteral("CSV / Class")
                                  << QStringLiteral("Notes"));

    if (res.status.error != 0) {
        const QString errMsg = QStringLiteral("HEDT getOutputs error (%1): %2 (CSV=%3)")
                                   .arg(res.status.error)
                                   .arg(QString::fromStdString(res.status.detail))
                                   .arg(QString::fromStdString(res.coolerCsvRequested));
        appendTableRow(QStringList() << QStringLiteral("error")
                                     << QString::number(res.status.error)
                                     << QString::fromStdString(res.coolerCsvRequested)
                                     << (res.legacyMissingHedtEqPrefixWitnessed
                                             ? QStringLiteral("S08-B6 missing HEDT_EQ/ prefix witnessed")
                                             : QString::fromStdString(res.status.detail)));
        logView_->setPlainText(errMsg);
        setStatus(errMsg, true);
        return res;
    }

    appendTableRow(QStringList() << QStringLiteral("Max Non-AVX Freq")
                                 << QString::number(res.maxNonAvxMhz) + QStringLiteral(" MHz")
                                 << QString::fromStdString(res.coolerCsvRequested)
                                 << QStringLiteral("CoolerClass=%1").arg(res.coolerBoardClass));
    appendTableRow(QStringList() << QStringLiteral("Max AVX Freq")
                                 << QString::number(res.maxAvxMhz) + QStringLiteral(" MHz")
                                 << QStringLiteral("HEDT_EQ/AVX.csv")
                                 << QStringLiteral("Scaler=%1").arg(hedtScalerCombo_->currentText()));
    appendTableRow(QStringList() << QStringLiteral("Target Voltage")
                                 << QString::number(res.targetVoltageMv) + QStringLiteral(" mV")
                                 << QStringLiteral("HEDT_EQ/V.csv")
                                 << QStringLiteral("Target=%1 MHz").arg(in.targetFreqMhz));

    logView_->setPlainText(QString::fromStdString(res.formattedOutput));
    setStatus(QStringLiteral("HEDT Outputs: Non-AVX %1 MHz, AVX %2 MHz, Target %3 mV")
                  .arg(res.maxNonAvxMhz)
                  .arg(res.maxAvxMhz)
                  .arg(res.targetVoltageMv),
              false);
    return res;
}

core::R84HedtVfCurveResult R9D12DbQueryPanel::runHedtCheckVfs() {
    const core::R84HedtQueryInputs in = readHedtInputs();
    const std::string mobo = hedtMoboEdit_->text().toStdString();
    core::R84HedtQueryController ctl(*activeCsvSource_, nullptr, currentPolicy());
    const core::R84HedtVfCurveResult res = ctl.checkVfs(in, mobo);
    recordDialogNotice(res.status);

    setTableHeaders(QStringList() << QStringLiteral("Freq (MHz)")
                                  << QStringLiteral("Voltage (mV)")
                                  << QStringLiteral("Cooler Score")
                                  << QStringLiteral("Cooler CSV"));

    if (res.status.error != 0) {
        const QString errMsg = QStringLiteral("HEDT checkVfs error (%1): %2")
                                   .arg(res.status.error)
                                   .arg(QString::fromStdString(res.status.detail));
        logView_->setPlainText(errMsg);
        setStatus(errMsg, true);
        return res;
    }

    QVector<QPointF> pts;
    for (std::size_t i = 0; i < res.vfPoints.size(); ++i) {
        const int f = res.vfPoints[i].first;
        const int mv = res.vfPoints[i].second;
        pts.push_back(QPointF(static_cast<double>(f), static_cast<double>(mv)));
        appendTableRow(QStringList() << QString::number(f)
                                     << QString::number(mv)
                                     << QString::number(res.coolerScore)
                                     << QString::fromStdString(res.coolerCsvRequested));
    }

    curveWidget_->setTitle(QStringLiteral("HEDT V/F Curve (4000..5400 MHz)"));
    curveWidget_->setAxisLabels(QStringLiteral("Frequency (MHz)"), QStringLiteral("Voltage (mV)"));
    curveWidget_->setAutoBounds(true);
    QVector<R9SimpleCurveWidget::Series> series;
    series.push_back(R9SimpleCurveWidget::Series(QStringLiteral("HEDT V/F (mV)"), QColor(0xba, 0x68, 0xc8), pts, true));
    curveWidget_->setSeries(series);

    logView_->setPlainText(QString::fromStdString(res.formattedOutput));
    setStatus(QStringLiteral("HEDT 15-point V/F sweep complete (%1)").arg(QString::fromStdString(res.coolerCsvRequested)), false);
    return res;
}

core::R84HedtX2999Result R9D12DbQueryPanel::runHedtX2999(core::R84HedtX2999Mode mode) {
    const core::R84HedtQueryInputs in = readHedtInputs();
    core::R84HedtX2999Context xctx = readHedtContext(in);

    if (mode == core::R84HedtX2999Mode::CheckBios && isLiveHardwareMode()) {
        if (!ctx_.transports.ec) {
            core::R84HedtX2999Result err;
            err.mode = mode;
            err.status.error = -ENODEV;
            err.status.detail = "HEDT X2999 Mode 2 live BIOS check requires a bound R8EcTransport";
            setStatus(QString::fromStdString(err.status.detail), true);
            logView_->setPlainText(QString::fromStdString(err.status.detail));
            return err;
        }
        std::string cpuVendor;
        const int intelRc = core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor);
        if (intelRc != 0) {
            core::R84HedtX2999Result err;
            err.mode = mode;
            err.status.error = intelRc;
            err.status.detail = "Intel-only live HEDT BIOS check refused on non-Intel host (" +
                                (cpuVendor.empty() ? std::string("unknown") : cpuVendor) + ")";
            const QString msg = QString::fromStdString(err.status.detail);
            setStatus(msg, true);
            logView_->setPlainText(msg);
            return err;
        }
        std::uint8_t liveEc45 = 0u;
        // Real ELF _Z11get_ecram45v reads EC Bank 1, offset 0x45.
        const int ecRc = ctx_.transports.ec->readEcRamByte(1u, 0x45u, liveEc45);
        if (ecRc != 0) {
            core::R84HedtX2999Result err;
            err.mode = mode;
            err.status.error = ecRc;
            err.status.detail = "Failed to read live EC RAM bank 1 offset 0x45";
            const QString msg = QStringLiteral("HEDT CheckBios live EC read failed (bank 1, 0x45): rc=%1")
                                    .arg(ecRc);
            setStatus(msg, true);
            logView_->setPlainText(msg);
            return err;
        }
        xctx.ecRam45Actual = liveEc45;
        hedtEcRam45Edit_->setText(formatHexUint8(liveEc45));
    }

    bool armed = false;
    core::R8LowLevelBus *busPtr = nullptr;
    D12OfflineMockBus offlineBus;

    if (mode == core::R84HedtX2999Mode::ReadAndSet) {
        const bool userArmed = hedtArmWriteCheck_->isChecked();
        if (!userArmed) {
            // Invoke controller with armed=false so the core safety guard records -EPERM.
            core::R84HedtQueryController ctl(*activeCsvSource_, nullptr, currentPolicy());
            const core::R84HedtX2999Result blocked = ctl.runX2999(mode, in, xctx, false);
            setStatus(QStringLiteral("HEDT X2999 Mode 1 blocked: check 'Arm X2999 Mode 1 HW Write' first"), true);
            logView_->setPlainText(QString::fromStdString(blocked.status.detail));
            return blocked;
        }
        const bool live = isLiveHardwareMode();
        if (live && !ctx_.transports.lowLevel) {
            core::R84HedtX2999Result err;
            err.mode = mode;
            err.status.error = -ENODEV;
            err.status.detail = "HEDT X2999 Mode 1 Live Apply requires a bound R8LowLevelBus";
            setStatus(QString::fromStdString(err.status.detail), true);
            return err;
        }
        const QString details = QStringLiteral(
            "HEDT X2999 Mode 1 will write AI-optimized tiered 2c/4c/8c/allcore turbo ratios to "
            "MSR 0x1AD and AVX2 offset to OC Mailbox MSR 0x150 (%1).\n\nProceed?")
                                    .arg(live ? QStringLiteral("LIVE HARDWARE") : QStringLiteral("OFFLINE MOCK BUS"));
        if (!confirmLiveHardwareAction(QStringLiteral("Confirm HEDT X2999 Hardware Write"), details)) {
            core::R84HedtX2999Result cancelled;
            cancelled.mode = mode;
            cancelled.writeBlockedBySafeGuard = true;
            cancelled.status.error = -ECANCELED;
            cancelled.status.detail = "HEDT X2999 Mode 1 write cancelled by user";
            setStatus(QString::fromStdString(cancelled.status.detail), false);
            return cancelled;
        }
        if (live) {
            std::string cpuVendor;
            const int intelRc = core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor);
            if (intelRc != 0) {
                core::R84HedtX2999Result err;
                err.mode = mode;
                err.status.error = intelRc;
                err.status.detail = "Intel-only live HEDT X2999 apply refused on non-Intel host (" +
                                    (cpuVendor.empty() ? std::string("unknown") : cpuVendor) + ")";
                const QString msg = QString::fromStdString(err.status.detail);
                setStatus(msg, true);
                logView_->setPlainText(msg);
                return err;
            }
        }
        armed = true;
        busPtr = live ? ctx_.transports.lowLevel.get() : static_cast<core::R8LowLevelBus *>(&offlineBus);
    }

    core::R84HedtQueryController ctl(*activeCsvSource_, busPtr, currentPolicy());
    const core::R84HedtX2999Result res = ctl.runX2999(mode, in, xctx, armed);
    recordDialogNotice(res.status);

    setTableHeaders(QStringList() << QStringLiteral("X2999 Field")
                                  << QStringLiteral("Value")
                                  << QStringLiteral("Mode")
                                  << QStringLiteral("Detail"));

    const QString modeStr =
        (mode == core::R84HedtX2999Mode::Predict)
            ? QStringLiteral("Mode 0: Predict")
            : ((mode == core::R84HedtX2999Mode::ReadAndSet) ? QStringLiteral("Mode 1: ReadAndSet")
                                                            : QStringLiteral("Mode 2: CheckBios"));

    appendTableRow(QStringList() << QStringLiteral("SP / Cooler")
                                 << QStringLiteral("SP=%1, Cooler=%2").arg(res.spScore).arg(res.coolerScore)
                                 << modeStr
                                 << QString::fromStdString(res.status.detail));
    appendTableRow(QStringList() << QStringLiteral("Predicted All-Core / AVX")
                                 << QStringLiteral("%1 / %2 MHz (AVX off=%3)")
                                        .arg(res.predictedAllCoreMhz)
                                        .arg(res.predictedAvxMhz)
                                        .arg(res.predictedAvxOffset)
                                 << modeStr
                                 << QStringLiteral("HW Writes=%1").arg(res.hwWritesPerformed));

    if (mode == core::R84HedtX2999Mode::Predict) {
        if (activeCsvSource_.get() == builtInCsvSource_.get() &&
            builtInCsvSource_->writtenFiles.count("vid.csv") > 0u) {
            lastGeneratedVidCsv_ = QString::fromStdString(builtInCsvSource_->writtenFiles["vid.csv"]);
        }
        appendTableRow(QStringList() << QStringLiteral("vid.csv")
                                     << (res.vidCsvWritten ? QStringLiteral("Generated") : QStringLiteral("Not written"))
                                     << modeStr
                                     << lastGeneratedVidCsv_);
        logView_->setPlainText(QString::fromStdString(res.outputDisplay));
    } else if (mode == core::R84HedtX2999Mode::ReadAndSet) {
        appendTableRow(QStringList() << QStringLiteral("MSR Writes")
                                     << QStringLiteral("0x1AD=%1, 0x1AE=%2")
                                            .arg(res.wroteMsr1Ad ? QStringLiteral("yes") : QStringLiteral("no"))
                                            .arg(res.wroteMsr1Ae ? QStringLiteral("yes") : QStringLiteral("no"))
                                     << modeStr
                                     << (res.writeBlockedBySafeGuard ? QStringLiteral("Blocked")
                                                                     : QStringLiteral("Applied")));
        logView_->setPlainText(QString::fromStdString(res.outputDisplay.empty() ? res.status.detail : res.outputDisplay));
    } else {
        appendTableRow(QStringList() << QStringLiteral("BIOS ECRAM 45")
                                     << (res.biosEcRam45Match ? QStringLiteral("MATCH") : QStringLiteral("MISMATCH"))
                                     << modeStr
                                     << QStringLiteral("Expected=%1, Actual=%2")
                                            .arg(formatHexUint8(core::r84HedtExpectedBiosRecog(xctx.cpuBrand, xctx.logicalCpus)))
                                            .arg(formatHexUint8(xctx.ecRam45Actual)));
        logView_->setPlainText(QString::fromStdString(res.biosAuditDisplay));
    }

    setStatus(QString::fromStdString(res.status.detail), res.status.error != 0);
    return res;
}

void R9D12DbQueryPanel::clearHedtDisplays() {
    std::string outDisp = logView_->toPlainText().toStdString();
    std::string biosDisp;
    core::R84HedtQueryController ctl(*activeCsvSource_, nullptr, currentPolicy());
    ctl.clearDisplays(outDisp, biosDisp);
    logView_->setPlainText(QString::fromStdString(outDisp));
    resultsTable_->setRowCount(0);
    curveWidget_->clearSeries();
    setStatus(QStringLiteral("HEDT displays cleared"), false);
}

// ---------------------------------------------------------------------------
// Subcommand 5: intel-client
// ---------------------------------------------------------------------------

core::R84IntelClientGetResult R9D12DbQueryPanel::runIntelClientGet() {
    const core::R84IntelClientConfig cfg = readIntelClientConfig();
    const bool live = isLiveHardwareMode();

    if (live && !cfg.isAmd) {
        if (!ctx_.transports.lowLevel) {
            core::R84IntelClientGetResult err;
            err.status.error = -ENODEV;
            err.status.detail = "Live Intel Client sampling requires a bound R8LowLevelBus";
            setStatus(QString::fromStdString(err.status.detail), true);
            return err;
        }
        const QString details = QStringLiteral(
            "Intel Client live Get temporarily locks MSR 0x1AD to fused base ratio during "
            "VID sampling and restores it via RAII guard.\n\nProceed with live hardware sampling?");
        if (!confirmLiveHardwareAction(QStringLiteral("Confirm Live Intel Client Sampling"), details)) {
            core::R84IntelClientGetResult cancelled;
            cancelled.status.error = -ECANCELED;
            cancelled.status.detail = "Live Intel Client sampling cancelled by user";
            setStatus(QString::fromStdString(cancelled.status.detail), false);
            return cancelled;
        }
        std::string cpuVendor;
        const int intelRc = core::r9RequireIntelLiveHost(ctx_.transports, &cpuVendor);
        if (intelRc != 0) {
            core::R84IntelClientGetResult err;
            err.amdRejected = true;
            err.status.error = intelRc;
            err.status.showsDialog = true;
            err.status.dialogTitle = "Error";
            err.status.dialogText = "Not Supported!";
            err.status.detail = "Intel-only live Intel Client refused on non-Intel host (" +
                                (cpuVendor.empty() ? std::string("unknown") : cpuVendor) + ")";
            recordDialogNotice(err.status);
            const QString msg = QString::fromStdString(err.status.detail);
            logView_->setPlainText(msg);
            setStatus(msg, true);
            return err;
        }
    }

    // Destroy old controller BEFORE replacing owned bus/sampler to keep references valid.
    clientController_.reset();
    clientCachedSampler_.reset();
    clientCachedBus_.reset();

    core::R8LowLevelBus *busPtr = nullptr;
    if (live && ctx_.transports.lowLevel) {
        busPtr = ctx_.transports.lowLevel.get();
    } else {
        clientCachedBus_.reset(new D12OfflineMockBus());
        busPtr = clientCachedBus_.get();
    }

    core::R8SampleSource *samplerPtr = nullptr;
    if (customSampler_) {
        samplerPtr = customSampler_.get();
    } else {
        clientCachedSampler_.reset(new D12SampleSourceAdapter(
            clientSimVidSpin_->value(),
            80,
            loadedDatasetVids_,
            loadedDatasetCurrents_,
            (live && ctx_.transports.lowLevel) ? ctx_.transports.lowLevel.get() : nullptr,
            ctx_.initialCpu));
        samplerPtr = clientCachedSampler_.get();
    }

    clientController_.reset(
        new core::R84IntelClientController(*busPtr, *samplerPtr, cfg, currentPolicy()));
    const core::R84IntelClientGetResult res = clientController_->runGet();
    recordDialogNotice(res.status);

    setTableHeaders(QStringList() << QStringLiteral("Intel Client Metric")
                                  << QStringLiteral("Value")
                                  << QStringLiteral("Mean / Samples")
                                  << QStringLiteral("Notes"));

    if (res.status.error != 0) {
        const QString errMsg = QStringLiteral("Intel Client Get error (%1): %2")
                                   .arg(res.status.error)
                                   .arg(QString::fromStdString(res.status.detail));
        appendTableRow(QStringList() << QStringLiteral("error")
                                     << QString::number(res.status.error)
                                     << (res.amdRejected ? QStringLiteral("AMD Rejected")
                                                         : QStringLiteral("Guarded"))
                                     << (res.status.showsDialog
                                             ? QString::fromStdString(res.status.dialogText)
                                             : QString::fromStdString(res.status.detail)));
        logView_->setPlainText(errMsg);
        setStatus(errMsg, true);
        return res;
    }

    appendTableRow(QStringList() << QStringLiteral("3c / 5c / 8c Freq")
                                 << QStringLiteral("%1 / %2 / %3 MHz")
                                        .arg(res.freq3CoreMhz)
                                        .arg(res.freq5CoreMhz)
                                        .arg(res.freq8CoreMhz)
                                 << QStringLiteral("Samples=%1").arg(static_cast<int>(clientController_->vidSamples().size()))
                                 << QStringLiteral("ACLO=%1").arg(res.aclo));
    appendTableRow(QStringList() << QStringLiteral("Max Non-AVX / AVX / Cache")
                                 << QStringLiteral("%1 / %2 / %3 MHz")
                                        .arg(res.maxNonAvxMhz)
                                        .arg(res.maxAvxMhz)
                                        .arg(res.maxCacheMhz)
                                 << QStringLiteral("NonAVX=%1 mV, AVX=%2 mV")
                                        .arg(QString::number(res.mean.nonAvxMean, 'f', 1))
                                        .arg(QString::number(res.mean.avxMean, 'f', 1))
                                 << (live ? QStringLiteral("LIVE") : QStringLiteral("OFFLINE")));

    logView_->setPlainText(QString::fromStdString(res.formattedSummary));
    setStatus(QStringLiteral("Intel Client Get complete: Non-AVX %1 MHz, AVX %2 MHz, Cache %3 MHz")
                  .arg(res.maxNonAvxMhz)
                  .arg(res.maxAvxMhz)
                  .arg(res.maxCacheMhz),
              false);
    return res;
}

core::R84IntelClientPlotResult R9D12DbQueryPanel::runIntelClientPlot() {
    if (!clientController_) {
        // Instantiate an empty controller to trigger the canonical "Run Get First!" guard.
        clientCachedBus_.reset(new D12OfflineMockBus());
        clientCachedSampler_.reset(new D12SampleSourceAdapter(
            clientSimVidSpin_->value(), 80, loadedDatasetVids_, loadedDatasetCurrents_));
        clientController_.reset(new core::R84IntelClientController(
            *clientCachedBus_, *clientCachedSampler_, readIntelClientConfig(), currentPolicy()));
    }

    const core::R84IntelClientPlotResult res = clientController_->requestPlot();
    recordDialogNotice(res.status);

    if (res.status.error != 0) {
        const QString errMsg = QStringLiteral("Intel Client Plot blocked (%1): %2")
                                   .arg(res.status.error)
                                   .arg(QString::fromStdString(res.status.dialogText.empty()
                                                                   ? res.status.detail
                                                                   : res.status.dialogText));
        logView_->setPlainText(errMsg);
        setStatus(errMsg, true);
        return res;
    }

    const QColor kColors[3] = {
        QColor(0x4f, 0xc3, 0xf7),
        QColor(0xff, 0x8a, 0x65),
        QColor(0x81, 0xc7, 0x84)
    };
    const char *const kFallbackNames[3] = {"Non-AVX", "AVX", "Cache"};

    QVector<R9SimpleCurveWidget::Series> series;
    setTableHeaders(QStringList() << QStringLiteral("Freq (MHz)")
                                  << QStringLiteral("Non-AVX (mV)")
                                  << QStringLiteral("AVX (mV)")
                                  << QStringLiteral("Cache (mV)"));

    for (std::size_t s = 0; s < res.curves.size() && s < 3u; ++s) {
        QVector<QPointF> pts;
        for (std::size_t i = 0; i < res.curves[s].size(); ++i) {
            pts.push_back(QPointF(static_cast<double>(res.curves[s][i].first),
                                  static_cast<double>(res.curves[s][i].second)));
        }
        const QString name = (3u + s < res.labels.size())
                                 ? QString::fromStdString(res.labels[3u + s])
                                 : QString::fromLatin1(kFallbackNames[s]);
        series.push_back(R9SimpleCurveWidget::Series(name, kColors[s], pts, true));
    }

    if (res.curves.size() == 3u) {
        const std::size_t count = res.curves[0].size();
        for (std::size_t i = 0; i < count; ++i) {
            const int f = res.curves[0][i].first;
            const int v0 = res.curves[0][i].second;
            const int v1 = (i < res.curves[1].size()) ? res.curves[1][i].second : 0;
            const int v2 = (i < res.curves[2].size()) ? res.curves[2][i].second : 0;
            appendTableRow(QStringList() << QString::number(f)
                                         << QString::number(v0)
                                         << QString::number(v1)
                                         << QString::number(v2));
        }
    }

    curveWidget_->setTitle(res.labels.empty() ? QStringLiteral("Predicted VMin")
                                              : QString::fromStdString(res.labels[0]));
    curveWidget_->setAxisLabels(
        res.labels.size() > 1u ? QString::fromStdString(res.labels[1]) : QStringLiteral("Frequency"),
        res.labels.size() > 2u ? QString::fromStdString(res.labels[2]) : QStringLiteral("Voltage"));
    curveWidget_->setFixedBounds(res.axisBounds[0][0], res.axisBounds[0][1],
                                 res.axisBounds[0][2], res.axisBounds[0][3]);
    curveWidget_->setSeries(series);
    setStatus(QStringLiteral("Intel Client 3-curve plot rendered (Non-AVX / AVX / Cache)"), false);
    return res;
}

void R9D12DbQueryPanel::resetIntelClientSession() {
    clientController_.reset();
    clientCachedSampler_.reset();
    clientCachedBus_.reset();
    setStatus(QStringLiteral("Intel Client session reset (Run Get before Plot)"), false);
}

// ---------------------------------------------------------------------------
// Local CSV / JSON Dataset Loader & Exporters
// ---------------------------------------------------------------------------

bool R9D12DbQueryPanel::loadDatasetFile(const QString &filePath) {
    QString content;
    QString err;
    if (!r9ReadBoundedUtf8File(filePath, content, 4u * 1024u * 1024u, &err)) {
        setStatus(QStringLiteral("Failed to read dataset: %1").arg(err), true);
        return false;
    }
    const QString trimmed = content.trimmed();
    if (trimmed.startsWith(QLatin1Char('{')) || trimmed.startsWith(QLatin1Char('['))) {
        return loadDatasetJsonText(content, filePath);
    }
    return loadDatasetCsvText(content, filePath);
}

bool R9D12DbQueryPanel::loadDatasetJsonText(const QString &jsonText, const QString &sourceLabel) {
    QJsonParseError parseErr;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonText.toUtf8(), &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        setStatus(QStringLiteral("Invalid JSON dataset: %1").arg(parseErr.errorString()), true);
        return false;
    }
    const QJsonObject obj = doc.object();

    if (obj.contains(QStringLiteral("policy"))) {
        const QString p = obj.value(QStringLiteral("policy")).toString().trimmed().toLower();
        policyCombo_->setCurrentIndex(p == QStringLiteral("replay") ? 1 : 0);
    }

    // Optional sample vectors for offline intelvf / intel-client / hedt-query runs.
    if (obj.contains(QStringLiteral("vid_samples")) && obj.value(QStringLiteral("vid_samples")).isArray()) {
        loadedDatasetVids_.clear();
        const QJsonArray arr = obj.value(QStringLiteral("vid_samples")).toArray();
        for (int i = 0; i < arr.size(); ++i) {
            if (arr.at(i).isDouble()) {
                loadedDatasetVids_.push_back(arr.at(i).toInt());
            }
        }
    }
    if (obj.contains(QStringLiteral("current_samples")) && obj.value(QStringLiteral("current_samples")).isArray()) {
        loadedDatasetCurrents_.clear();
        const QJsonArray arr = obj.value(QStringLiteral("current_samples")).toArray();
        for (int i = 0; i < arr.size(); ++i) {
            if (arr.at(i).isDouble()) {
                loadedDatasetCurrents_.push_back(arr.at(i).toInt());
            }
        }
    }

    // Force offline mode during dataset load so file loading NEVER triggers HW writes!
    const bool prevLive = liveModeCheck_->isChecked();
    liveModeCheck_->setChecked(false);
    hedtArmWriteCheck_->setChecked(false);

    const QString tool = obj.value(QStringLiteral("tool")).toString().trimmed().toLower();
    bool handled = false;
    const bool isDieSense = (tool == QStringLiteral("diesense")) ||
                            (tool.isEmpty() && (obj.contains(QStringLiteral("acdc_ll")) ||
                                                obj.contains(QStringLiteral("vrm_ll"))));
    const bool isEffEval = (tool == QStringLiteral("eff-eval")) ||
                           (tool.isEmpty() && obj.contains(QStringLiteral("benchmark")));
    const bool isIntelVf = (tool == QStringLiteral("intelvf")) ||
                           (tool.isEmpty() && (obj.contains(QStringLiteral("ac_ll")) ||
                                               obj.contains(QStringLiteral("dc_ll")) ||
                                               obj.contains(QStringLiteral("avx"))));
    const bool isHedtQuery = (tool == QStringLiteral("hedt-query")) ||
                             (tool.isEmpty() && (obj.contains(QStringLiteral("mobo")) ||
                                                 obj.contains(QStringLiteral("target_freq_mhz"))));
    const bool isIntelClient = (tool == QStringLiteral("intel-client")) ||
                               (tool.isEmpty() && (obj.contains(QStringLiteral("is_amd")) ||
                                                   obj.contains(QStringLiteral("loadline")) ||
                                                   obj.contains(QStringLiteral("vid_samples"))));

    if (isEffEval) {
        subTabs_->setCurrentIndex(1);
        if (obj.contains(QStringLiteral("benchmark"))) {
            int benchIdx = 0;
            if (!parseEffBenchmarkJsonValue(obj.value(QStringLiteral("benchmark")), benchIdx)) {
                liveModeCheck_->setChecked(prevLive);
                setStatus(QStringLiteral("Invalid eff-eval benchmark value in JSON dataset"), true);
                return false;
            }
            effBenchCombo_->setCurrentIndex(benchIdx);
        }
        if (obj.contains(QStringLiteral("vendor"))) {
            int vendorIdx = 0;
            if (!parseEffVendorJsonValue(obj.value(QStringLiteral("vendor")), vendorIdx)) {
                liveModeCheck_->setChecked(prevLive);
                setStatus(QStringLiteral("Invalid eff-eval vendor value in JSON dataset"), true);
                return false;
            }
            effVendorCombo_->setCurrentIndex(vendorIdx);
        }
        if (obj.contains(QStringLiteral("cores"))) {
            effCoresEdit_->setText(QString::number(obj.value(QStringLiteral("cores")).toInt()));
        }
        if (obj.contains(QStringLiteral("freq_mhz"))) {
            const QJsonValue v = obj.value(QStringLiteral("freq_mhz"));
            effFreqEdit_->setText(v.isString() ? v.toString() : QString::number(v.toInt()));
        }
        if (obj.contains(QStringLiteral("score"))) {
            effScoreEdit_->setText(QString::number(obj.value(QStringLiteral("score")).toDouble(), 'g', 8));
        }
        if (obj.contains(QStringLiteral("minutes"))) {
            effMinutesEdit_->setText(QString::number(obj.value(QStringLiteral("minutes")).toDouble(), 'g', 8));
        }
        if (obj.contains(QStringLiteral("seconds"))) {
            effSecondsEdit_->setText(QString::number(obj.value(QStringLiteral("seconds")).toDouble(), 'g', 8));
        }
        runEffEval();
        handled = true;
    } else if (isIntelVf) {
        subTabs_->setCurrentIndex(2);
        if (obj.contains(QStringLiteral("is_adl"))) vfIsAdlCheck_->setChecked(obj.value(QStringLiteral("is_adl")).toBool(true));
        if (obj.contains(QStringLiteral("avx"))) vfAvxCheck_->setChecked(obj.value(QStringLiteral("avx")).toBool(false));
        if (obj.contains(QStringLiteral("ac_ll"))) vfAcLlSpin_->setValue(obj.value(QStringLiteral("ac_ll")).toDouble(0.45));
        if (obj.contains(QStringLiteral("dc_ll"))) vfDcLlSpin_->setValue(obj.value(QStringLiteral("dc_ll")).toDouble(0.99));
        if (obj.contains(QStringLiteral("vrm_level"))) vfVrmLevelSpin_->setValue(obj.value(QStringLiteral("vrm_level")).toInt(4));
        if (obj.contains(QStringLiteral("vid_mv"))) vfSimVidSpin_->setValue(obj.value(QStringLiteral("vid_mv")).toInt(1180));
        if (obj.contains(QStringLiteral("current_a"))) vfSimCurrentSpin_->setValue(obj.value(QStringLiteral("current_a")).toInt(120));
        runIntelVf(false, false);
        handled = true;
    } else if (isHedtQuery) {
        subTabs_->setCurrentIndex(3);
        if (obj.contains(QStringLiteral("mobo"))) hedtMoboEdit_->setText(obj.value(QStringLiteral("mobo")).toString());
        if (obj.contains(QStringLiteral("cpu_brand"))) hedtBrandEdit_->setText(obj.value(QStringLiteral("cpu_brand")).toString());
        if (obj.contains(QStringLiteral("target_freq_mhz"))) hedtTargetSpin_->setValue(obj.value(QStringLiteral("target_freq_mhz")).toInt(4500));
        if (obj.contains(QStringLiteral("cooler_score"))) hedtCoolerSpin_->setValue(obj.value(QStringLiteral("cooler_score")).toInt(163));
        if (obj.contains(QStringLiteral("cores"))) hedtCoresSpin_->setValue(obj.value(QStringLiteral("cores")).toInt(10));
        if (obj.contains(QStringLiteral("ecram45"))) {
            hedtEcRam45Edit_->setText(formatHexUint8(static_cast<std::uint8_t>(obj.value(QStringLiteral("ecram45")).toInt(0x10))));
        }
        const int modeInt = obj.value(QStringLiteral("mode")).toInt(0);
        if (modeInt == 2) {
            runHedtX2999(core::R84HedtX2999Mode::CheckBios);
        } else {
            // Mode 1 stays disarmed on dataset load; run read-only Predict.
            runHedtX2999(core::R84HedtX2999Mode::Predict);
        }
        handled = true;
    } else if (isIntelClient) {
        subTabs_->setCurrentIndex(4);
        if (obj.contains(QStringLiteral("is_amd"))) clientIsAmdCheck_->setChecked(obj.value(QStringLiteral("is_amd")).toBool(false));
        if (obj.contains(QStringLiteral("cooler_score"))) clientCoolerSpin_->setValue(obj.value(QStringLiteral("cooler_score")).toDouble(163.0));
        if (obj.contains(QStringLiteral("loadline"))) clientLoadlineSpin_->setValue(obj.value(QStringLiteral("loadline")).toDouble(4.0));
        if (obj.contains(QStringLiteral("sample_count"))) clientSamplesSpin_->setValue(obj.value(QStringLiteral("sample_count")).toInt(100));
        if (obj.contains(QStringLiteral("vid_mv"))) clientSimVidSpin_->setValue(obj.value(QStringLiteral("vid_mv")).toInt(1210));
        const core::R84IntelClientGetResult g = runIntelClientGet();
        if (g.status.error == 0) {
            runIntelClientPlot();
        }
        handled = true;
    } else if (isDieSense || (tool.isEmpty() && obj.contains(QStringLiteral("freq_mhz")))) {
        subTabs_->setCurrentIndex(0);
        auto setStr = [&](const QString &key, QLineEdit *ed) {
            if (!obj.contains(key)) return;
            const QJsonValue v = obj.value(key);
            ed->setText(v.isString() ? v.toString() : QString::number(v.toDouble(), 'g', 8));
        };
        setStr(QStringLiteral("freq_mhz"), dsFreqEdit_);
        setStr(QStringLiteral("vid_mv"), dsVidEdit_);
        setStr(QStringLiteral("acdc_ll"), dsAcdcEdit_);
        setStr(QStringLiteral("vrm_ll"), dsVrmEdit_);
        setStr(QStringLiteral("cores"), dsCoresEdit_);
        setStr(QStringLiteral("threads_per_core"), dsTpcEdit_);
        setStr(QStringLiteral("cooler_score"), dsCoolerEdit_);
        runDieSensePredict();
        handled = true;
    }

    liveModeCheck_->setChecked(prevLive);
    if (!handled) {
        setStatus(QStringLiteral("JSON dataset recognized no D12 query keys"), true);
        return false;
    }
    if (!sourceLabel.isEmpty()) {
        setStatus(QStringLiteral("Loaded JSON dataset: %1 (%2)").arg(sourceLabel, statusText()), false);
    }
    return true;
}

bool R9D12DbQueryPanel::loadDatasetCsvText(const QString &csvText, const QString &sourceLabel) {
    std::vector<std::vector<double>> mat;
    if (!parseCsvNumericMatrix(csvText, mat)) {
        setStatus(QStringLiteral("Failed to parse numeric CSV dataset"), true);
        return false;
    }

    const std::size_t cols = mat[0].size();
    setTableHeaders(QStringList() << QStringLiteral("Row / Freq")
                                  << QStringLiteral("Col 1 (VID / Y1)")
                                  << QStringLiteral("Col 2 (DieSense / Curr)")
                                  << QStringLiteral("Source"));

    QVector<QPointF> series1;
    QVector<QPointF> series2;
    loadedDatasetVids_.clear();
    loadedDatasetCurrents_.clear();

    for (std::size_t r = 0; r < mat.size(); ++r) {
        if (cols == 1u) {
            const int vid = static_cast<int>(mat[r][0]);
            loadedDatasetVids_.push_back(vid);
            series1.push_back(QPointF(static_cast<double>(r), mat[r][0]));
            appendTableRow(QStringList() << QString::number(static_cast<qulonglong>(r))
                                         << QString::number(mat[r][0], 'g', 6)
                                         << QString()
                                         << sourceLabel);
        } else if (cols == 2u) {
            series1.push_back(QPointF(mat[r][0], mat[r][1]));
            loadedDatasetVids_.push_back(static_cast<int>(mat[r][1]));
            appendTableRow(QStringList() << QString::number(mat[r][0], 'g', 6)
                                         << QString::number(mat[r][1], 'g', 6)
                                         << QString()
                                         << sourceLabel);
        } else {
            series1.push_back(QPointF(mat[r][0], mat[r][1]));
            series2.push_back(QPointF(mat[r][0], mat[r][2]));
            loadedDatasetVids_.push_back(static_cast<int>(mat[r][1]));
            loadedDatasetCurrents_.push_back(static_cast<int>(mat[r][2]));
            appendTableRow(QStringList() << QString::number(mat[r][0], 'g', 6)
                                         << QString::number(mat[r][1], 'g', 6)
                                         << QString::number(mat[r][2], 'g', 6)
                                         << sourceLabel);
        }
    }

    curveWidget_->setTitle(sourceLabel.isEmpty()
                               ? QStringLiteral("Loaded CSV Dataset (%1 rows)").arg(static_cast<int>(mat.size()))
                               : QStringLiteral("CSV Dataset: %1").arg(sourceLabel));
    curveWidget_->setAxisLabels(QStringLiteral("X / Freq / Index"), QStringLiteral("Y / VID / DieSense"));
    curveWidget_->setAutoBounds(true);
    QVector<R9SimpleCurveWidget::Series> allSeries;
    allSeries.push_back(R9SimpleCurveWidget::Series(QStringLiteral("Series 1"), QColor(0x4f, 0xc3, 0xf7), series1, true));
    if (!series2.isEmpty()) {
        allSeries.push_back(R9SimpleCurveWidget::Series(QStringLiteral("Series 2"), QColor(0xff, 0xb7, 0x4d), series2, true));
    }
    curveWidget_->setSeries(allSeries);

    logView_->setPlainText(QStringLiteral("Loaded CSV dataset: %1 rows x %2 columns (%3)")
                               .arg(static_cast<int>(mat.size()))
                               .arg(static_cast<int>(cols))
                               .arg(sourceLabel.isEmpty() ? QStringLiteral("inline") : sourceLabel));
    setStatus(QStringLiteral("Loaded CSV dataset (%1 rows, %2 cols)")
                  .arg(static_cast<int>(mat.size()))
                  .arg(static_cast<int>(cols)),
              false);
    return true;
}

bool R9D12DbQueryPanel::loadHedtCsvDirectory(const QString &dirPath) {
    QDir dir(dirPath);
    if (!dir.exists()) {
        setStatus(QStringLiteral("HEDT_EQ directory does not exist: %1").arg(dirPath), true);
        return false;
    }
    static const char *const kCsvNames[] = {
        "scaler.csv", "SP.csv", "AVX.csv", "percore_freq.csv",
        "allcore_freq.csv", "V.csv", "cooler.csv", "cooler_R7e.csv", "cooler_strix.csv"
    };
    int loadedCount = 0;
    for (std::size_t i = 0; i < sizeof(kCsvNames) / sizeof(kCsvNames[0]); ++i) {
        const QString fileName = QString::fromLatin1(kCsvNames[i]);
        const QString fullPath = dir.filePath(fileName);
        if (!QFile::exists(fullPath)) continue;
        QString text;
        QString err;
        if (!r9ReadBoundedUtf8File(fullPath, text, 4u * 1024u * 1024u, &err)) continue;
        std::vector<std::vector<double>> mat;
        if (parseCsvNumericMatrix(text, mat)) {
            builtInCsvSource_->overrides[std::string("HEDT_EQ/") + kCsvNames[i]] = mat;
            ++loadedCount;
        }
    }
    if (loadedCount == 0) {
        setStatus(QStringLiteral("No valid HEDT_EQ CSV matrices found in %1").arg(dirPath), true);
        return false;
    }
    activeCsvSource_ = builtInCsvSource_;
    setStatus(QStringLiteral("Loaded %1 HEDT_EQ CSV matrices from %2").arg(loadedCount).arg(dirPath), false);
    return true;
}

bool R9D12DbQueryPanel::exportResultsCsv(const QString &filePath) {
    QString err;
    const bool ok = r9SaveTextFileOrPrompt(
        this,
        QStringLiteral("Export D12 DB Query Results (CSV)"),
        QStringLiteral("CSV Files (*.csv)"),
        r9ExportTableToCsv(resultsTable_),
        filePath,
        suppressDialogs_,
        &err);
    setStatus(ok ? QStringLiteral("Exported results CSV")
                 : QStringLiteral("CSV export failed: %1").arg(err),
              !ok);
    return ok;
}

bool R9D12DbQueryPanel::exportResultsJson(const QString &filePath) {
    QString err;
    const bool ok = r9SaveTextFileOrPrompt(
        this,
        QStringLiteral("Export D12 DB Query Results (JSON)"),
        QStringLiteral("JSON Files (*.json)"),
        r9ExportTableToJson(resultsTable_),
        filePath,
        suppressDialogs_,
        &err);
    setStatus(ok ? QStringLiteral("Exported results JSON")
                 : QStringLiteral("JSON export failed: %1").arg(err),
              !ok);
    return ok;
}

// ---------------------------------------------------------------------------
// R9D12DbQueryPanel Slots
// ---------------------------------------------------------------------------

void R9D12DbQueryPanel::onLoadDatasetClicked() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) {
        setStatus(QStringLiteral("Use loadDatasetFile(path) while dialogs are suppressed"), true);
        return;
    }
    const QString path = QFileDialog::getOpenFileName(
        this,
        QStringLiteral("Load Local CSV / JSON Dataset"),
        QString(),
        QStringLiteral("Dataset Files (*.json *.csv);;All Files (*)"));
    if (!path.isEmpty()) {
        loadDatasetFile(path);
    }
}

void R9D12DbQueryPanel::onLoadHedtDirClicked() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) {
        setStatus(QStringLiteral("Use loadHedtCsvDirectory(path) while dialogs are suppressed"), true);
        return;
    }
    const QString dir = QFileDialog::getExistingDirectory(
        this, QStringLiteral("Select HEDT_EQ CSV Directory"));
    if (!dir.isEmpty()) {
        loadHedtCsvDirectory(dir);
    }
}

void R9D12DbQueryPanel::onExportCsvClicked() {
    exportResultsCsv();
}

void R9D12DbQueryPanel::onExportJsonClicked() {
    exportResultsJson();
}

void R9D12DbQueryPanel::onDieSenseRunClicked() {
    runDieSensePredict();
}

void R9D12DbQueryPanel::onDieSenseSweepClicked() {
    runDieSenseSweep();
}

void R9D12DbQueryPanel::onEffBenchmarkChanged(int index) {
    const bool timeBased = core::r84EffIsTimeBased(static_cast<core::R84EffBenchmark>(std::max(0, index)));
    if (effScoreEdit_) effScoreEdit_->setEnabled(!timeBased);
    if (effMinutesEdit_) effMinutesEdit_->setEnabled(timeBased);
    if (effSecondsEdit_) effSecondsEdit_->setEnabled(timeBased);
}

void R9D12DbQueryPanel::onEffRunClicked() {
    runEffEval();
}

void R9D12DbQueryPanel::onIntelVfRunClicked() {
    runIntelVf(false, false);
}

void R9D12DbQueryPanel::onIntelVfCompareClicked() {
    runIntelVfCompare();
}

void R9D12DbQueryPanel::onHedtOutputsClicked() {
    runHedtOutputs();
}

void R9D12DbQueryPanel::onHedtCheckVfsClicked() {
    runHedtCheckVfs();
}

void R9D12DbQueryPanel::onHedtMode0Clicked() {
    runHedtX2999(core::R84HedtX2999Mode::Predict);
}

void R9D12DbQueryPanel::onHedtMode1Clicked() {
    runHedtX2999(core::R84HedtX2999Mode::ReadAndSet);
}

void R9D12DbQueryPanel::onHedtMode2Clicked() {
    runHedtX2999(core::R84HedtX2999Mode::CheckBios);
}

void R9D12DbQueryPanel::onHedtClearClicked() {
    clearHedtDisplays();
}

void R9D12DbQueryPanel::onClientGetClicked() {
    runIntelClientGet();
}

void R9D12DbQueryPanel::onClientPlotClicked() {
    runIntelClientPlot();
}

void R9D12DbQueryPanel::onClientResetClicked() {
    resetIntelClientSession();
}

// ============================================================================
// R9D12BtRemotePanel Private Loopback Transport & Clock
// (ZERO external Bluetooth library / BlueZ dependency!)
// ============================================================================

class R9D12BtRemotePanel::LoopbackBtTransport final : public core::R8BluetoothTransport {
public:
    LoopbackBtTransport() : nextSessionId_(0u) {
        core::R8BtAdapterInfo a;
        a.address = "00:11:22:33:44:01";
        a.name = "loopback-hci0";
        adapters_.push_back(a);
    }

    std::vector<core::R8BtAdapterInfo> listLocalAdapters() override { return adapters_; }
    int setDiscoverable(const std::string &, bool) override { return 0; }
    int startRfcommServer(const std::string &, const core::R8BtSdpRecord &) override { return 0; }
    void stopRfcommServer() override {}
    int startDiscovery(const std::string &, const std::string &) override { return 0; }
    void stopDiscovery() override {}
    int connectClient(const core::R8BtServiceRecord &, std::uint32_t &sessionIdOut) override {
        sessionIdOut = ++nextSessionId_;
        return 0;
    }
    void disconnectClient(std::uint32_t) override {}
    int writeFrame(std::uint32_t, const std::uint8_t *data, std::size_t len) override {
        lastWritten_.clear();
        if (data && len > 0u) {
            lastWritten_.assign(data, data + len);
        }
        return 0;
    }

private:
    std::vector<core::R8BtAdapterInfo> adapters_;
    std::uint32_t nextSessionId_;
    std::vector<std::uint8_t> lastWritten_;
};

class R9D12BtRemotePanel::VirtualSessionClock final : public core::R8Clock {
public:
    VirtualSessionClock() : now_(0u) {}
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        now_ += us;
        return 0;
    }

private:
    std::uint64_t now_;
};

// ============================================================================
// R9D12BtRemotePanel Implementation
// ============================================================================

R9D12BtRemotePanel::R9D12BtRemotePanel(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      suppressDialogs_(ctx.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")),
      btTransport_(ctx.transports.bluetooth),
      loopbackTransport_(std::make_shared<LoopbackBtTransport>()),
      clock_(ctx.transports.clock ? ctx.transports.clock
                                  : std::static_pointer_cast<core::R8Clock>(
                                        std::make_shared<VirtualSessionClock>())),
      session_(),
      usingLoopbackSession_(false),
      lastEncodedFrame_(),
      lastCloseResult_(),
      pollTimer_(new QTimer(this)),
      policyCombo_(nullptr),
      refreshStatusBtn_(nullptr),
      loadJsonBtn_(nullptr),
      exportCsvBtn_(nullptr),
      exportJsonBtn_(nullptr),
      statusBanner_(nullptr),
      subTabs_(nullptr),
      resultsTable_(nullptr),
      logView_(nullptr),
      statusTransportLabel_(nullptr),
      statusAdapterLabel_(nullptr),
      statusStateLabel_(nullptr),
      statusSdpLabel_(nullptr),
      statusSafetyLabel_(nullptr),
      encOpcodeCombo_(nullptr),
      encIsAmdCheck_(nullptr),
      encLogicalCoresSpin_(nullptr),
      encPhysicalCoresSpin_(nullptr),
      encFreqSpin_(nullptr),
      encEffClkSpin_(nullptr),
      encVoltSpin_(nullptr),
      encUseDtsCheck_(nullptr),
      encMsr19cEdit_(nullptr),
      encTccSpin_(nullptr),
      encVrmRailsSpin_(nullptr),
      encRunBtn_(nullptr),
      encCopyToDecBtn_(nullptr),
      encHexView_(nullptr),
      decOpcodeCombo_(nullptr),
      decHexEdit_(nullptr),
      decRunBtn_(nullptr),
      sessAllowLoopbackCheck_(nullptr),
      sessDiscoverableSingleCheck_(nullptr),
      sessRfcommPortSpin_(nullptr),
      sessAdapterCombo_(nullptr),
      sessInitBtn_(nullptr),
      sessSwitchAdapterBtn_(nullptr),
      sessTickBtn_(nullptr),
      sessAutoPollCheck_(nullptr),
      sessPeerNameEdit_(nullptr),
      sessPeerAddrEdit_(nullptr),
      sessDiscoverPeerBtn_(nullptr),
      sessDispatchOpcodeCombo_(nullptr),
      sessDispatchBtn_(nullptr),
      sessOversizedBtn_(nullptr),
      sessSocketErrBtn_(nullptr),
      sessDisconnectBtn_(nullptr),
      sessCloseBtn_(nullptr) {
    setObjectName(QStringLiteral("r9D12BtRemotePanel"));
    setWindowTitle(QStringLiteral("Bluetooth Remote Telemetry Console (D12)"));
    pollTimer_->setInterval(static_cast<int>(core::kR84BtTimerIntervalMs));
    connect(pollTimer_, &QTimer::timeout, this, &R9D12BtRemotePanel::onStepTickClicked);
    buildUi();
    // INVARIANT: ZERO hardware, discovery, server bind, or timer start in constructor!
}

R9D12BtRemotePanel::~R9D12BtRemotePanel() {
    if (pollTimer_) {
        pollTimer_->stop();
    }
    session_.reset();
}

void R9D12BtRemotePanel::setSuppressDialogs(bool suppress) {
    suppressDialogs_ = suppress;
}

void R9D12BtRemotePanel::setBluetoothTransport(std::shared_ptr<core::R8BluetoothTransport> transport) {
    if (pollTimer_) pollTimer_->stop();
    if (sessAutoPollCheck_) sessAutoPollCheck_->setChecked(false);
    session_.reset();
    usingLoopbackSession_ = false;
    btTransport_ = std::move(transport);
    syncSessionSummaryUi();
}

void R9D12BtRemotePanel::setClock(std::shared_ptr<core::R8Clock> clock) {
    if (pollTimer_) pollTimer_->stop();
    if (sessAutoPollCheck_) sessAutoPollCheck_->setChecked(false);
    session_.reset();
    clock_ = clock ? std::move(clock)
                   : std::static_pointer_cast<core::R8Clock>(std::make_shared<VirtualSessionClock>());
}

core::R84S08S09Policy R9D12BtRemotePanel::currentPolicy() const {
    return (policyCombo_ && policyCombo_->currentIndex() == 1)
               ? core::R84S08S09Policy::FaithfulElfReplay
               : core::R84S08S09Policy::SafeHardwareWrite;
}

bool R9D12BtRemotePanel::hasBoundBluetoothTransport() const {
    return static_cast<bool>(btTransport_);
}

bool R9D12BtRemotePanel::isSessionActive() const {
    return static_cast<bool>(session_) && session_->state() != core::R8BtSessionState::Closed;
}

bool R9D12BtRemotePanel::isAutoPollRunning() const {
    return pollTimer_ && pollTimer_->isActive();
}

core::R8BtSessionState R9D12BtRemotePanel::sessionState() const {
    return session_ ? session_->state() : core::R8BtSessionState::Idle;
}

QString R9D12BtRemotePanel::statusText() const {
    return statusBanner_ ? statusBanner_->text() : QString();
}

QString R9D12BtRemotePanel::logText() const {
    return logView_ ? logView_->toPlainText() : QString();
}

void R9D12BtRemotePanel::closeEvent(QCloseEvent *event) {
    if (pollTimer_) pollTimer_->stop();
    if (session_ && session_->state() != core::R8BtSessionState::Closed) {
        closeSession();
    }
    // S09-B1 INVARIANT: closing BT panel NEVER calls QCoreApplication::quit()!
    if (event) event->accept();
}

void R9D12BtRemotePanel::buildUi() {
    auto *root = new QVBoxLayout(this);

    auto *toolbar = new QHBoxLayout();
    toolbar->addWidget(new QLabel(QStringLiteral("Policy:"), this));
    policyCombo_ = new QComboBox(this);
    policyCombo_->setObjectName(QStringLiteral("r9D12BtPolicyCombo"));
    policyCombo_->addItem(QStringLiteral("SafeHardwareWrite (Fixes S09-B1..B9)"));
    policyCombo_->addItem(QStringLiteral("FaithfulElfReplay (Witness Mode)"));
    toolbar->addWidget(policyCombo_);

    refreshStatusBtn_ = new QPushButton(QStringLiteral("Refresh Status"), this);
    refreshStatusBtn_->setObjectName(QStringLiteral("r9D12BtRefreshStatusBtn"));
    loadJsonBtn_ = new QPushButton(QStringLiteral("Load Offline JSON"), this);
    loadJsonBtn_->setObjectName(QStringLiteral("r9D12BtLoadJsonBtn"));
    exportCsvBtn_ = new QPushButton(QStringLiteral("Export CSV"), this);
    exportCsvBtn_->setObjectName(QStringLiteral("r9D12BtExportCsvBtn"));
    exportJsonBtn_ = new QPushButton(QStringLiteral("Export JSON"), this);
    exportJsonBtn_->setObjectName(QStringLiteral("r9D12BtExportJsonBtn"));

    toolbar->addWidget(refreshStatusBtn_);
    toolbar->addWidget(loadJsonBtn_);
    toolbar->addWidget(exportCsvBtn_);
    toolbar->addWidget(exportJsonBtn_);
    toolbar->addStretch(1);
    root->addLayout(toolbar);

    statusBanner_ = r9MakeStatusBanner(
        this,
        QStringLiteral("r9D12BtStatusBanner"),
        btTransport_
            ? QStringLiteral("Ready (Abstract R8BluetoothTransport bound; pure QtWidgets, zero external BT library)")
            : QStringLiteral("Ready (No live BT transport bound; Codec & Loopback session available, pure QtWidgets)"));
    r9SetStatusBanner(statusBanner_, statusBanner_->text(), false);
    root->addWidget(statusBanner_);

    auto *splitter = new QSplitter(Qt::Vertical, this);

    subTabs_ = new QTabWidget(splitter);
    subTabs_->setObjectName(QStringLiteral("r9D12BtSubTabs"));
    subTabs_->addTab(buildStatusTab(subTabs_), QStringLiteral("Status (status)"));
    subTabs_->addTab(buildEncodeTab(subTabs_), QStringLiteral("Packet Encode (encode)"));
    subTabs_->addTab(buildDecodeTab(subTabs_), QStringLiteral("Packet Decode (decode)"));
    subTabs_->addTab(buildSessionTab(subTabs_), QStringLiteral("Remote Session (session)"));
    splitter->addWidget(subTabs_);

    auto *bottomSplit = new QSplitter(Qt::Horizontal, splitter);
    resultsTable_ = new QTableWidget(0, 3, bottomSplit);
    resultsTable_->setObjectName(QStringLiteral("r9D12BtResultsTable"));
    resultsTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    resultsTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    resultsTable_->horizontalHeader()->setStretchLastSection(true);
    setTableHeaders(QStringList() << QStringLiteral("Field")
                                  << QStringLiteral("Value")
                                  << QStringLiteral("Notes"));
    bottomSplit->addWidget(resultsTable_);

    logView_ = new QPlainTextEdit(bottomSplit);
    logView_->setObjectName(QStringLiteral("r9D12BtLogView"));
    logView_->setReadOnly(true);
    bottomSplit->addWidget(logView_);

    splitter->addWidget(bottomSplit);
    root->addWidget(splitter, 1);

    syncSessionSummaryUi();

    connect(refreshStatusBtn_, &QPushButton::clicked, this, &R9D12BtRemotePanel::onRefreshStatusClicked);
    connect(loadJsonBtn_, &QPushButton::clicked, this, &R9D12BtRemotePanel::onLoadJsonClicked);
    connect(exportCsvBtn_, &QPushButton::clicked, this, &R9D12BtRemotePanel::onExportCsvClicked);
    connect(exportJsonBtn_, &QPushButton::clicked, this, &R9D12BtRemotePanel::onExportJsonClicked);
}

QWidget *R9D12BtRemotePanel::buildStatusTab(QWidget *parent) {
    auto *w = new QWidget(parent);
    auto *form = new QFormLayout(w);

    statusTransportLabel_ = new QLabel(w);
    statusTransportLabel_->setObjectName(QStringLiteral("r9D12BtStatusTransportLabel"));
    statusAdapterLabel_ = new QLabel(w);
    statusAdapterLabel_->setObjectName(QStringLiteral("r9D12BtStatusAdapterLabel"));
    statusStateLabel_ = new QLabel(w);
    statusStateLabel_->setObjectName(QStringLiteral("r9D12BtStatusStateLabel"));
    statusSdpLabel_ = new QLabel(w);
    statusSdpLabel_->setObjectName(QStringLiteral("r9D12BtStatusSdpLabel"));
    statusSdpLabel_->setWordWrap(true);
    statusSafetyLabel_ = new QLabel(
        QStringLiteral("ReadOnly catalog safety | Pure QtWidgets (zero BlueZ/BT SDK linkage) | S09-B1 panel close never quits app | S09-B2 max safe frame 16,384 B"),
        w);
    statusSafetyLabel_->setObjectName(QStringLiteral("r9D12BtStatusSafetyLabel"));
    statusSafetyLabel_->setWordWrap(true);

    form->addRow(QStringLiteral("Transport:"), statusTransportLabel_);
    form->addRow(QStringLiteral("Active Adapter:"), statusAdapterLabel_);
    form->addRow(QStringLiteral("Session State:"), statusStateLabel_);
    form->addRow(QStringLiteral("SDP Record:"), statusSdpLabel_);
    form->addRow(QStringLiteral("Safety Invariants:"), statusSafetyLabel_);
    return w;
}

QWidget *R9D12BtRemotePanel::buildEncodeTab(QWidget *parent) {
    auto *w = new QWidget(parent);
    auto *layout = new QVBoxLayout(w);
    auto *form = new QGridLayout();

    encOpcodeCombo_ = new QComboBox(w);
    encOpcodeCombo_->setObjectName(QStringLiteral("r9D12BtEncOpcodeCombo"));
    encOpcodeCombo_->addItem(QStringLiteral("Opcode 0: Processor Cores Topology (7,724 B)"));
    encOpcodeCombo_->addItem(QStringLiteral("Opcode 1: Core Utilization (2 + N B)"));
    encOpcodeCombo_->addItem(QStringLiteral("Opcode 2: Core Monitor (2 + 7*N B)"));
    encOpcodeCombo_->addItem(QStringLiteral("Opcode 3: VRM Telemetry (2 + 8*R B)"));

    encIsAmdCheck_ = new QCheckBox(QStringLiteral("AMD Topology (isAmd)"), w);
    encIsAmdCheck_->setObjectName(QStringLiteral("r9D12BtEncIsAmdCheck"));
    encIsAmdCheck_->setChecked(false);

    encLogicalCoresSpin_ = new QSpinBox(w);
    encLogicalCoresSpin_->setObjectName(QStringLiteral("r9D12BtEncLogicalCoresSpin"));
    encLogicalCoresSpin_->setRange(1, 512);
    encLogicalCoresSpin_->setValue(16);

    encPhysicalCoresSpin_ = new QSpinBox(w);
    encPhysicalCoresSpin_->setObjectName(QStringLiteral("r9D12BtEncPhysicalCoresSpin"));
    encPhysicalCoresSpin_->setRange(1, 512);
    encPhysicalCoresSpin_->setValue(8);

    encFreqSpin_ = new QSpinBox(w);
    encFreqSpin_->setObjectName(QStringLiteral("r9D12BtEncFreqSpin"));
    encFreqSpin_->setRange(0, 10000);
    encFreqSpin_->setValue(5000);

    encEffClkSpin_ = new QSpinBox(w);
    encEffClkSpin_->setObjectName(QStringLiteral("r9D12BtEncEffClkSpin"));
    encEffClkSpin_->setRange(0, 10000);
    encEffClkSpin_->setValue(4500);

    encVoltSpin_ = new QSpinBox(w);
    encVoltSpin_->setObjectName(QStringLiteral("r9D12BtEncVoltSpin"));
    encVoltSpin_->setRange(0, 3000);
    encVoltSpin_->setValue(1225);

    encUseDtsCheck_ = new QCheckBox(QStringLiteral("Intel DTS MSR 0x19C (S09-B6)"), w);
    encUseDtsCheck_->setObjectName(QStringLiteral("r9D12BtEncUseDtsCheck"));
    encUseDtsCheck_->setChecked(true);

    encMsr19cEdit_ = new QLineEdit(QStringLiteral("0x00150000"), w);
    encMsr19cEdit_->setObjectName(QStringLiteral("r9D12BtEncMsr19cEdit"));

    encTccSpin_ = new QSpinBox(w);
    encTccSpin_->setObjectName(QStringLiteral("r9D12BtEncTccSpin"));
    encTccSpin_->setRange(50, 125);
    encTccSpin_->setValue(100);

    encVrmRailsSpin_ = new QSpinBox(w);
    encVrmRailsSpin_->setObjectName(QStringLiteral("r9D12BtEncVrmRailsSpin"));
    encVrmRailsSpin_->setRange(0, 32);
    encVrmRailsSpin_->setValue(4);

    form->addWidget(new QLabel(QStringLiteral("Opcode:"), w), 0, 0);
    form->addWidget(encOpcodeCombo_, 0, 1, 1, 2);
    form->addWidget(encIsAmdCheck_, 0, 3);
    form->addWidget(new QLabel(QStringLiteral("Logical Cores:"), w), 1, 0);
    form->addWidget(encLogicalCoresSpin_, 1, 1);
    form->addWidget(new QLabel(QStringLiteral("Physical Cores / Entries:"), w), 1, 2);
    form->addWidget(encPhysicalCoresSpin_, 1, 3);
    form->addWidget(new QLabel(QStringLiteral("Freq (MHz):"), w), 2, 0);
    form->addWidget(encFreqSpin_, 2, 1);
    form->addWidget(new QLabel(QStringLiteral("Eff Clk (MHz):"), w), 2, 2);
    form->addWidget(encEffClkSpin_, 2, 3);
    form->addWidget(new QLabel(QStringLiteral("Volt (mV):"), w), 3, 0);
    form->addWidget(encVoltSpin_, 3, 1);
    form->addWidget(new QLabel(QStringLiteral("VRM Rails (cap 19):"), w), 3, 2);
    form->addWidget(encVrmRailsSpin_, 3, 3);
    form->addWidget(encUseDtsCheck_, 4, 0);
    form->addWidget(encMsr19cEdit_, 4, 1);
    form->addWidget(new QLabel(QStringLiteral("TCC Temp (C):"), w), 4, 2);
    form->addWidget(encTccSpin_, 4, 3);

    layout->addLayout(form);

    auto *btns = new QHBoxLayout();
    encRunBtn_ = new QPushButton(QStringLiteral("Encode Packet"), w);
    encRunBtn_->setObjectName(QStringLiteral("r9D12BtEncRunBtn"));
    encCopyToDecBtn_ = new QPushButton(QStringLiteral("Copy Hex to Decoder"), w);
    encCopyToDecBtn_->setObjectName(QStringLiteral("r9D12BtEncCopyToDecBtn"));
    btns->addWidget(encRunBtn_);
    btns->addWidget(encCopyToDecBtn_);
    btns->addStretch(1);
    layout->addLayout(btns);

    encHexView_ = new QPlainTextEdit(w);
    encHexView_->setObjectName(QStringLiteral("r9D12BtEncHexView"));
    encHexView_->setReadOnly(true);
    encHexView_->setMaximumHeight(90);
    layout->addWidget(encHexView_);

    connect(encRunBtn_, &QPushButton::clicked, this, &R9D12BtRemotePanel::onEncodeClicked);
    connect(encCopyToDecBtn_, &QPushButton::clicked, this, &R9D12BtRemotePanel::onCopyEncodedToDecodeClicked);
    return w;
}

QWidget *R9D12BtRemotePanel::buildDecodeTab(QWidget *parent) {
    auto *w = new QWidget(parent);
    auto *layout = new QVBoxLayout(w);

    auto *row = new QHBoxLayout();
    row->addWidget(new QLabel(QStringLiteral("Opcode Mode:"), w));
    decOpcodeCombo_ = new QComboBox(w);
    decOpcodeCombo_->setObjectName(QStringLiteral("r9D12BtDecOpcodeCombo"));
    decOpcodeCombo_->addItem(QStringLiteral("Auto-Detect from Header LE16"));
    decOpcodeCombo_->addItem(QStringLiteral("Opcode 0: Processor Cores"));
    decOpcodeCombo_->addItem(QStringLiteral("Opcode 1: Core Utilization"));
    decOpcodeCombo_->addItem(QStringLiteral("Opcode 2: Core Monitor"));
    decOpcodeCombo_->addItem(QStringLiteral("Opcode 3: VRM Telemetry"));
    row->addWidget(decOpcodeCombo_);

    decRunBtn_ = new QPushButton(QStringLiteral("Decode Hex Frame"), w);
    decRunBtn_->setObjectName(QStringLiteral("r9D12BtDecRunBtn"));
    row->addWidget(decRunBtn_);
    row->addStretch(1);
    layout->addLayout(row);

    decHexEdit_ = new QPlainTextEdit(w);
    decHexEdit_->setObjectName(QStringLiteral("r9D12BtDecHexEdit"));
    decHexEdit_->setPlaceholderText(QStringLiteral("Paste hex bytes (e.g. 01 00 7f ff)"));
    decHexEdit_->setMaximumHeight(110);
    layout->addWidget(decHexEdit_);

    connect(decRunBtn_, &QPushButton::clicked, this, &R9D12BtRemotePanel::onDecodeClicked);
    return w;
}

QWidget *R9D12BtRemotePanel::buildSessionTab(QWidget *parent) {
    auto *w = new QWidget(parent);
    auto *layout = new QVBoxLayout(w);

    auto *cfgRow = new QHBoxLayout();
    sessAllowLoopbackCheck_ = new QCheckBox(QStringLiteral("Allow Offline Loopback when unbound"), w);
    sessAllowLoopbackCheck_->setObjectName(QStringLiteral("r9D12BtSessAllowLoopbackCheck"));
    sessAllowLoopbackCheck_->setChecked(true);

    sessDiscoverableSingleCheck_ = new QCheckBox(QStringLiteral("Discoverable on Single Adapter"), w);
    sessDiscoverableSingleCheck_->setObjectName(QStringLiteral("r9D12BtSessDiscoverableSingleCheck"));
    sessDiscoverableSingleCheck_->setChecked(false);

    sessRfcommPortSpin_ = new QSpinBox(w);
    sessRfcommPortSpin_->setObjectName(QStringLiteral("r9D12BtSessRfcommPortSpin"));
    sessRfcommPortSpin_->setRange(1, 30);
    sessRfcommPortSpin_->setValue(1);

    cfgRow->addWidget(sessAllowLoopbackCheck_);
    cfgRow->addWidget(sessDiscoverableSingleCheck_);
    cfgRow->addWidget(new QLabel(QStringLiteral("RFCOMM Port:"), w));
    cfgRow->addWidget(sessRfcommPortSpin_);
    cfgRow->addStretch(1);
    layout->addLayout(cfgRow);

    auto *ctlRow = new QHBoxLayout();
    sessAdapterCombo_ = new QComboBox(w);
    sessAdapterCombo_->setObjectName(QStringLiteral("r9D12BtAdapterCombo"));
    sessInitBtn_ = new QPushButton(QStringLiteral("Initialize Session"), w);
    sessInitBtn_->setObjectName(QStringLiteral("r9D12BtInitBtn"));
    sessSwitchAdapterBtn_ = new QPushButton(QStringLiteral("Switch Adapter"), w);
    sessSwitchAdapterBtn_->setObjectName(QStringLiteral("r9D12BtSwitchAdapterBtn"));
    sessTickBtn_ = new QPushButton(QStringLiteral("Step 500ms Tick"), w);
    sessTickBtn_->setObjectName(QStringLiteral("r9D12BtTickBtn"));
    sessAutoPollCheck_ = new QCheckBox(QStringLiteral("Auto-Poll 500ms"), w);
    sessAutoPollCheck_->setObjectName(QStringLiteral("r9D12BtAutoPollCheck"));
    sessAutoPollCheck_->setChecked(false);

    ctlRow->addWidget(sessInitBtn_);
    ctlRow->addWidget(sessAdapterCombo_);
    ctlRow->addWidget(sessSwitchAdapterBtn_);
    ctlRow->addWidget(sessTickBtn_);
    ctlRow->addWidget(sessAutoPollCheck_);
    ctlRow->addStretch(1);
    layout->addLayout(ctlRow);

    auto *peerRow = new QHBoxLayout();
    sessPeerNameEdit_ = new QLineEdit(QStringLiteral("RemoteMonitor"), w);
    sessPeerNameEdit_->setObjectName(QStringLiteral("r9D12BtPeerNameEdit"));
    sessPeerAddrEdit_ = new QLineEdit(QStringLiteral("12:34:56:78:9A:BC"), w);
    sessPeerAddrEdit_->setObjectName(QStringLiteral("r9D12BtPeerAddrEdit"));
    sessDiscoverPeerBtn_ = new QPushButton(QStringLiteral("Discover Peer"), w);
    sessDiscoverPeerBtn_->setObjectName(QStringLiteral("r9D12BtDiscoverPeerBtn"));

    sessDispatchOpcodeCombo_ = new QComboBox(w);
    sessDispatchOpcodeCombo_->setObjectName(QStringLiteral("r9D12BtDispatchOpcodeCombo"));
    sessDispatchOpcodeCombo_->addItem(QStringLiteral("Req Op 0 (Topology)"));
    sessDispatchOpcodeCombo_->addItem(QStringLiteral("Req Op 1 (Util)"));
    sessDispatchOpcodeCombo_->addItem(QStringLiteral("Req Op 2 (Monitor)"));
    sessDispatchOpcodeCombo_->addItem(QStringLiteral("Req Op 3 (VRM)"));
    sessDispatchBtn_ = new QPushButton(QStringLiteral("Dispatch Opcode"), w);
    sessDispatchBtn_->setObjectName(QStringLiteral("r9D12BtDispatchOpcodeBtn"));

    peerRow->addWidget(new QLabel(QStringLiteral("Peer:"), w));
    peerRow->addWidget(sessPeerNameEdit_);
    peerRow->addWidget(sessPeerAddrEdit_);
    peerRow->addWidget(sessDiscoverPeerBtn_);
    peerRow->addWidget(sessDispatchOpcodeCombo_);
    peerRow->addWidget(sessDispatchBtn_);
    layout->addLayout(peerRow);

    auto *faultRow = new QHBoxLayout();
    sessOversizedBtn_ = new QPushButton(QStringLiteral("Test S09-B2 Oversized RX (50KB)"), w);
    sessOversizedBtn_->setObjectName(QStringLiteral("r9D12BtOversizedBtn"));
    sessSocketErrBtn_ = new QPushButton(QStringLiteral("Simulate Socket Error (S09-B9)"), w);
    sessSocketErrBtn_->setObjectName(QStringLiteral("r9D12BtSocketErrBtn"));
    sessDisconnectBtn_ = new QPushButton(QStringLiteral("Disconnect Peer"), w);
    sessDisconnectBtn_->setObjectName(QStringLiteral("r9D12BtDisconnectBtn"));
    sessCloseBtn_ = new QPushButton(QStringLiteral("Close Session (S09-B1 Safe)"), w);
    sessCloseBtn_->setObjectName(QStringLiteral("r9D12BtCloseSessionBtn"));

    faultRow->addWidget(sessOversizedBtn_);
    faultRow->addWidget(sessSocketErrBtn_);
    faultRow->addWidget(sessDisconnectBtn_);
    faultRow->addWidget(sessCloseBtn_);
    faultRow->addStretch(1);
    layout->addLayout(faultRow);
    layout->addStretch(1);

    connect(sessInitBtn_, &QPushButton::clicked, this, &R9D12BtRemotePanel::onInitSessionClicked);
    connect(sessSwitchAdapterBtn_, &QPushButton::clicked, this, &R9D12BtRemotePanel::onSwitchAdapterClicked);
    connect(sessTickBtn_, &QPushButton::clicked, this, &R9D12BtRemotePanel::onStepTickClicked);
    connect(sessAutoPollCheck_, &QCheckBox::toggled, this, &R9D12BtRemotePanel::onAutoPollToggled);
    connect(sessDiscoverPeerBtn_, &QPushButton::clicked, this, &R9D12BtRemotePanel::onDiscoverPeerClicked);
    connect(sessDispatchBtn_, &QPushButton::clicked, this, &R9D12BtRemotePanel::onDispatchOpcodeClicked);
    connect(sessOversizedBtn_, &QPushButton::clicked, this, &R9D12BtRemotePanel::onOversizedTestClicked);
    connect(sessSocketErrBtn_, &QPushButton::clicked, this, &R9D12BtRemotePanel::onSocketErrorClicked);
    connect(sessDisconnectBtn_, &QPushButton::clicked, this, &R9D12BtRemotePanel::onDisconnectPeerClicked);
    connect(sessCloseBtn_, &QPushButton::clicked, this, &R9D12BtRemotePanel::onCloseSessionClicked);
    return w;
}

core::R8BtTelemetryProvider R9D12BtRemotePanel::buildTelemetrySnapshot() const {
    core::R8BtTelemetryProvider tel;
    tel.topology.logicalCores = static_cast<std::uint32_t>(encLogicalCoresSpin_->value());
    tel.topology.physicalCores = static_cast<std::uint32_t>(encPhysicalCoresSpin_->value());
    tel.topology.isAmd = encIsAmdCheck_->isChecked();
    if (tel.topology.isAmd) {
        tel.topology.amdFlags[0] = 1u;
    } else {
        tel.topology.intelFlags[0] = 1u;
    }
    const int rails = encVrmRailsSpin_->value();
    tel.topology.vrmPresent = (rails > 0) ? 1u : 0u;
    tel.topology.vrmRailCount = static_cast<std::uint8_t>(std::max(0, std::min(255, rails)));

    const std::size_t coreCount = static_cast<std::size_t>(std::max(1, encPhysicalCoresSpin_->value()));
    tel.cores.resize(coreCount);
    std::uint32_t msr19cVal = 0x00150000u;
    parseFlexibleUint32(encMsr19cEdit_->text(), msr19cVal);
    for (std::size_t i = 0; i < coreCount; ++i) {
        tel.cores[i].freqMhz = static_cast<std::uint16_t>(encFreqSpin_->value());
        tel.cores[i].effClkMhz = static_cast<std::uint16_t>(encEffClkSpin_->value());
        tel.cores[i].voltMv = static_cast<std::uint16_t>(encVoltSpin_->value());
        tel.cores[i].tempC = 60u;
        tel.cores[i].useIntelDts = encUseDtsCheck_->isChecked();
        tel.cores[i].msr19c = msr19cVal;
        tel.cores[i].tccTempC = encTccSpin_->value();
    }

    const std::size_t railCount = static_cast<std::size_t>(std::max(0, rails));
    tel.vrmRails.resize(railCount);
    for (std::size_t r = 0; r < railCount; ++r) {
        tel.vrmRails[r] = core::R8BtVrmRail(
            static_cast<std::uint16_t>(1200u + r * 10u),
            static_cast<std::uint16_t>(45u + r * 5u),
            static_cast<std::uint16_t>(54u + r * 6u),
            static_cast<std::uint16_t>(46u + r));
    }
    return tel;
}

void R9D12BtRemotePanel::setTableHeaders(const QStringList &headers) {
    if (!resultsTable_) return;
    resultsTable_->clearContents();
    resultsTable_->setRowCount(0);
    resultsTable_->setColumnCount(headers.size());
    resultsTable_->setHorizontalHeaderLabels(headers);
}

void R9D12BtRemotePanel::appendTableRow(const QStringList &cells) {
    if (!resultsTable_) return;
    const int row = resultsTable_->rowCount();
    resultsTable_->insertRow(row);
    const int cols = resultsTable_->columnCount();
    for (int c = 0; c < cols; ++c) {
        const QString text = (c < cells.size()) ? cells.at(c) : QString();
        resultsTable_->setItem(row, c, new QTableWidgetItem(text));
    }
}

void R9D12BtRemotePanel::setStatus(const QString &text, bool isError) {
    r9SetStatusBanner(statusBanner_, text, isError);
}

void R9D12BtRemotePanel::appendLog(const QString &line) {
    if (logView_) {
        logView_->appendPlainText(line);
    }
}

void R9D12BtRemotePanel::syncSessionSummaryUi() {
    if (!statusTransportLabel_) return;

    if (btTransport_) {
        statusTransportLabel_->setText(QStringLiteral("Bound (abstract R8BluetoothTransport; pure QtWidgets)"));
    } else if (usingLoopbackSession_) {
        statusTransportLabel_->setText(QStringLiteral("Offline Loopback Session (pure QtWidgets)"));
    } else {
        statusTransportLabel_->setText(QStringLiteral("Unbound (Codec & Offline Loopback available)"));
    }

    if (session_) {
        statusAdapterLabel_->setText(
            QString::fromStdString(session_->activeAdapterAddress()) +
            (session_->noAdapterFallbackUsed() ? QStringLiteral(" (no-adapter null fallback)") : QString()));
        statusStateLabel_->setText(
            QStringLiteral("%1 | Active Clients=%2 | SessionId=%3 | TimerArmed=%4")
                .arg(btSessionStateName(session_->state()))
                .arg(static_cast<int>(session_->activeClientCount()))
                .arg(session_->activeClientSessionId())
                .arg(session_->timerArmed() ? QStringLiteral("true") : QStringLiteral("false")));
        const core::R8BtSdpRecord &sdp = session_->server().sdpRecord();
        statusSdpLabel_->setText(
            QStringLiteral("UUID=%1 | Name=%2 | Port=%3 | Registered=%4")
                .arg(QString::fromStdString(sdp.serviceUuid.empty() ? std::string(core::kR84BtServiceUuid) : sdp.serviceUuid))
                .arg(QString::fromStdString(sdp.serviceName.empty() ? std::string(core::kR84BtSdpServiceName) : sdp.serviceName))
                .arg(sdp.rfcommPort)
                .arg(session_->server().isSdpRegistered() ? QStringLiteral("true") : QStringLiteral("false")));
    } else {
        const core::R8BtSdpRecord defSdp = core::R84BtChatServer::buildDefaultSdpRecord(
            static_cast<std::uint16_t>(sessRfcommPortSpin_ ? sessRfcommPortSpin_->value() : 1));
        statusAdapterLabel_->setText(QString::fromLatin1(core::kR84BtNullAddress) + QStringLiteral(" (not initialized)"));
        statusStateLabel_->setText(QStringLiteral("Idle (not initialized)"));
        statusSdpLabel_->setText(
            QStringLiteral("UUID=%1 | Name=%2 | SPP=0x%3 | Browse=0x%4")
                .arg(QString::fromStdString(defSdp.serviceUuid))
                .arg(QString::fromStdString(defSdp.serviceName))
                .arg(QString::number(defSdp.serviceClassUuid, 16))
                .arg(QString::number(defSdp.browseGroupUuid, 16)));
    }
}

// ---------------------------------------------------------------------------
// Subcommand 1: status
// ---------------------------------------------------------------------------

int R9D12BtRemotePanel::refreshStatus() {
    syncSessionSummaryUi();
    setTableHeaders(QStringList() << QStringLiteral("Status Field")
                                  << QStringLiteral("Value")
                                  << QStringLiteral("Notes"));

    appendTableRow(QStringList() << QStringLiteral("Transport Bound")
                                 << (btTransport_ ? QStringLiteral("true") : QStringLiteral("false"))
                                 << statusTransportLabel_->text());
    appendTableRow(QStringList() << QStringLiteral("Zero External BT Linkage")
                                 << QStringLiteral("true")
                                 << QStringLiteral("Abstract R8BluetoothTransport seam only"));
    appendTableRow(QStringList() << QStringLiteral("Service UUID")
                                 << QString::fromLatin1(core::kR84BtServiceUuid)
                                 << QString::fromLatin1(core::kR84BtSdpServiceName));
    appendTableRow(QStringList() << QStringLiteral("Session State")
                                 << btSessionStateName(sessionState())
                                 << statusStateLabel_->text());
    appendTableRow(QStringList() << QStringLiteral("Active Adapter")
                                 << (session_ ? QString::fromStdString(session_->activeAdapterAddress())
                                              : QString::fromLatin1(core::kR84BtNullAddress))
                                 << (session_ && session_->noAdapterFallbackUsed()
                                         ? QStringLiteral("0-adapter fallback")
                                         : QStringLiteral("Nominal")));
    appendTableRow(QStringList() << QStringLiteral("S09-B1 Quit On Close")
                                 << (lastCloseResult_.requestsApplicationQuit ? QStringLiteral("true (replay)")
                                                                              : QStringLiteral("false (safe)"))
                                 << QStringLiteral("Panel close never terminates app in Safe mode"));
    appendTableRow(QStringList() << QStringLiteral("Max Safe Frame")
                                 << QString::number(static_cast<qulonglong>(core::kR84BtMaxSafeFrameBytes))
                                 << QStringLiteral("Rejects >16KB / 50KB S09-B2 overflow payloads"));

    setStatus(QStringLiteral("BT status refreshed: state=%1, transport=%2")
                  .arg(btSessionStateName(sessionState()))
                  .arg(btTransport_ ? QStringLiteral("bound")
                                    : (usingLoopbackSession_ ? QStringLiteral("loopback")
                                                             : QStringLiteral("unbound"))),
              false);
    return 0;
}

// ---------------------------------------------------------------------------
// Subcommand 2: encode
// ---------------------------------------------------------------------------

int R9D12BtRemotePanel::encodeCurrentPacket() {
    const int op = encOpcodeCombo_->currentIndex();
    const core::R8BtTelemetryProvider tel = buildTelemetrySnapshot();
    const core::R84S08S09Policy pol = currentPolicy();
    core::R8BtCodecDiagnostics diag;

    if (op == 0) {
        lastEncodedFrame_ = core::encodeBtProcessorCoresPacket(tel.topology, pol, &diag);
    } else if (op == 1) {
        lastEncodedFrame_ = core::encodeBtCoreUtilizationPacket(tel.cores, pol, &diag);
    } else if (op == 2) {
        lastEncodedFrame_ = core::encodeBtCoreMonitorPacket(tel.cores, pol, &diag);
    } else if (op == 3) {
        lastEncodedFrame_ = core::encodeBtVrmPacket(tel.vrmRails, pol, &diag);
    } else {
        setStatus(QStringLiteral("Invalid BT opcode selection"), true);
        return -EINVAL;
    }

    const QString hexStr = formatBytesToHex(lastEncodedFrame_, true);
    encHexView_->setPlainText(hexStr);

    setTableHeaders(QStringList() << QStringLiteral("Encode Metric")
                                  << QStringLiteral("Value")
                                  << QStringLiteral("Diagnostics"));
    appendTableRow(QStringList() << QStringLiteral("Opcode")
                                 << QString::number(op)
                                 << encOpcodeCombo_->currentText());
    appendTableRow(QStringList() << QStringLiteral("Frame Bytes")
                                 << QString::number(static_cast<qulonglong>(lastEncodedFrame_.size()))
                                 << (op == 0 ? QStringLiteral("0x1e2c fixed topology packet")
                                             : QStringLiteral("Variable telemetry packet")));
    appendTableRow(QStringList() << QStringLiteral("S09-B5 Zero-Freq Guard")
                                 << (diag.zeroFreqDivGuarded ? QStringLiteral("true") : QStringLiteral("false"))
                                 << QStringLiteral("Guards div-by-zero when freq==0"));
    appendTableRow(QStringList() << QStringLiteral("S09-B6 Legacy 0xFE Witness")
                                 << (diag.legacyDtsMask0xFeWitnessed ? QStringLiteral("true") : QStringLiteral("false"))
                                 << QStringLiteral("Safe mode uses 0x7F Intel DTS mask"));
    appendTableRow(QStringList() << QStringLiteral("VRM Rail Cap (<=19)")
                                 << (diag.railCountCapped ? QStringLiteral("capped") : QStringLiteral("within_limit"))
                                 << QStringLiteral("Max %1 rails").arg(static_cast<int>(core::kR84BtMaxVrmRails)));

    appendLog(QStringLiteral("[encode] opcode=%1 bytes=%2")
                  .arg(op)
                  .arg(static_cast<qulonglong>(lastEncodedFrame_.size())));
    setStatus(QStringLiteral("Encoded BT opcode %1 (%2 bytes)")
                  .arg(op)
                  .arg(static_cast<qulonglong>(lastEncodedFrame_.size())),
              false);
    return 0;
}

// ---------------------------------------------------------------------------
// Subcommand 3: decode
// ---------------------------------------------------------------------------

int R9D12BtRemotePanel::decodeHexFrame(const QString &hexText, int opcodeMode) {
    std::vector<std::uint8_t> bytes;
    QString parseErr;
    const int parseRc = parseHexBytesStrict(hexText, bytes, core::kR84BtMaxSafeFrameBytes, &parseErr);
    if (parseRc != 0) {
        setStatus(QStringLiteral("Decode error (%1): %2").arg(parseRc).arg(parseErr), true);
        appendLog(QStringLiteral("[decode] error=%1 %2").arg(parseRc).arg(parseErr));
        return parseRc;
    }
    if (bytes.size() < 2u) {
        setStatus(QStringLiteral("Decode error (-EINVAL): frame shorter than 2-byte opcode header"), true);
        return -EINVAL;
    }

    const int headerOp = static_cast<int>(
        static_cast<std::uint16_t>(bytes[0]) |
        static_cast<std::uint16_t>(static_cast<std::uint16_t>(bytes[1]) << 8u));
    const int targetOp = (opcodeMode >= 0) ? opcodeMode : headerOp;

    setTableHeaders(QStringList() << QStringLiteral("Decoded Field")
                                  << QStringLiteral("Value")
                                  << QStringLiteral("Details"));

    int rc = 0;
    if (targetOp == 0) {
        core::R8BtCpuTopology topo;
        rc = core::decodeBtProcessorCoresPacket(bytes, topo);
        if (rc == 0) {
            appendTableRow(QStringList() << QStringLiteral("Opcode") << QStringLiteral("0") << QStringLiteral("Processor Cores (7724 B)"));
            appendTableRow(QStringList() << QStringLiteral("Logical / Physical")
                                         << QStringLiteral("%1 / %2").arg(topo.logicalCores).arg(topo.physicalCores)
                                         << (topo.isAmd ? QStringLiteral("AMD") : QStringLiteral("Intel")));
            appendTableRow(QStringList() << QStringLiteral("VRM Present / Rails")
                                         << QStringLiteral("%1 / %2").arg(topo.vrmPresent).arg(topo.vrmRailCount)
                                         << QStringLiteral("Sockets=%1").arg(topo.socketCount));
        }
    } else if (targetOp == 1) {
        std::vector<std::uint8_t> util;
        rc = core::decodeBtCoreUtilizationPacket(bytes, util);
        if (rc == 0) {
            appendTableRow(QStringList() << QStringLiteral("Opcode") << QStringLiteral("1") << QStringLiteral("Core Utilization"));
            for (std::size_t i = 0; i < util.size(); ++i) {
                appendTableRow(QStringList() << QStringLiteral("Core %1").arg(static_cast<int>(i))
                                             << QString::number(util[i])
                                             << QStringLiteral("0..255 scaled"));
            }
        }
    } else if (targetOp == 2) {
        std::vector<core::R8BtCoreTelemetry> cores;
        rc = core::decodeBtCoreMonitorPacket(bytes, cores);
        if (rc == 0) {
            appendTableRow(QStringList() << QStringLiteral("Opcode") << QStringLiteral("2") << QStringLiteral("Core Monitor"));
            for (std::size_t i = 0; i < cores.size(); ++i) {
                appendTableRow(QStringList() << QStringLiteral("Core %1").arg(static_cast<int>(i))
                                             << QStringLiteral("%1 MHz / %2 mV / %3 C")
                                                    .arg(cores[i].freqMhz)
                                                    .arg(cores[i].voltMv)
                                                    .arg(cores[i].tempC)
                                             << QStringLiteral("EffClk=%1 MHz").arg(cores[i].effClkMhz));
            }
        }
    } else if (targetOp == 3) {
        std::vector<core::R8BtVrmRail> rails;
        rc = core::decodeBtVrmPacket(bytes, rails);
        if (rc == 0) {
            appendTableRow(QStringList() << QStringLiteral("Opcode") << QStringLiteral("3") << QStringLiteral("VRM Telemetry"));
            for (std::size_t r = 0; r < rails.size(); ++r) {
                appendTableRow(QStringList() << QStringLiteral("Rail %1").arg(static_cast<int>(r))
                                             << QStringLiteral("%1 mV / %2 A / %3 W")
                                                    .arg(rails[r].voltage)
                                                    .arg(rails[r].current)
                                                    .arg(rails[r].power)
                                             << QStringLiteral("Temp=%1 C").arg(rails[r].temperature));
            }
        }
    } else {
        rc = -EPROTO;
    }

    if (rc != 0) {
        setStatus(QStringLiteral("BT decode failed (rc=%1, opcode=%2, bytes=%3)")
                      .arg(rc)
                      .arg(targetOp)
                      .arg(static_cast<qulonglong>(bytes.size())),
                  true);
        appendLog(QStringLiteral("[decode] failed rc=%1 opcode=%2 bytes=%3")
                      .arg(rc)
                      .arg(targetOp)
                      .arg(static_cast<qulonglong>(bytes.size())));
        return rc;
    }

    appendLog(QStringLiteral("[decode] ok opcode=%1 bytes=%2")
                  .arg(targetOp)
                  .arg(static_cast<qulonglong>(bytes.size())));
    setStatus(QStringLiteral("Decoded BT opcode %1 (%2 bytes)")
                  .arg(targetOp)
                  .arg(static_cast<qulonglong>(bytes.size())),
              false);
    return 0;
}

// ---------------------------------------------------------------------------
// Subcommand 4: session
// ---------------------------------------------------------------------------

int R9D12BtRemotePanel::initializeSession() {
    if (pollTimer_) pollTimer_->stop();
    if (sessAutoPollCheck_) {
        const bool prev = sessAutoPollCheck_->blockSignals(true);
        sessAutoPollCheck_->setChecked(false);
        sessAutoPollCheck_->blockSignals(prev);
    }
    session_.reset();
    usingLoopbackSession_ = false;

    core::R8BluetoothTransport *txPtr = nullptr;
    if (btTransport_) {
        txPtr = btTransport_.get();
    } else if (sessAllowLoopbackCheck_ && sessAllowLoopbackCheck_->isChecked()) {
        txPtr = loopbackTransport_.get();
        usingLoopbackSession_ = true;
    } else {
        setStatus(QStringLiteral("No R8BluetoothTransport bound (enable loopback or bind transport)"), true);
        syncSessionSummaryUi();
        return -ENODEV;
    }

    core::R8BtSessionConfig cfg;
    cfg.discoverableOnSingleAdapter = sessDiscoverableSingleCheck_->isChecked();
    cfg.serverRfcommPort = static_cast<std::uint16_t>(sessRfcommPortSpin_->value());
    cfg.pollIntervalUs = core::kR84BtTimerIntervalUs;

    session_.reset(new core::R84BtRemoteSession(*txPtr, *clock_, cfg, currentPolicy()));
    const int rc = session_->initialize();

    sessAdapterCombo_->clear();
    const std::vector<core::R8BtAdapterInfo> &adapters = session_->localAdapters();
    if (adapters.empty()) {
        sessAdapterCombo_->addItem(QString::fromLatin1(core::kR84BtNullAddress) + QStringLiteral(" (fallback)"));
    } else {
        for (std::size_t i = 0; i < adapters.size(); ++i) {
            sessAdapterCombo_->addItem(
                QString::fromStdString(adapters[i].name + " (" + adapters[i].address + ")"));
        }
    }

    syncSessionSummaryUi();
    refreshStatus();

    if (rc != 0) {
        const QString warn = QString::fromStdString(session_->server().lastWarning());
        setStatus(QStringLiteral("BT session init failed (rc=%1): %2").arg(rc).arg(warn), true);
        appendLog(QStringLiteral("[session] init failed rc=%1 %2").arg(rc).arg(warn));
        return rc;
    }

    appendLog(QStringLiteral("[session] initialized adapter=%1 fallback=%2 discoverable=%3%4")
                  .arg(QString::fromStdString(session_->activeAdapterAddress()))
                  .arg(session_->noAdapterFallbackUsed() ? QStringLiteral("true") : QStringLiteral("false"))
                  .arg(session_->discoverableRequested() ? QStringLiteral("true") : QStringLiteral("false"))
                  .arg(usingLoopbackSession_ ? QStringLiteral(" [loopback]") : QString()));
    setStatus(QStringLiteral("BT session initialized (%1, state=%2)")
                  .arg(QString::fromStdString(session_->activeAdapterAddress()))
                  .arg(btSessionStateName(session_->state())),
              false);
    return 0;
}

int R9D12BtRemotePanel::switchSelectedAdapter(int adapterIndex) {
    if (!session_) {
        setStatus(QStringLiteral("Initialize session before switching adapter"), true);
        return -EINVAL;
    }
    const int rc = session_->selectAdapter(static_cast<std::size_t>(std::max(0, adapterIndex)));
    syncSessionSummaryUi();
    if (rc != 0) {
        setStatus(QStringLiteral("Switch adapter failed (rc=%1)").arg(rc), true);
        return rc;
    }
    appendLog(QStringLiteral("[session] switched adapter -> %1")
                  .arg(QString::fromStdString(session_->activeAdapterAddress())));
    setStatus(QStringLiteral("Switched BT adapter to %1")
                  .arg(QString::fromStdString(session_->activeAdapterAddress())),
              false);
    return 0;
}

int R9D12BtRemotePanel::stepSessionTick() {
    if (!session_) {
        setStatus(QStringLiteral("Initialize session before ticking FSM"), true);
        return -EINVAL;
    }
    const int rc = session_->tick();
    syncSessionSummaryUi();
    if (rc != 0) {
        setStatus(QStringLiteral("Session tick returned error %1 (state=%2)")
                      .arg(rc)
                      .arg(btSessionStateName(session_->state())),
                  true);
        appendLog(QStringLiteral("[session] tick error=%1 state=%2")
                      .arg(rc)
                      .arg(btSessionStateName(session_->state())));
        return rc;
    }
    appendLog(QStringLiteral("[session] tick -> state=%1 clients=%2 sid=%3")
                  .arg(btSessionStateName(session_->state()))
                  .arg(static_cast<int>(session_->activeClientCount()))
                  .arg(session_->activeClientSessionId()));
    setStatus(QStringLiteral("BT session state: %1 (sessionId=%2)")
                  .arg(btSessionStateName(session_->state()))
                  .arg(session_->activeClientSessionId()),
              false);
    return 0;
}

bool R9D12BtRemotePanel::injectDiscoveredService(const core::R8BtServiceRecord &service) {
    if (!session_) {
        setStatus(QStringLiteral("Initialize session before service discovery"), true);
        return false;
    }
    const bool activated = session_->onServiceDiscovered(service);
    syncSessionSummaryUi();
    appendLog(QStringLiteral("[session] service discovered: %1 (%2) activated=%3")
                  .arg(QString::fromStdString(service.deviceName))
                  .arg(QString::fromStdString(service.deviceAddress))
                  .arg(activated ? QStringLiteral("true") : QStringLiteral("false")));
    setStatus(activated ? QStringLiteral("Service ready: %1").arg(QString::fromStdString(service.deviceName))
                        : QStringLiteral("Service recorded/deduplicated"),
              false);
    return activated;
}

int R9D12BtRemotePanel::dispatchClientRequestOpcode(std::uint16_t opcode,
                                                    std::vector<std::uint8_t> *responseOut) {
    std::vector<std::uint8_t> req(2u, 0u);
    req[0] = static_cast<std::uint8_t>(opcode & 0xffu);
    req[1] = static_cast<std::uint8_t>((opcode >> 8u) & 0xffu);
    return injectRawIncomingFrame(req, responseOut);
}

int R9D12BtRemotePanel::injectRawIncomingFrame(const std::vector<std::uint8_t> &frame,
                                               std::vector<std::uint8_t> *responseOut) {
    if (!session_) {
        setStatus(QStringLiteral("Initialize session before dispatching frames"), true);
        return -EINVAL;
    }
    const std::uint32_t sid = session_->activeClientSessionId();
    if (sid == 0u) {
        setStatus(QStringLiteral("No connected BT client session (tick -> discover -> tick first)"), true);
        return -ENOTCONN;
    }
    const core::R8BtTelemetryProvider tel = buildTelemetrySnapshot();
    std::vector<std::uint8_t> reply;
    core::R8BtCodecDiagnostics diag;
    const int rc = session_->onIncomingClientFrame(
        sid,
        frame.empty() ? nullptr : frame.data(),
        frame.size(),
        tel,
        &reply,
        &diag);
    if (responseOut) *responseOut = reply;
    syncSessionSummaryUi();

    if (rc != 0) {
        setStatus(QStringLiteral("Incoming frame rejected (rc=%1, S09-B2 overflow=%2)")
                      .arg(rc)
                      .arg(session_->legacyOverflowWitnessed() ? QStringLiteral("true") : QStringLiteral("false")),
                  true);
        appendLog(QStringLiteral("[session] rx rejected rc=%1 len=%2")
                      .arg(rc)
                      .arg(static_cast<qulonglong>(frame.size())));
        return rc;
    }

    lastEncodedFrame_ = reply;
    appendLog(QStringLiteral("[session] dispatched sid=%1 rxLen=%2 -> txLen=%3")
                  .arg(sid)
                  .arg(static_cast<qulonglong>(frame.size()))
                  .arg(static_cast<qulonglong>(reply.size())));
    setStatus(QStringLiteral("Dispatched request -> replied %1 bytes")
                  .arg(static_cast<qulonglong>(reply.size())),
              false);
    return 0;
}

int R9D12BtRemotePanel::simulateSocketError(const QString &errorText) {
    if (!session_) {
        setStatus(QStringLiteral("Initialize session first"), true);
        return -EINVAL;
    }
    const std::uint32_t sid = session_->activeClientSessionId();
    const int rc = session_->onSocketError(sid, errorText.toStdString());
    syncSessionSummaryUi();
    appendLog(QStringLiteral("[session] socket error sid=%1 activeClients=%2 leakedWitness=%3 state=%4")
                  .arg(sid)
                  .arg(static_cast<int>(session_->activeClientCount()))
                  .arg(static_cast<int>(session_->legacyLeakedClientCount()))
                  .arg(btSessionStateName(session_->state())));
    setStatus(QStringLiteral("Socket error handled (active=%1, leaked=%2, state=%3)")
                  .arg(static_cast<int>(session_->activeClientCount()))
                  .arg(static_cast<int>(session_->legacyLeakedClientCount()))
                  .arg(btSessionStateName(session_->state())),
              false);
    return rc;
}

int R9D12BtRemotePanel::disconnectActiveClient() {
    if (!session_) {
        setStatus(QStringLiteral("Initialize session first"), true);
        return -EINVAL;
    }
    const std::uint32_t sid = session_->activeClientSessionId();
    const int rc = session_->onClientDisconnected(sid, sessPeerNameEdit_->text().toStdString());
    syncSessionSummaryUi();
    if (rc != 0) {
        setStatus(QStringLiteral("Disconnect returned %1").arg(rc), true);
        return rc;
    }
    appendLog(QStringLiteral("[session] client sid=%1 disconnected -> Reconnecting").arg(sid));
    setStatus(QStringLiteral("Client disconnected; reconnect timer armed"), false);
    return 0;
}

core::R8BtCloseResult R9D12BtRemotePanel::closeSession() {
    if (pollTimer_) pollTimer_->stop();
    if (sessAutoPollCheck_) {
        const bool prev = sessAutoPollCheck_->blockSignals(true);
        sessAutoPollCheck_->setChecked(false);
        sessAutoPollCheck_->blockSignals(prev);
    }

    core::R8BtCloseResult cr;
    if (session_) {
        cr = session_->closePanel();
    } else {
        cr.panelClosed = true;
        cr.amClosedEmitted = true;
        cr.requestsApplicationQuit = (currentPolicy() == core::R84S08S09Policy::FaithfulElfReplay);
        cr.legacyQuitOnCloseWitnessed = cr.requestsApplicationQuit;
    }
    lastCloseResult_ = cr;
    syncSessionSummaryUi();
    appendLog(QStringLiteral("[session] closed panelClosed=%1 requestsAppQuit=%2")
                  .arg(cr.panelClosed ? QStringLiteral("true") : QStringLiteral("false"))
                  .arg(cr.requestsApplicationQuit ? QStringLiteral("true") : QStringLiteral("false")));
    setStatus(cr.requestsApplicationQuit
                  ? QStringLiteral("Session closed (Replay witnessed S09-B1; GUI still refuses app quit!)")
                  : QStringLiteral("BT session closed safely (S09-B1: application NOT quit)"),
              false);
    emit panelSessionClosed(cr.requestsApplicationQuit);
    return cr;
}

// ---------------------------------------------------------------------------
// Offline JSON Loader & Exporters
// ---------------------------------------------------------------------------

bool R9D12BtRemotePanel::loadOfflineJsonFile(const QString &filePath) {
    QString text;
    QString err;
    if (!r9ReadBoundedUtf8File(filePath, text, 4u * 1024u * 1024u, &err)) {
        setStatus(QStringLiteral("Failed to read BT JSON file: %1").arg(err), true);
        return false;
    }
    return loadOfflineJsonText(text);
}

bool R9D12BtRemotePanel::loadOfflineJsonText(const QString &jsonText) {
    QJsonParseError parseErr;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonText.toUtf8(), &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        setStatus(QStringLiteral("Invalid BT JSON: %1").arg(parseErr.errorString()), true);
        return false;
    }
    const QJsonObject obj = doc.object();
    if (obj.contains(QStringLiteral("policy"))) {
        const QString p = obj.value(QStringLiteral("policy")).toString().trimmed().toLower();
        policyCombo_->setCurrentIndex(p == QStringLiteral("replay") ? 1 : 0);
    }

    if (obj.contains(QStringLiteral("hex"))) {
        subTabs_->setCurrentIndex(2);
        decHexEdit_->setPlainText(obj.value(QStringLiteral("hex")).toString());
        return decodeHexFrame(decHexEdit_->toPlainText(), -1) == 0;
    }
    if (obj.contains(QStringLiteral("opcode"))) {
        subTabs_->setCurrentIndex(1);
        encOpcodeCombo_->setCurrentIndex(std::max(0, std::min(3, obj.value(QStringLiteral("opcode")).toInt(0))));
        if (obj.contains(QStringLiteral("core_count"))) {
            const int c = std::max(1, obj.value(QStringLiteral("core_count")).toInt(4));
            encLogicalCoresSpin_->setValue(c);
            encPhysicalCoresSpin_->setValue(c);
        }
        if (obj.contains(QStringLiteral("vrm_rails"))) {
            encVrmRailsSpin_->setValue(std::max(0, std::min(32, obj.value(QStringLiteral("vrm_rails")).toInt(4))));
        }
        if (obj.contains(QStringLiteral("zero_freq")) && obj.value(QStringLiteral("zero_freq")).toBool(false)) {
            encFreqSpin_->setValue(0);
        }
        if (obj.contains(QStringLiteral("msr19c"))) {
            const QJsonValue v = obj.value(QStringLiteral("msr19c"));
            encMsr19cEdit_->setText(v.isString() ? v.toString() : formatHexUint32(static_cast<std::uint32_t>(v.toDouble())));
        }
        return encodeCurrentPacket() == 0;
    }
    if (obj.contains(QStringLiteral("discoverable_single")) || obj.contains(QStringLiteral("close_panel"))) {
        subTabs_->setCurrentIndex(3);
        if (obj.contains(QStringLiteral("discoverable_single"))) {
            sessDiscoverableSingleCheck_->setChecked(obj.value(QStringLiteral("discoverable_single")).toBool(false));
        }
        const int rc = initializeSession();
        if (rc != 0) return false;
        if (obj.value(QStringLiteral("close_panel")).toBool(false)) {
            closeSession();
        }
        return true;
    }
    refreshStatus();
    return true;
}

bool R9D12BtRemotePanel::exportResultsCsv(const QString &filePath) {
    QString err;
    const bool ok = r9SaveTextFileOrPrompt(
        this,
        QStringLiteral("Export BT Remote Results (CSV)"),
        QStringLiteral("CSV Files (*.csv)"),
        r9ExportTableToCsv(resultsTable_),
        filePath,
        suppressDialogs_,
        &err);
    setStatus(ok ? QStringLiteral("Exported BT results CSV")
                 : QStringLiteral("BT CSV export failed: %1").arg(err),
              !ok);
    return ok;
}

bool R9D12BtRemotePanel::exportResultsJson(const QString &filePath) {
    QString err;
    const bool ok = r9SaveTextFileOrPrompt(
        this,
        QStringLiteral("Export BT Remote Results (JSON)"),
        QStringLiteral("JSON Files (*.json)"),
        r9ExportTableToJson(resultsTable_),
        filePath,
        suppressDialogs_,
        &err);
    setStatus(ok ? QStringLiteral("Exported BT results JSON")
                 : QStringLiteral("BT JSON export failed: %1").arg(err),
              !ok);
    return ok;
}

// ---------------------------------------------------------------------------
// R9D12BtRemotePanel Slots
// ---------------------------------------------------------------------------

void R9D12BtRemotePanel::onRefreshStatusClicked() {
    refreshStatus();
}

void R9D12BtRemotePanel::onLoadJsonClicked() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) {
        setStatus(QStringLiteral("Use loadOfflineJsonFile(path) while dialogs are suppressed"), true);
        return;
    }
    const QString path = QFileDialog::getOpenFileName(
        this,
        QStringLiteral("Load BT Offline JSON"),
        QString(),
        QStringLiteral("JSON Files (*.json);;All Files (*)"));
    if (!path.isEmpty()) {
        loadOfflineJsonFile(path);
    }
}

void R9D12BtRemotePanel::onExportCsvClicked() {
    exportResultsCsv();
}

void R9D12BtRemotePanel::onExportJsonClicked() {
    exportResultsJson();
}

void R9D12BtRemotePanel::onEncodeClicked() {
    encodeCurrentPacket();
}

void R9D12BtRemotePanel::onCopyEncodedToDecodeClicked() {
    if (encHexView_ && decHexEdit_) {
        decHexEdit_->setPlainText(encHexView_->toPlainText());
        subTabs_->setCurrentIndex(2);
        setStatus(QStringLiteral("Copied encoded hex payload (%1 bytes) to Decoder")
                      .arg(static_cast<qulonglong>(lastEncodedFrame_.size())),
                  false);
    }
}

void R9D12BtRemotePanel::onDecodeClicked() {
    const int modeIdx = decOpcodeCombo_->currentIndex();
    decodeHexFrame(decHexEdit_->toPlainText(), modeIdx == 0 ? -1 : (modeIdx - 1));
}

void R9D12BtRemotePanel::onInitSessionClicked() {
    initializeSession();
}

void R9D12BtRemotePanel::onSwitchAdapterClicked() {
    switchSelectedAdapter(sessAdapterCombo_->currentIndex());
}

void R9D12BtRemotePanel::onStepTickClicked() {
    stepSessionTick();
}

void R9D12BtRemotePanel::onAutoPollToggled(bool checked) {
    if (!pollTimer_) return;
    if (checked) {
        if (!session_) {
            if (initializeSession() != 0) {
                const bool prev = sessAutoPollCheck_->blockSignals(true);
                sessAutoPollCheck_->setChecked(false);
                sessAutoPollCheck_->blockSignals(prev);
                return;
            }
            const bool prev = sessAutoPollCheck_->blockSignals(true);
            sessAutoPollCheck_->setChecked(true);
            sessAutoPollCheck_->blockSignals(prev);
        }
        pollTimer_->start();
    } else {
        pollTimer_->stop();
    }
}

void R9D12BtRemotePanel::onDiscoverPeerClicked() {
    core::R8BtServiceRecord svc;
    svc.deviceName = sessPeerNameEdit_->text().toStdString();
    svc.deviceAddress = sessPeerAddrEdit_->text().toStdString();
    svc.serviceName = core::kR84BtSdpServiceName;
    svc.serviceUuid = core::kR84BtServiceUuid;
    svc.rfcommPort = static_cast<std::uint16_t>(sessRfcommPortSpin_->value());
    injectDiscoveredService(svc);
}

void R9D12BtRemotePanel::onDispatchOpcodeClicked() {
    const std::uint16_t op = static_cast<std::uint16_t>(std::max(0, sessDispatchOpcodeCombo_->currentIndex()));
    dispatchClientRequestOpcode(op);
}

void R9D12BtRemotePanel::onOversizedTestClicked() {
    const std::vector<std::uint8_t> attack(core::kR84BtLegacyReadChunkBytes + 1u, 0x5au);
    injectRawIncomingFrame(attack);
}

void R9D12BtRemotePanel::onSocketErrorClicked() {
    simulateSocketError(QStringLiteral("Simulated RFCOMM link drop"));
}

void R9D12BtRemotePanel::onDisconnectPeerClicked() {
    disconnectActiveClient();
}

void R9D12BtRemotePanel::onCloseSessionClicked() {
    closeSession();
}

// ============================================================================
// Wave 3 Tab Mount Helper
// ============================================================================

void addR9D12Tabs(QTabWidget *tabs, const R9PanelLiveContext &ctx) {
    if (!tabs) return;
    tabs->addTab(new R9D12DbQueryPanel(ctx, tabs), QStringLiteral("DB Query & Silicon Eval"));
    tabs->addTab(new R9D12BtRemotePanel(ctx, tabs), QStringLiteral("BT Remote Control"));
}

} } // namespace octool::gui
