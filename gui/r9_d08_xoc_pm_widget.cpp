// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d08_xoc_pm_widget.h"

#include "core/board_panel_registry.h"
#include "core/bounded_json.h"

#include <QAbstractItemView>
#include <QCheckBox>
#include <QCloseEvent>
#include <QColor>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPointF>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSpinBox>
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
#include <exception>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace octool { namespace gui {

namespace {

using namespace octool::core;
using namespace octool::core::r84_s04b;

QString formatHex32Q(std::uint32_t v) {
    return QStringLiteral("0x%1").arg(static_cast<qulonglong>(v), 8, 16, QLatin1Char('0'));
}

QString formatHex16Q(std::uint16_t v) {
    return QStringLiteral("0x%1").arg(static_cast<qulonglong>(v), 4, 16, QLatin1Char('0'));
}

QString formatHex64Q(std::uint64_t v) {
    return QStringLiteral("0x%1").arg(static_cast<qulonglong>(v), 16, 16, QLatin1Char('0'));
}

QString formatQuirks(const ActionStatus &st) {
    if (st.quirksTriggered.empty()) return QStringLiteral("none");
    QStringList items;
    for (std::size_t i = 0; i < st.quirksTriggered.size(); ++i) {
        items.push_back(QString::fromStdString(st.quirksTriggered[i]));
    }
    return items.join(QStringLiteral(", "));
}

QTableWidget *makeReadOnlyTable(QWidget *parent,
                                const QString &objectName,
                                const QStringList &headers) {
    auto *table = new QTableWidget(0, headers.size(), parent);
    table->setObjectName(objectName);
    table->setHorizontalHeaderLabels(headers);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setAlternatingRowColors(true);
    table->verticalHeader()->setVisible(false);
    table->horizontalHeader()->setStretchLastSection(true);
    table->setMinimumHeight(140);
    return table;
}

void setTableCell(QTableWidget *table, int row, int col, const QString &text) {
    if (!table || row < 0 || col < 0 || col >= table->columnCount()) return;
    table->setItem(row, col, new QTableWidgetItem(text));
}

QWidget *wrapInScrollArea(QWidget *inner, QWidget *parent, const QString &objectName) {
    auto *scroll = new QScrollArea(parent);
    scroll->setObjectName(objectName);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidget(inner);
    return scroll;
}

// ---------------------------------------------------------------------------
// Null / Live-Fallback Adapters for r84_s04b Seams
// ---------------------------------------------------------------------------

class NullVrmController final : public R8VrmController {
public:
    R8VrmFamily family() const override { return R8VrmFamily::Unknown; }
    std::uint8_t address() const override { return 0u; }
    int setLoopOrPage(std::uint8_t) override { return -ENODEV; }
    R8VrmTransferResult readWord(std::uint16_t) override {
        R8VrmTransferResult r;
        r.error = -ENODEV;
        return r;
    }
    R8VrmTransferResult writeWord(std::uint16_t, std::uint16_t) override {
        R8VrmTransferResult r;
        r.error = -ENODEV;
        return r;
    }
    R8VrmTransferResult readDword(std::uint16_t) override {
        R8VrmTransferResult r;
        r.error = -ENODEV;
        return r;
    }
    R8VrmTransferResult writeDword(std::uint16_t, std::uint32_t) override {
        R8VrmTransferResult r;
        r.error = -ENODEV;
        return r;
    }
    R8VrmTransferResult disableOcp(unsigned) override {
        R8VrmTransferResult r;
        r.error = -ENODEV;
        return r;
    }
    R8VrmTransferResult writeSvidCmd(std::uint8_t, std::uint8_t, std::uint32_t) override {
        R8VrmTransferResult r;
        r.error = -ENODEV;
        return r;
    }
};

class NullSmbusTransport final : public R8SmbusI2cTransport {
public:
    R8BusProbeStatus probeAddress(std::uint8_t, R8BusStatus *diag) override {
        if (diag) {
            *diag = R8BusStatus();
            diag->error = -ENODEV;
        }
        return R8BusProbeStatus::BusError;
    }
    int readByte(std::uint8_t, std::uint8_t, std::uint8_t &out, R8BusStatus *diag) override {
        out = 0u;
        if (diag) diag->error = -ENODEV;
        return -ENODEV;
    }
    int writeByte(std::uint8_t, std::uint8_t, std::uint8_t, R8BusStatus *diag) override {
        if (diag) diag->error = -ENODEV;
        return -ENODEV;
    }
    int readWord(std::uint8_t, std::uint8_t, std::uint16_t &out, R8BusStatus *diag) override {
        out = 0u;
        if (diag) diag->error = -ENODEV;
        return -ENODEV;
    }
    int writeWord(std::uint8_t, std::uint8_t, std::uint16_t, R8BusStatus *diag) override {
        if (diag) diag->error = -ENODEV;
        return -ENODEV;
    }
    int readBlock(std::uint8_t, const std::uint8_t *, std::size_t,
                  std::uint8_t *, std::size_t, R8BusStatus *diag) override {
        if (diag) diag->error = -ENODEV;
        return -ENODEV;
    }
    int writeBlock(std::uint8_t, const std::uint8_t *, std::size_t,
                   const std::uint8_t *, std::size_t, R8BusStatus *diag) override {
        if (diag) diag->error = -ENODEV;
        return -ENODEV;
    }
    int resetController() override { return -ENODEV; }
};

const std::size_t kMaxProfileStoreBytes = 4u * 1024u * 1024u;

class QtProfileStore final : public ProfileStore {
public:
    int readBytes(const std::string &path, std::vector<std::uint8_t> &out) override {
        out.clear();
        if (path.empty()) return -EINVAL;
        QFile file(QString::fromUtf8(path.c_str(), static_cast<int>(path.size())));
        if (!file.open(QIODevice::ReadOnly)) return -ENOENT;
        const qint64 sz = file.size();
        if (sz > static_cast<qint64>(kMaxProfileStoreBytes)) return -EFBIG;
        const QByteArray bytes = file.read(static_cast<qint64>(kMaxProfileStoreBytes) + 1);
        file.close();
        if (static_cast<std::size_t>(bytes.size()) > kMaxProfileStoreBytes) return -EFBIG;
        out.assign(reinterpret_cast<const std::uint8_t *>(bytes.constData()),
                   reinterpret_cast<const std::uint8_t *>(bytes.constData()) + bytes.size());
        return 0;
    }

    int writeBytes(const std::string &path, const std::vector<std::uint8_t> &data) override {
        if (path.empty()) return -EINVAL;
        QFile file(QString::fromUtf8(path.c_str(), static_cast<int>(path.size())));
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return -EIO;
        const char *ptr = data.empty() ? "" : reinterpret_cast<const char *>(data.data());
        const qint64 written = file.write(ptr, static_cast<qint64>(data.size()));
        file.close();
        if (written != static_cast<qint64>(data.size())) return -EIO;
        return 0;
    }
};

class GuiPlatformEnv final : public PlatformEnv {
public:
    GuiPlatformEnv(const std::string &mobo, const std::string &brand)
        : mobo_(mobo), brand_(brand) {}

    std::string motherboardName() const override { return mobo_; }
    std::string cpuBrandString() const override { return brand_; }
    bool isProcessRunning(const std::string &) const override { return false; }
    bool findWindowByName(const std::string &) const override { return false; }
    int sendHotkeyF7() override { return -ENOTSUP; }

private:
    std::string mobo_;
    std::string brand_;
};

class LiveFallbackMemCfgSeam final : public PlatformMemCfgSeam {
public:
    LiveFallbackMemCfgSeam(R8LowLevelBus *bus,
                           const std::vector<CoreDescriptor> &cores,
                           double adcRail0Mv = 1150.0,
                           double adcRail1Mv = 1150.0,
                           ExecutionMode mode = ExecutionMode::SafeHardwareWrite)
        : bus_(bus),
          cores_(cores),
          adcRail0Mv_(adcRail0Mv),
          adcRail1Mv_(adcRail1Mv),
          mode_(mode) {}

    int setUfsMinMaxRatio(unsigned ccd, std::uint8_t minRatio, std::uint8_t maxRatio) override {
        if (!bus_) return -ENODEV;
        const int vrc = r8RequireIntelCpu(*bus_);
        if (vrc != 0) return vrc;
        const unsigned targetCpu = representativeCpuForCcd(cores_, ccd);
        return writeUfsMinMaxRatioMsr(*bus_, targetCpu, minRatio, maxRatio);
    }

    int setOcTurboRatioLimits(bool isECore, unsigned ccd,
                              const std::vector<std::uint8_t> &ratios) override {
        if (!bus_) return -ENODEV;
        if (ratios.empty()) return -EINVAL;
        const int vrc = r8RequireIntelCpu(*bus_);
        if (vrc != 0) return vrc;
        return writeNvlOcTurboRatioLimitsOcmb(*bus_, isECore, ccd, ratios, mode_);
    }

    bool ccdRepresentativePhysId(unsigned ccd, std::uint32_t &physIdOut) const override {
        if (cores_.empty()) {
            physIdOut = 0u;
            return false;
        }
        physIdOut = representativePhysIdForCcd(cores_, ccd);
        return true;
    }

    int maxOutAllLimits() override {
        if (!bus_) return -ENODEV;
        const int vrc = r8RequireIntelCpu(*bus_);
        if (vrc != 0) return vrc;
        return bus_->msrWrite(0u, kMsrPkgPowerLimit, 0x00007fff00007fffULL);
    }

    int readPm1Telemetry(std::vector<double> &valuesOut) override {
        valuesOut.clear();
        if (!bus_) return -ENODEV;
        const int vrc = r8RequireIntelCpu(*bus_);
        if (vrc != 0) return vrc;
        std::uint64_t pkgEnergy = 0ULL;
        std::uint64_t pkgPowerLimit = 0ULL;
        std::uint64_t uncoreLimit = 0ULL;
        std::uint64_t therm = 0ULL;
        if (bus_->msrRead(0u, kMsrPkgEnergyStatus, pkgEnergy) != 0) pkgEnergy = 0ULL;
        if (bus_->msrRead(0u, kMsrPkgPowerLimit, pkgPowerLimit) != 0) pkgPowerLimit = 0ULL;
        if (bus_->msrRead(0u, kMsrUncoreRatioLimit, uncoreLimit) != 0) uncoreLimit = 0ULL;
        if (bus_->msrRead(0u, kMsrThermStatus, therm) != 0) therm = 0ULL;
        valuesOut.push_back(static_cast<double>(pkgEnergy & 0xffffffffULL));
        valuesOut.push_back(static_cast<double>(pkgPowerLimit & 0x7fffULL));
        valuesOut.push_back(static_cast<double>(uncoreLimit & 0x7fULL));
        valuesOut.push_back(static_cast<double>((therm >> 16) & 0x7fULL));
        return 0;
    }

    int readNvlAdcRailMv(unsigned railIndex, double &mvOut) override {
        mvOut = (railIndex == 0u) ? adcRail0Mv_ : adcRail1Mv_;
        if (bus_) {
            unsigned probeCpu = 0u;
            for (std::size_t i = 0; i < cores_.size(); ++i) {
                if (cores_[i].ccd == railIndex) {
                    probeCpu = cores_[i].cpuIndex;
                    break;
                }
            }
            double freq = 0.0;
            int vid = 0;
            if (rdCorePllRatioVoltageNew(*bus_, probeCpu, freq, vid) == 0 && vid > 0) {
                mvOut = static_cast<double>(vid);
            }
        }
        return 0;
    }

    int readNvlAdcVftMv(std::vector<double> &perCoreMvOut) override {
        perCoreMvOut.clear();
        for (std::size_t i = 0; i < cores_.size(); ++i) {
            double mv = (cores_[i].ccd == 0u) ? adcRail0Mv_ : adcRail1Mv_;
            if (bus_) {
                double freq = 0.0;
                int vid = 0;
                if (rdCorePllRatioVoltageNew(*bus_, cores_[i].cpuIndex, freq, vid) == 0 &&
                    vid > 0) {
                    mv = static_cast<double>(vid);
                }
            }
            perCoreMvOut.push_back(mv);
        }
        return 0;
    }

    int printGnrReportSections(
        std::vector<std::pair<std::string, std::string> > &sectionsOut) override {
        sectionsOut.clear();
        const bool intelLiveBus = (bus_ != nullptr && r8RequireIntelCpu(*bus_) == 0);
        const auto &names = IntelReportUiTool::gnrSpReportSectionNames();
        for (std::size_t i = 0; i < names.size(); ++i) {
            std::string body = "offline";
            if (intelLiveBus) {
                std::uint64_t val = 0ULL;
                const std::uint32_t probeMsr = (i == 0u) ? kMsrUcodeRev
                                             : (i == 2u) ? kMsrUncoreRatioLimit
                                             : (i == 3u) ? kMsrPkgPowerLimit
                                                         : kMsrPerfStatus;
                if (bus_->msrRead(0u, probeMsr, val) == 0) {
                    body = "msr=" + formatHex32Q(probeMsr).toStdString() +
                           " val=" + formatHex64Q(val).toStdString();
                } else {
                    body = "unavailable";
                }
            }
            sectionsOut.push_back(std::make_pair(std::string(names[i]), body));
        }
        return 0;
    }

private:
    R8LowLevelBus *bus_;
    std::vector<CoreDescriptor> cores_;
    double adcRail0Mv_;
    double adcRail1Mv_;
    ExecutionMode mode_;
};

// Bridges the r84_s04b millivolt contract (readWord/writeWord on kVrmRegVcoreMv=0x0021
// and kVrmRegAuxMv=0x0022) onto live R8VrmController implementations with proper
// VID encoding/decoding and R8EcArbitrationGuard (NEVER passes raw mV integers as VID!).
class D08LiveVrmAdapter final : public R8VrmController {
public:
    D08LiveVrmAdapter(std::unique_ptr<R8VrmController> inner,
                      R8EcTransport *ec,
                      bool usesEcArb,
                      R8ExecutionMode mode = R8ExecutionMode::SafeHardwareWrite)
        : inner_(std::move(inner)),
          ec_(ec),
          usesEcArb_(usesEcArb),
          mode_(mode),
          loop_(0u) {}

    R8VrmFamily family() const override {
        return inner_ ? inner_->family() : R8VrmFamily::Unknown;
    }

    std::uint8_t address() const override {
        return inner_ ? inner_->address() : 0u;
    }

    int setLoopOrPage(std::uint8_t pageOrLoop) override {
        if (!inner_) return -ENODEV;
        loop_ = pageOrLoop;
        const R8VrmFamily fam = inner_->family();
        if (fam == R8VrmFamily::Vrm3701 || fam == R8VrmFamily::Vrm2825) {
            return (pageOrLoop <= 3u) ? 0 : -EINVAL;
        }
        return inner_->setLoopOrPage(pageOrLoop);
    }

    R8VrmTransferResult readWord(std::uint16_t reg) override {
        R8VrmTransferResult res;
        if (!inner_) {
            res.error = -ENODEV;
            return res;
        }
        const R8VrmFamily fam = inner_->family();
        const bool isMvReg = (reg == kVrmRegVcoreMv || reg == kVrmRegAuxMv);
        const unsigned rail = (reg == kVrmRegAuxMv) ? 2u : (static_cast<unsigned>(loop_) + 1u);

        if (isMvReg) {
            if (fam == R8VrmFamily::Vrm3701) {
                auto *v = static_cast<R8Vrm3701 *>(inner_.get());
                res = v->readVcore(rail);
                if (res.error == 0) {
                    res.rawValue = scaledMvToUint32(res.scaledValue);
                }
                return res;
            }
            if (fam == R8VrmFamily::Vrm2825) {
                auto *v = static_cast<R8Vrm2825 *>(inner_.get());
                res = v->readVcore(rail);
                if (res.error == 0) {
                    res.rawValue = scaledMvToUint32(res.scaledValue);
                }
                return res;
            }
            if (fam == R8VrmFamily::Vrm2901) {
                auto *v = static_cast<R8Vrm2901 *>(inner_.get());
                res = v->readVcore(rail);
                if (res.error == 0) {
                    res.rawValue = scaledMvToUint32(res.scaledValue);
                }
                return res;
            }
            // Vrm1356 / Vrm2308: acquire EC arbitration, select page, read PMBus 0x21 VID,
            // decode Intel VR13/14 5 mV VID (245 + 5 * code) into mV!
            R8EcArbitrationGuard guard(usesEcArb_ ? ec_ : nullptr, &res.resumeError);
            if (guard.acquireError() != 0) {
                res.error = guard.acquireError();
                return res;
            }
            const std::uint8_t page = (reg == kVrmRegAuxMv) ? 1u : loop_;
            res.error = inner_->setLoopOrPage(page);
            if (res.error == 0) {
                res = inner_->readWord(kVrmRegVcoreMv);
                if (res.error == 0) {
                    const std::uint32_t code = res.rawValue & 0xffffu;
                    const double mv = (code == 0u) ? 0.0 : static_cast<double>(245 + 5 * static_cast<int>(code));
                    res.scaledValue = mv;
                    res.rawValue = scaledMvToUint32(mv);
                }
            }
            const int relRc = guard.release();
            if (res.resumeError == 0 && relRc != 0) res.resumeError = relRc;
            if (res.error == 0 && res.resumeError != 0) res.error = res.resumeError;
            return res;
        }

        R8EcArbitrationGuard guard(usesEcArb_ ? ec_ : nullptr, &res.resumeError);
        if (guard.acquireError() != 0) {
            res.error = guard.acquireError();
            return res;
        }
        res = inner_->readWord(reg);
        const int relRc = guard.release();
        if (res.resumeError == 0 && relRc != 0) res.resumeError = relRc;
        if (res.error == 0 && res.resumeError != 0) res.error = res.resumeError;
        return res;
    }

    R8VrmTransferResult writeWord(std::uint16_t reg, std::uint16_t value) override {
        R8VrmTransferResult res;
        if (!inner_) {
            res.error = -ENODEV;
            return res;
        }
        const R8VrmFamily fam = inner_->family();
        const bool isMvReg = (reg == kVrmRegVcoreMv || reg == kVrmRegAuxMv);
        const unsigned rail = (reg == kVrmRegAuxMv) ? 2u : (static_cast<unsigned>(loop_) + 1u);

        if (isMvReg) {
            const int mv = static_cast<int>(value);
            if (fam == R8VrmFamily::Vrm3701) {
                auto *v = static_cast<R8Vrm3701 *>(inner_.get());
                return v->writeVcore(rail, mv);
            }
            if (fam == R8VrmFamily::Vrm2825) {
                auto *v = static_cast<R8Vrm2825 *>(inner_.get());
                return v->writeVcore(rail, mv);
            }
            if (fam == R8VrmFamily::Vrm2901) {
                auto *v = static_cast<R8Vrm2901 *>(inner_.get());
                return v->writeVcore(rail, mv);
            }
            // Vrm1356 / Vrm2308: encode mV into Intel VR13/14 5 mV VID code (NEVER raw mV!)
            // under R8EcArbitrationGuard before writing PMBus 0x21.
            if (mode_ == R8ExecutionMode::SafeHardwareWrite && mv != 0 && (mv < 250 || mv > 3000)) {
                res.error = -EINVAL;
                return res;
            }
            const std::uint16_t vidCode =
                (mv <= 245) ? static_cast<std::uint16_t>(0u)
                            : static_cast<std::uint16_t>((mv - 245) / 5);
            R8EcArbitrationGuard guard(usesEcArb_ ? ec_ : nullptr, &res.resumeError);
            if (guard.acquireError() != 0) {
                res.error = guard.acquireError();
                return res;
            }
            const std::uint8_t page = (reg == kVrmRegAuxMv) ? 1u : loop_;
            res.error = inner_->setLoopOrPage(page);
            if (res.error == 0) {
                res = inner_->writeWord(kVrmRegVcoreMv, vidCode);
                if (res.error == 0) {
                    res.scaledValue = (vidCode == 0u) ? 0.0
                                                      : static_cast<double>(245 + 5 * static_cast<int>(vidCode));
                }
            }
            const int relRc = guard.release();
            if (res.resumeError == 0 && relRc != 0) res.resumeError = relRc;
            if (res.error == 0 && res.resumeError != 0) res.error = res.resumeError;
            return res;
        }

        R8EcArbitrationGuard guard(usesEcArb_ ? ec_ : nullptr, &res.resumeError);
        if (guard.acquireError() != 0) {
            res.error = guard.acquireError();
            return res;
        }
        res = inner_->writeWord(reg, value);
        const int relRc = guard.release();
        if (res.resumeError == 0 && relRc != 0) res.resumeError = relRc;
        if (res.error == 0 && res.resumeError != 0) res.error = res.resumeError;
        return res;
    }

    R8VrmTransferResult readDword(std::uint16_t reg) override {
        R8VrmTransferResult res;
        if (!inner_) { res.error = -ENODEV; return res; }
        return inner_->readDword(reg);
    }

    R8VrmTransferResult writeDword(std::uint16_t reg, std::uint32_t value) override {
        R8VrmTransferResult res;
        if (!inner_) { res.error = -ENODEV; return res; }
        return inner_->writeDword(reg, value);
    }

    R8VrmTransferResult disableOcp(unsigned channel) override {
        R8VrmTransferResult res;
        if (!inner_) { res.error = -ENODEV; return res; }
        return inner_->disableOcp(channel);
    }

    R8VrmTransferResult writeSvidCmd(std::uint8_t page,
                                     std::uint8_t cmd,
                                     std::uint32_t data) override {
        R8VrmTransferResult res;
        if (!inner_) { res.error = -ENODEV; return res; }
        return inner_->writeSvidCmd(page, cmd, data);
    }

private:
    static std::uint32_t scaledMvToUint32(double mv) {
        if (!std::isfinite(mv) || mv <= 0.0) return 0u;
        const long long rounded = std::llround(mv);
        if (rounded <= 0) return 0u;
        if (rounded > 65535) return 65535u;
        return static_cast<std::uint32_t>(rounded);
    }

    std::unique_ptr<R8VrmController> inner_;
    R8EcTransport *ec_;
    bool usesEcArb_;
    R8ExecutionMode mode_;
    std::uint8_t loop_;
};

// Bridges ctx.transports.igcl (R8IgclBackend) into r84_s04b::IgclAdapter for ArcOcTool.
// Read-only telemetry (init/enumerate/refresh/close) routes cleanly to R8IgclBackend;
// write apply returns kCtlResultGenericUnknown on read-only Linux DRM sysfs fallback.
class R8IgclToS04bAdapter final : public IgclAdapter {
public:
    explicit R8IgclToS04bAdapter(std::shared_ptr<R8IgclBackend> backend)
        : backend_(std::move(backend)),
          opened_(false),
          primaryIndex_(0u) {}

    ~R8IgclToS04bAdapter() override { close(); }

    std::uint32_t init() override {
        opened_ = false;
        primaryIndex_ = 0u;
        if (!backend_) return kCtlResultErrorLoad;
        std::uint32_t ctlRc = kCtlResultErrorLoad;
        const int rc = backend_->init(ctlRc);
        if (rc != 0 || ctlRc != kCtlResultSuccess) {
            return (ctlRc != kCtlResultSuccess) ? ctlRc : kCtlResultErrorLoad;
        }
        opened_ = true;
        return kCtlResultSuccess;
    }

    std::uint32_t enumerateAndWaive(std::uint32_t &adapterCount) override {
        adapterCount = 0u;
        if (!opened_ || !backend_) return kCtlResultGenericUnknown;
        std::vector<R8ArcAdapterInfo> adapters;
        if (backend_->enumerateAdapters(adapters) != 0) return kCtlResultGenericUnknown;
        bool foundGfx = false;
        for (std::size_t i = 0; i < adapters.size(); ++i) {
            if (adapters[i].deviceType == 1u) {
                if (!foundGfx) {
                    primaryIndex_ = adapters[i].index;
                    foundGfx = true;
                }
                ++adapterCount;
            }
        }
        if (adapterCount == 0u && !adapters.empty()) {
            primaryIndex_ = adapters[0].index;
            adapterCount = static_cast<std::uint32_t>(adapters.size());
        }
        if (adapterCount == 0u) return kCtlResultGenericUnknown;
        (void)backend_->setOverclockWaiver(primaryIndex_);
        return kCtlResultSuccess;
    }

    std::uint32_t getProperties(IgclOcProps &out) override {
        out = IgclOcProps();
        if (!opened_ || !backend_) return kCtlResultGenericUnknown;
        // Linux DRM sysfs fallback exposes read-only telemetry; writable IGCL OC requires libigcl.
        out.supported = false;
        return kCtlResultSuccess;
    }

    std::uint32_t getState(IgclOcState &out) override {
        out = IgclOcState();
        if (!opened_ || !backend_) return kCtlResultGenericUnknown;
        R8ArcTelemetrySnapshot snap;
        if (backend_->readTelemetrySample(primaryIndex_, snap) != 0) {
            return kCtlResultGenericUnknown;
        }
        out.lockFreqMhz = snap.power.gpuFreqMhz;
        out.lockVoltV = snap.power.gpuVoltageV;
        out.lockVoltMvScaled = snap.power.gpuVoltageV * 1000.0;
        out.tempLimitC = snap.power.gpuTempC;
        if (!snap.powerDomains.empty()) {
            out.powerLimitMwScaled = snap.powerDomains[0].pl1Mw;
            out.powerLimitW = snap.powerDomains[0].pl1Mw / 1000.0;
        }
        return kCtlResultSuccess;
    }

    std::uint32_t applyState(const IgclOcState &, bool) override {
        // Linux DRM sysfs fallback is strictly read-only; writable OC requires a full IGCL adapter.
        return kCtlResultGenericUnknown;
    }

    void close() override {
        if (backend_ && opened_) {
            backend_->close();
        }
        opened_ = false;
    }

private:
    std::shared_ptr<R8IgclBackend> backend_;
    bool opened_;
    std::uint32_t primaryIndex_;
};

struct TabActionMapping {
    int tabIndex;
    const char *defaultBoard;
    const char *defaultAction;
};

const TabActionMapping kTabDefaultActions[R9D08XocPmToolsPanel::TabCount] = {
    {R9D08XocPmToolsPanel::TabAdlXoc,      "z790",   "adl_xoc"},
    {R9D08XocPmToolsPanel::TabArlXoc,      "arl",    "arl_xoc"},
    {R9D08XocPmToolsPanel::TabGnrXoc,      "global", "gnr_xoc"},
    {R9D08XocPmToolsPanel::TabNvlXoc,      "nvl",    "nvl_xoc"},
    {R9D08XocPmToolsPanel::TabPm0,         "global", "intel_pm0"},
    {R9D08XocPmToolsPanel::TabPm2,         "global", "intel_pm2"},
    {R9D08XocPmToolsPanel::TabPm3,         "nvl",    "intel_pm3"},
    {R9D08XocPmToolsPanel::TabPerfBias,    "global", "intel_perfbias"},
    {R9D08XocPmToolsPanel::TabArcOc,       "global", "arc_oc"},
    {R9D08XocPmToolsPanel::TabHgs,         "global", "intel_hgs"},
    {R9D08XocPmToolsPanel::TabPerfMetrics, "global", "intel_perf_metric"},
    {R9D08XocPmToolsPanel::TabHedtTools,   "global", "intel_hedt_window"}
};

int tabIndexForS04bAction(const std::string &action) {
    if (action == "adl_xoc") return R9D08XocPmToolsPanel::TabAdlXoc;
    if (action == "arl_xoc") return R9D08XocPmToolsPanel::TabArlXoc;
    if (action == "gnr_xoc") return R9D08XocPmToolsPanel::TabGnrXoc;
    if (action == "nvl_xoc") return R9D08XocPmToolsPanel::TabNvlXoc;
    if (action == "intel_pm0") return R9D08XocPmToolsPanel::TabPm0;
    if (action == "intel_pm2") return R9D08XocPmToolsPanel::TabPm2;
    if (action == "intel_pm3") return R9D08XocPmToolsPanel::TabPm3;
    if (action == "intel_perfbias" || action == "arl_perf_bias" || action == "gnr_sp_perf_bias") {
        return R9D08XocPmToolsPanel::TabPerfBias;
    }
    if (action == "arc_oc") return R9D08XocPmToolsPanel::TabArcOc;
    if (action == "intel_hgs") return R9D08XocPmToolsPanel::TabHgs;
    if (action == "intel_perf_metric") return R9D08XocPmToolsPanel::TabPerfMetrics;
    if (action == "intel_hedt_window" || action == "freq_valid" || action == "intel_report_ui") {
        return R9D08XocPmToolsPanel::TabHedtTools;
    }
    return -1;
}

const PanelAction *findS04bActionRelaxed(const std::string &board, const std::string &action) {
    const PanelActionTable table = r84S04bActions();
    if (!board.empty()) {
        if (const PanelAction *exact = findPanelActionInTable(table, board, action)) {
            return exact;
        }
    }
    for (std::size_t i = 0; i < table.count; ++i) {
        if (table.entries[i].name && action == table.entries[i].name) {
            return &table.entries[i];
        }
    }
    return nullptr;
}

} // namespace

// ============================================================================
// R9D08XocPmToolsPanel -- Construction & Lifecycle (ZERO Hardware/Timer I/O)
// ============================================================================

R9D08XocPmToolsPanel::R9D08XocPmToolsPanel(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      suppressDialogs_(ctx.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")),
      defaultConfirmWhenSuppressed_(true),
      confirmHook_(),
      lastError_(0),
      hasCustomCores_(false),
      customCores_(),
      vrmPrimaryOverride_(),
      vrmAuxOverride_(),
      memCfgOverride_(),
      igclOverride_(),
      igclCachedBridge_(),
      platformEnvOverride_(),
      profileStoreOverride_(),
      adlCtl_(),
      arlCtl_(),
      gnrCtl_(),
      nvlCtl_(),
      pm0Mon_(),
      pm2Worker1_(),
      pm2Worker2_(),
      pm2Mon_(),
      pm3Worker1_(),
      pm3Worker2_(),
      pm3Mon_(),
      perfMetricTool_(),
      freqValidTool_(),
      arcOcTool_(),
      transportBadge_(nullptr),
      execModeCombo_(nullptr),
      baseCpuSpin_(nullptr),
      pCoreCountSpin_(nullptr),
      eCoreCountSpin_(nullptr),
      tabs_(nullptr),
      statusBanner_(nullptr),
      adlRiskyCheck_(nullptr),
      adlCore0TempSpin_(nullptr),
      adlVcoreSpin_(nullptr),
      adlApplyVcoreCheck_(nullptr),
      adlVrm2940Spin_(nullptr),
      adlApplyVrm2940Check_(nullptr),
      adlIvrSaSpin_(nullptr),
      adlApplyIvrSaCheck_(nullptr),
      adlIvrL2Spin_(nullptr),
      adlApplyIvrL2Check_(nullptr),
      adlPRatioSpin_(nullptr),
      adlERatioSpin_(nullptr),
      adlRingRatioSpin_(nullptr),
      adlLoadApplyCheck_(nullptr),
      adlTable_(nullptr),
      arlVcoreEdit_(nullptr),
      arlPCoreVEdit_(nullptr),
      arlECoreVEdit_(nullptr),
      arlV1p8Edit_(nullptr),
      arlRingVEdit_(nullptr),
      arlPRatioSpin_(nullptr),
      arlERatioSpin_(nullptr),
      arlRingRatioSpin_(nullptr),
      arlGranularStepLabel_(nullptr),
      arlTable_(nullptr),
      gnrVcoreSpin_(nullptr),
      gnrApplyVcoreCheck_(nullptr),
      gnrPerCoreSpin_(nullptr),
      gnrApplyPerCoreCheck_(nullptr),
      gnrRingVSpin_(nullptr),
      gnrApplyRingVCheck_(nullptr),
      gnrCcdCountSpin_(nullptr),
      gnrOptScaleSpin_(nullptr),
      gnrMaxVoltSpin_(nullptr),
      gnrMaxFreqSpin_(nullptr),
      gnrMinFreqSpin_(nullptr),
      gnrLowThreshSpin_(nullptr),
      gnrMidThreshSpin_(nullptr),
      gnrXocEmitLabel_(nullptr),
      gnrCurveWidget_(nullptr),
      gnrTable_(nullptr),
      nvlCheckVrmCombo_(nullptr),
      nvlCcdCountSpin_(nullptr),
      nvlVcoreEdit_(nullptr),
      nvlPCoreVEdit_(nullptr),
      nvlECoreVEdit_(nullptr),
      nvlV1p8Edit_(nullptr),
      nvlRingVEdit_(nullptr),
      nvlPRatioSpin_(nullptr),
      nvlERatioSpin_(nullptr),
      nvlRingRatioSpin_(nullptr),
      nvlVrmIdLabel_(nullptr),
      nvlLabel14Readout_(nullptr),
      nvlStepdownLabel_(nullptr),
      nvlTable_(nullptr),
      pm0IsArlCheck_(nullptr),
      pm0BclkSpin_(nullptr),
      pm0TccSpin_(nullptr),
      pm0EnergyUnitSpin_(nullptr),
      pm0PollBtn_(nullptr),
      pm0SummaryLabel_(nullptr),
      pm0Table_(nullptr),
      pm0Timer_(nullptr),
      pm2BclkSpin_(nullptr),
      pm2TccSpin_(nullptr),
      pm2MaxPollsSpin_(nullptr),
      pm2PollBtn_(nullptr),
      pm2SummaryLabel_(nullptr),
      pm2Table_(nullptr),
      pm2Timer_(nullptr),
      pm3MoboEdit_(nullptr),
      pm3UseAdcCheck_(nullptr),
      pm3BclkSpin_(nullptr),
      pm3TccSpin_(nullptr),
      pm3CcdCountSpin_(nullptr),
      pm3PollBtn_(nullptr),
      pm3SummaryLabel_(nullptr),
      pm3Table_(nullptr),
      pm3Timer_(nullptr),
      pbIntelEnableCheck_(nullptr),
      pbIntelStateLabel_(nullptr),
      pbArlPresetCombo_(nullptr),
      pbGnrPresetCombo_(nullptr),
      pbTable_(nullptr),
      arcFreqOffsetSpin_(nullptr),
      arcVoltOffsetSpin_(nullptr),
      arcLockFreqSpin_(nullptr),
      arcLockVoltSpin_(nullptr),
      arcPowerLimitSpin_(nullptr),
      arcTempLimitSpin_(nullptr),
      arcUseLockCheck_(nullptr),
      arcSummaryLabel_(nullptr),
      arcTable_(nullptr),
      hgsRowSpin_(nullptr),
      hgsClassSpin_(nullptr),
      hgsMaxPollsSpin_(nullptr),
      hgsPerfValSpin_(nullptr),
      hgsEeValSpin_(nullptr),
      hgsPerfNoOvCheck_(nullptr),
      hgsEeNoOvCheck_(nullptr),
      hgsSupportLabel_(nullptr),
      hgsTable_(nullptr),
      perfMetricPollBtn_(nullptr),
      perfMetricSummaryLabel_(nullptr),
      perfMetricTable_(nullptr),
      perfMetricTimer_(nullptr),
      hedtTargetMvSpin_(nullptr),
      hedtSkewModeCombo_(nullptr),
      hedtBaseRatioSpin_(nullptr),
      hedtPctWorstSpin_(nullptr),
      fvTargetCpuSpin_(nullptr),
      fvBaseRatioSpin_(nullptr),
      fvValidRatioSpin_(nullptr),
      fvHybridCheck_(nullptr),
      fvWindowNameEdit_(nullptr),
      fvRestoreRingDbCheck_(nullptr),
      repCpuBrandEdit_(nullptr),
      repMoboEdit_(nullptr),
      repGnrSpCheck_(nullptr),
      repVrVoltLimitSpin_(nullptr),
      repPl1MaxedCheck_(nullptr),
      repPl2MaxedCheck_(nullptr),
      repTauMaxedCheck_(nullptr),
      repIccmaxDisCheck_(nullptr),
      repIccmaxMaxedCheck_(nullptr),
      repHgsEnCheck_(nullptr),
      repRthDisCheck_(nullptr),
      repDynMemCheck_(nullptr),
      repVrIccMaxedCheck_(nullptr),
      repVrFastIccMaxedCheck_(nullptr),
      repVrTdcEnCheck_(nullptr),
      repPppOverrideCheck_(nullptr),
      repEeTurboDisCheck_(nullptr),
      repRingEeDisCheck_(nullptr),
      repIaCepDisCheck_(nullptr),
      launchPlatformCombo_(nullptr),
      repTextView_(nullptr),
      hedtTable_(nullptr),
      lastReportText_() {
    setObjectName(QStringLiteral("r9D08XocPmToolsPanel"));
    setWindowTitle(QStringLiteral("Intel XOC, PM0/2/3, PerfBias, ARC OC & HEDT Tools (D08)"));

    // Initialize purely in-memory default XOC states (ZERO hardware I/O)
    AdlXocProfile adlInit;
    adlInit.vcoreMv = 1300;
    adlInit.vrm2940Mv = 1800;
    adlInit.ivrSaMv = 1200;
    adlInit.ivrL2Mv = 1150;
    adlInit.pRatio = 55;
    adlInit.eRatio = 42;
    adlInit.ringRatio = 45;
    adlCtl_.setState(adlInit);

    ArlXocProfile arlInit;
    arlInit.vcoreMv = 1250;
    arlInit.pcoreMv = 1300;
    arlInit.ecoreMv = 1150;
    arlInit.ringMv = 1200;
    arlInit.ec1p8Mv = 1800;
    arlInit.pRatio = 55.0;
    arlInit.eRatio = 44.0;
    arlInit.ringRatio = 40;
    arlCtl_.setState(arlInit);

    NvlXocProfile nvlInit;
    nvlInit.vcoreMv = 1300;
    nvlInit.pcoreMv = 1300;
    nvlInit.ecoreMv = 1150;
    nvlInit.ringMv = 1180;
    nvlInit.ec1p8Mv = 1800;
    nvlInit.pRatio = 54.0;
    nvlInit.eRatio = 44.0;
    nvlInit.ringRatio = 40;
    nvlCtl_.setState(nvlInit);

    auto *rootLayout = new QVBoxLayout(this);
    rootLayout->setContentsMargins(6, 6, 6, 6);
    rootLayout->setSpacing(6);

    // --- Shared Top Toolbar ---
    auto *topRow = new QHBoxLayout();
    transportBadge_ = new QLabel(this);
    transportBadge_->setObjectName(QStringLiteral("d08TransportBadge"));
    topRow->addWidget(transportBadge_, 1);

    topRow->addWidget(new QLabel(QStringLiteral("Mode:"), this));
    execModeCombo_ = new QComboBox(this);
    execModeCombo_->setObjectName(QStringLiteral("d08ExecModeCombo"));
    execModeCombo_->addItem(QStringLiteral("SafeHardwareWrite"));
    execModeCombo_->addItem(QStringLiteral("FaithfulElfReplay"));
    topRow->addWidget(execModeCombo_);

    topRow->addWidget(new QLabel(QStringLiteral("CPU0:"), this));
    baseCpuSpin_ = new QSpinBox(this);
    baseCpuSpin_->setObjectName(QStringLiteral("d08BaseCpuSpin"));
    baseCpuSpin_->setRange(0, 511);
    baseCpuSpin_->setValue(static_cast<int>(ctx_.initialCpu));
    topRow->addWidget(baseCpuSpin_);

    topRow->addWidget(new QLabel(QStringLiteral("P-Cores:"), this));
    pCoreCountSpin_ = new QSpinBox(this);
    pCoreCountSpin_->setObjectName(QStringLiteral("d08PCoreCountSpin"));
    pCoreCountSpin_->setRange(1, 128);
    pCoreCountSpin_->setValue(4);
    topRow->addWidget(pCoreCountSpin_);

    topRow->addWidget(new QLabel(QStringLiteral("E-Cores:"), this));
    eCoreCountSpin_ = new QSpinBox(this);
    eCoreCountSpin_->setObjectName(QStringLiteral("d08ECoreCountSpin"));
    eCoreCountSpin_->setRange(0, 128);
    eCoreCountSpin_->setValue(4);
    topRow->addWidget(eCoreCountSpin_);

    auto *loadCapBtn = new QPushButton(QStringLiteral("Load Capture JSON"), this);
    loadCapBtn->setObjectName(QStringLiteral("d08LoadCaptureBtn"));
    connect(loadCapBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onLoadOfflineCaptureClicked);
    topRow->addWidget(loadCapBtn);

    auto *exportCsvBtn = new QPushButton(QStringLiteral("Export CSV"), this);
    exportCsvBtn->setObjectName(QStringLiteral("d08ExportCsvBtn"));
    connect(exportCsvBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onExportCsvClicked);
    topRow->addWidget(exportCsvBtn);

    auto *exportJsonBtn = new QPushButton(QStringLiteral("Export JSON"), this);
    exportJsonBtn->setObjectName(QStringLiteral("d08ExportJsonBtn"));
    connect(exportJsonBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onExportJsonClicked);
    topRow->addWidget(exportJsonBtn);

    rootLayout->addLayout(topRow);

    // --- 12-Subcommand Tab Workbench (1:1 Parity with `r9-intel-xoc-pm`) ---
    tabs_ = new QTabWidget(this);
    tabs_->setObjectName(QStringLiteral("r9D08Tabs"));
    tabs_->addTab(buildAdlXocTab(), QStringLiteral("ADL XOC"));
    tabs_->addTab(buildArlXocTab(), QStringLiteral("ARL XOC"));
    tabs_->addTab(buildGnrXocTab(), QStringLiteral("GNR XOC"));
    tabs_->addTab(buildNvlXocTab(), QStringLiteral("NVL XOC"));
    tabs_->addTab(buildPm0Tab(), QStringLiteral("PM0"));
    tabs_->addTab(buildPm2Tab(), QStringLiteral("PM2 GNR"));
    tabs_->addTab(buildPm3Tab(), QStringLiteral("PM3 NVL"));
    tabs_->addTab(buildPerfBiasTab(), QStringLiteral("PerfBias"));
    tabs_->addTab(buildArcOcTab(), QStringLiteral("ARC OC"));
    tabs_->addTab(buildHgsTab(), QStringLiteral("HGS"));
    tabs_->addTab(buildPerfMetricsTab(), QStringLiteral("PerfMetrics"));
    tabs_->addTab(buildHedtToolsTab(), QStringLiteral("HEDT Tools"));
    rootLayout->addWidget(tabs_, 1);

    // --- Shared Status Banner ---
    statusBanner_ = r9MakeStatusBanner(
        this,
        QStringLiteral("d08StatusBanner"),
        QStringLiteral("D08 Intel XOC & PM ready (no hardware accessed during construction)."));
    rootLayout->addWidget(statusBanner_);

    // Wire GNR xoc_set() callback
    gnrCtl_.setXocSetCallback([this]() {
        if (gnrXocEmitLabel_) {
            gnrXocEmitLabel_->setText(
                QStringLiteral("xoc_set() emissions: %1").arg(gnrCtl_.xocSetEmitCount()));
        }
    });

    // Optional live polling timers -- strictly OFF by default!
    pm0Timer_ = new QTimer(this);
    pm0Timer_->setInterval(static_cast<int>(IntelPm0Monitor::kPollIntervalMs));
    connect(pm0Timer_, &QTimer::timeout, this, &R9D08XocPmToolsPanel::onPm0SampleTick);

    pm2Timer_ = new QTimer(this);
    pm2Timer_->setInterval(1000);
    connect(pm2Timer_, &QTimer::timeout, this, &R9D08XocPmToolsPanel::onPm2SampleTick);

    pm3Timer_ = new QTimer(this);
    pm3Timer_->setInterval(1000);
    connect(pm3Timer_, &QTimer::timeout, this, &R9D08XocPmToolsPanel::onPm3SampleTick);

    perfMetricTimer_ = new QTimer(this);
    perfMetricTimer_->setInterval(static_cast<int>(IntelPerfMetricTool::kPollIntervalMs));
    connect(perfMetricTimer_, &QTimer::timeout, this, &R9D08XocPmToolsPanel::onPerfMetricsSample);

    updateTransportBadge();
}

R9D08XocPmToolsPanel::~R9D08XocPmToolsPanel() {
    stopAllPolling();
    if (arcOcTool_.initialized()) {
        std::shared_ptr<IgclAdapter> adapter = resolveIgclAdapter();
        if (adapter) {
            arcOcTool_.close(*adapter);
        }
    }
}

void R9D08XocPmToolsPanel::closeEvent(QCloseEvent *event) {
    stopAllPolling();
    if (arcOcTool_.initialized()) {
        std::shared_ptr<IgclAdapter> adapter = resolveIgclAdapter();
        if (adapter) {
            arcOcTool_.close(*adapter);
        }
    }
    QWidget::closeEvent(event);
}

void R9D08XocPmToolsPanel::stopAllPolling() {
    if (pm0Timer_ && pm0Timer_->isActive()) pm0Timer_->stop();
    if (pm2Timer_ && pm2Timer_->isActive()) pm2Timer_->stop();
    if (pm3Timer_ && pm3Timer_->isActive()) pm3Timer_->stop();
    if (perfMetricTimer_ && perfMetricTimer_->isActive()) perfMetricTimer_->stop();
    if (pm0PollBtn_) {
        const QSignalBlocker b(pm0PollBtn_);
        pm0PollBtn_->setChecked(false);
        pm0PollBtn_->setText(QStringLiteral("Start 1000ms Poll"));
    }
    if (pm2PollBtn_) {
        const QSignalBlocker b(pm2PollBtn_);
        pm2PollBtn_->setChecked(false);
        pm2PollBtn_->setText(QStringLiteral("Start Poll"));
    }
    if (pm3PollBtn_) {
        const QSignalBlocker b(pm3PollBtn_);
        pm3PollBtn_->setChecked(false);
        pm3PollBtn_->setText(QStringLiteral("Start Poll"));
    }
    if (perfMetricPollBtn_) {
        const QSignalBlocker b(perfMetricPollBtn_);
        perfMetricPollBtn_->setChecked(false);
        perfMetricPollBtn_->setText(QStringLiteral("Start 2000ms Poll"));
    }
    pm0Mon_.stop();
    pm2Mon_.close();
    pm3Mon_.close();
}

bool R9D08XocPmToolsPanel::isPollingActive() const {
    return (pm0Timer_ && pm0Timer_->isActive()) ||
           (pm2Timer_ && pm2Timer_->isActive()) ||
           (pm3Timer_ && pm3Timer_->isActive()) ||
           (perfMetricTimer_ && perfMetricTimer_->isActive());
}

// ============================================================================
// Context, Seams & Helpers
// ============================================================================

void R9D08XocPmToolsPanel::setLiveContext(const R9PanelLiveContext &ctx) {
    ctx_ = ctx;
    igclCachedBridge_.reset();
    if (ctx_.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) {
        suppressDialogs_ = true;
    }
    if (baseCpuSpin_) baseCpuSpin_->setValue(static_cast<int>(ctx_.initialCpu));
    updateTransportBadge();
}

void R9D08XocPmToolsPanel::setExecutionMode(ExecutionMode mode) {
    if (!execModeCombo_) return;
    execModeCombo_->setCurrentIndex(mode == ExecutionMode::FaithfulElfReplay ? 1 : 0);
}

ExecutionMode R9D08XocPmToolsPanel::executionMode() const {
    if (execModeCombo_ && execModeCombo_->currentIndex() == 1) {
        return ExecutionMode::FaithfulElfReplay;
    }
    return ExecutionMode::SafeHardwareWrite;
}

void R9D08XocPmToolsPanel::setCoreDescriptors(const std::vector<CoreDescriptor> &cores) {
    customCores_ = cores;
    hasCustomCores_ = true;
}

void R9D08XocPmToolsPanel::clearCustomCoreDescriptors() {
    customCores_.clear();
    hasCustomCores_ = false;
}

std::vector<CoreDescriptor> R9D08XocPmToolsPanel::currentCoreDescriptors() const {
    if (hasCustomCores_) return customCores_;
    const unsigned baseCpu = baseCpuSpin_ ? static_cast<unsigned>(baseCpuSpin_->value()) : ctx_.initialCpu;
    const unsigned pCount = pCoreCountSpin_ ? static_cast<unsigned>(pCoreCountSpin_->value()) : 4u;
    const unsigned eCount = eCoreCountSpin_ ? static_cast<unsigned>(eCoreCountSpin_->value()) : 4u;

    std::vector<CoreDescriptor> cores;
    cores.reserve(pCount + eCount);
    for (unsigned i = 0; i < pCount; ++i) {
        CoreDescriptor c;
        c.cpuIndex = baseCpu + i;
        c.physId = i + 1u;
        c.isPCore = true;
        c.ccd = (i >= (pCount + 1u) / 2u) ? 1u : 0u;
        c.fusedRatio = 52u;
        c.fusedVidMv = 1050.0 + static_cast<double>(i) * 15.0;
        c.useLiveBclk = true;
        cores.push_back(c);
    }
    for (unsigned i = 0; i < eCount; ++i) {
        CoreDescriptor c;
        c.cpuIndex = baseCpu + pCount + i;
        c.physId = pCount + i + 1u;
        c.isPCore = false;
        c.ccd = (i >= (eCount + 1u) / 2u) ? 1u : 0u;
        c.fusedRatio = 44u;
        c.fusedVidMv = 1020.0 + static_cast<double>(i) * 10.0;
        c.useLiveBclk = false;
        cores.push_back(c);
    }
    return cores;
}

std::vector<unsigned> R9D08XocPmToolsPanel::currentCpuIndices() const {
    const std::vector<CoreDescriptor> cores = currentCoreDescriptors();
    std::vector<unsigned> cpus;
    cpus.reserve(cores.size());
    for (std::size_t i = 0; i < cores.size(); ++i) {
        cpus.push_back(cores[i].cpuIndex);
    }
    return cpus;
}

void R9D08XocPmToolsPanel::setVrmOverrides(std::shared_ptr<R8VrmController> primaryVrm,
                                           std::shared_ptr<R8VrmController> auxVrm) {
    vrmPrimaryOverride_ = std::move(primaryVrm);
    vrmAuxOverride_ = std::move(auxVrm);
}

void R9D08XocPmToolsPanel::setMemCfgSeamOverride(std::shared_ptr<PlatformMemCfgSeam> seam) {
    memCfgOverride_ = std::move(seam);
}

void R9D08XocPmToolsPanel::setIgclAdapterOverride(std::shared_ptr<IgclAdapter> adapter) {
    igclOverride_ = std::move(adapter);
    updateTransportBadge();
}

void R9D08XocPmToolsPanel::setPlatformEnvOverride(std::shared_ptr<PlatformEnv> env) {
    platformEnvOverride_ = std::move(env);
}

void R9D08XocPmToolsPanel::setProfileStoreOverride(std::shared_ptr<ProfileStore> store) {
    profileStoreOverride_ = std::move(store);
}

QTableWidget *R9D08XocPmToolsPanel::tableForTab(int tabIndex) const {
    switch (tabIndex) {
    case TabAdlXoc:      return adlTable_;
    case TabArlXoc:      return arlTable_;
    case TabGnrXoc:      return gnrTable_;
    case TabNvlXoc:      return nvlTable_;
    case TabPm0:         return pm0Table_;
    case TabPm2:         return pm2Table_;
    case TabPm3:         return pm3Table_;
    case TabPerfBias:    return pbTable_;
    case TabArcOc:       return arcTable_;
    case TabHgs:         return hgsTable_;
    case TabPerfMetrics: return perfMetricTable_;
    case TabHedtTools:   return hedtTable_;
    default:             return nullptr;
    }
}

QTableWidget *R9D08XocPmToolsPanel::activeTable() const {
    return tabs_ ? tableForTab(tabs_->currentIndex()) : nullptr;
}

QString R9D08XocPmToolsPanel::statusText() const {
    return statusBanner_ ? statusBanner_->text() : QString();
}

void R9D08XocPmToolsPanel::updateTransportBadge() {
    if (!transportBadge_) return;
    const QString ll = ctx_.transports.hasLowLevel() ? QStringLiteral("LowLevel:Live")
                                                     : QStringLiteral("LowLevel:Detached");
    const QString ec = ctx_.transports.ecSmbus ? QStringLiteral("EC-SMBus:Live")
                                               : QStringLiteral("EC-SMBus:None");
    const QString ig = (igclOverride_ || ctx_.transports.igcl) ? QStringLiteral("IGCL:Attached")
                                                               : QStringLiteral("IGCL:Stub");
    transportBadge_->setText(QStringLiteral("D08 [r9-intel-xoc-pm] | %1 | %2 | %3").arg(ll, ec, ig));
}

void R9D08XocPmToolsPanel::setStatus(const QString &message, bool isError, int errCode) {
    lastError_ = errCode;
    r9SetStatusBanner(statusBanner_, message, isError);
}

bool R9D08XocPmToolsPanel::confirmWrite(const QString &title, const QString &details) {
    const bool suppressed = suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS");
    const bool ok = r9ConfirmHardwareWrite(
        this, title, details, suppressed, defaultConfirmWhenSuppressed_, confirmHook_);
    if (!ok) {
        setStatus(QStringLiteral("Cancelled: %1 (no hardware write performed).").arg(title), false, -ECANCELED);
    }
    return ok;
}

R8LowLevelBus *R9D08XocPmToolsPanel::liveLowLevelBus() const {
    return ctx_.transports.lowLevel.get();
}

namespace {

bool checkIntelLiveGen(const R9LiveTransportBundle &transports,
                       std::uint32_t allowedMask,
                       const QString &opLabel,
                       const QString &genLabel,
                       QString &errMsgOut,
                       int &errCodeOut) {
    std::string detail;
    const int rc = r9RequireIntelLiveGen(transports, allowedMask, &detail);
    if (rc != 0) {
        errCodeOut = rc;
        errMsgOut = detail.empty()
            ? QStringLiteral("%1 refused: %2-only live operation on unsupported Intel generation (-ENODEV).")
                  .arg(opLabel, genLabel)
            : QStringLiteral("%1 refused: %2-only live operation on unsupported Intel generation (%3) (-ENODEV).")
                  .arg(opLabel, genLabel, QString::fromStdString(detail));
        return false;
    }
    errCodeOut = 0;
    return true;
}

} // namespace

bool R9D08XocPmToolsPanel::requireIntelLiveHost(const QString &opLabel) {
    std::string vendor;
    const int rc = r9RequireIntelLiveHost(ctx_.transports, &vendor);
    if (rc != 0) {
        const QString msg = vendor.empty()
            ? QStringLiteral("%1 refused: Intel-only live operation on non-Intel host (-ENODEV).")
                  .arg(opLabel)
            : QStringLiteral("%1 refused: Intel-only live operation on non-Intel host (%2) (-ENODEV).")
                  .arg(opLabel, QString::fromStdString(vendor));
        setStatus(msg, true, rc);
        return false;
    }
    return true;
}

R8LowLevelBus *R9D08XocPmToolsPanel::requireIntelLiveBus(const QString &opLabel) {
    R8LowLevelBus *bus = liveLowLevelBus();
    if (!bus) {
        setStatus(QStringLiteral("%1 requires live low-level bus (-ENODEV).").arg(opLabel),
                  true, -ENODEV);
        return nullptr;
    }
    if (!requireIntelLiveHost(opLabel)) {
        return nullptr;
    }
    return bus;
}

std::shared_ptr<R8VrmController> R9D08XocPmToolsPanel::resolvePrimaryVrm(
    std::uint16_t preferredTypeId) const {
    if (vrmPrimaryOverride_) return vrmPrimaryOverride_;

    const R8ExecutionMode busMode =
        (executionMode() == ExecutionMode::FaithfulElfReplay)
            ? R8ExecutionMode::FaithfulElfReplay
            : R8ExecutionMode::SafeHardwareWrite;
    const R8VrmFactoryDeps deps = ctx_.transports.makeVrmFactoryDeps(false, busMode);
    R8EcTransport *ec = deps.ec;

    // Recognize all R8VrmFactory IDs AND S04b platform VRM IDs:
    //   0x078a (ARL), 0x078c / 0x0b05 (GNR), 0x0b56 / 0x0b7d (NVL/Alt VRM_PARENT),
    //   0x054c (VRM1356 default), 0x0e75/0x0e76 (VRM3701), 0x0b09 (VRM2825),
    //   0x0b55 (VRM2901), 0x0904 (VRM2308).
    std::unique_ptr<R8VrmController> rawVrm;
    bool usesEcArb = true;

    if (preferredTypeId == R8VrmFactory::TypeVrm3701NvlI2c && deps.nvlI2c) {
        rawVrm = R8VrmFactory::createByTypeId(R8VrmFactory::TypeVrm3701NvlI2c, deps);
        usesEcArb = false;
    } else if (deps.ecSmbus) {
        switch (preferredTypeId) {
        case R8VrmFactory::TypeVrm3701Ec:
        case R8VrmFactory::TypeVrm2825:
        case R8VrmFactory::TypeVrm2901:
        case R8VrmFactory::TypeVrm2308:
        case R8VrmFactory::TypeVrm1356:
            rawVrm = R8VrmFactory::createByTypeId(preferredTypeId, deps);
            break;
        case ArlXocController::kArlVrmId:     // 0x078a (ARL)
        case GnrXocController::kGnrVrmId:     // 0x078c (GNR)
        case 0x0b05u:                         // GNR alt VRM ID
            rawVrm = R8VrmFactory::createByTypeId(R8VrmFactory::TypeVrm3701Ec, deps);
            break;
        case NvlXocController::kVrmIdAlt:     // 0x0b56 (NVL alt / Vrm2902)
        case 0x0b7du:                         // Alt VRM_PARENT ID
            rawVrm = R8VrmFactory::createByTypeId(R8VrmFactory::TypeVrm2901, deps);
            break;
        default:
            rawVrm = R8VrmFactory::createByTypeId(R8VrmFactory::TypeVrm1356, deps);
            break;
        }
        usesEcArb = (ec != nullptr);
    } else if (deps.mbSmb) {
        rawVrm.reset(new R8Vrm3701(R8Vrm2308BusMode::MbSmb, deps.mbSmb, nullptr, 0x40u, busMode));
        usesEcArb = false;
    } else if (deps.nvlI2c) {
        rawVrm.reset(new R8Vrm3701(R8Vrm2308BusMode::NvlI2c, deps.nvlI2c, nullptr, 0x40u, busMode));
        usesEcArb = false;
    }

    if (rawVrm) {
        return std::shared_ptr<R8VrmController>(
            new D08LiveVrmAdapter(std::move(rawVrm), ec, usesEcArb, busMode));
    }
    return std::shared_ptr<R8VrmController>(new NullVrmController());
}

std::shared_ptr<R8VrmController> R9D08XocPmToolsPanel::resolveAuxVrm() const {
    if (vrmAuxOverride_) return vrmAuxOverride_;
    return resolvePrimaryVrm(R8VrmFactory::TypeVrm2901);
}

std::shared_ptr<R8SmbusI2cTransport> R9D08XocPmToolsPanel::resolveEcSmbus() const {
    if (ctx_.transports.ecSmbus) return ctx_.transports.ecSmbus;
    if (ctx_.transports.mbSmb) return ctx_.transports.mbSmb;
    return std::shared_ptr<R8SmbusI2cTransport>(new NullSmbusTransport());
}

std::shared_ptr<PlatformMemCfgSeam> R9D08XocPmToolsPanel::resolveMemCfgSeam() const {
    if (memCfgOverride_) return memCfgOverride_;
    return std::shared_ptr<PlatformMemCfgSeam>(
        new LiveFallbackMemCfgSeam(liveLowLevelBus(), currentCoreDescriptors(),
                                   1150.0, 1150.0, executionMode()));
}

std::shared_ptr<IgclAdapter> R9D08XocPmToolsPanel::resolveIgclAdapter() {
    if (igclOverride_) return igclOverride_;
    if (ctx_.transports.igcl) {
        if (!igclCachedBridge_) {
            igclCachedBridge_.reset(new R8IgclToS04bAdapter(ctx_.transports.igcl));
        }
        return igclCachedBridge_;
    }
    if (!igclCachedBridge_) {
        igclCachedBridge_.reset(new LinuxStubIgclAdapter());
    }
    return igclCachedBridge_;
}

std::shared_ptr<PlatformEnv> R9D08XocPmToolsPanel::resolvePlatformEnv() const {
    if (platformEnvOverride_) return platformEnvOverride_;
    const std::string mobo = pm3MoboEdit_ ? pm3MoboEdit_->text().toStdString() : std::string("GENERIC_BOARD");
    const std::string brand = repCpuBrandEdit_ ? repCpuBrandEdit_->text().toStdString() : std::string("Intel CPU");
    return std::shared_ptr<PlatformEnv>(new GuiPlatformEnv(mobo, brand));
}

std::shared_ptr<ProfileStore> R9D08XocPmToolsPanel::resolveProfileStore() const {
    if (profileStoreOverride_) return profileStoreOverride_;
    return std::shared_ptr<ProfileStore>(new QtProfileStore());
}

void R9D08XocPmToolsPanel::populateKeyValueTable(
    QTableWidget *table,
    const std::vector<std::pair<QString, QString> > &rows) {
    if (!table) return;
    table->clearContents();
    table->setColumnCount(2);
    table->setHorizontalHeaderLabels(QStringList() << QStringLiteral("Field") << QStringLiteral("Value"));
    table->setRowCount(static_cast<int>(rows.size()));
    for (std::size_t i = 0; i < rows.size(); ++i) {
        setTableCell(table, static_cast<int>(i), 0, rows[i].first);
        setTableCell(table, static_cast<int>(i), 1, rows[i].second);
    }
}

void R9D08XocPmToolsPanel::populateBoardResultTable(QTableWidget *table,
                                                    const BoardPanelResult &res) {
    if (!table) return;
    table->clearContents();
    table->setColumnCount(4);
    table->setHorizontalHeaderLabels(
        QStringList() << QStringLiteral("Control")
                      << QStringLiteral("Label")
                      << QStringLiteral("Raw")
                      << QStringLiteral("Display"));
    table->setRowCount(static_cast<int>(res.fields.size()));
    for (std::size_t i = 0; i < res.fields.size(); ++i) {
        const BoardPanelField &f = res.fields[i];
        setTableCell(table, static_cast<int>(i), 0, QString::fromStdString(f.control));
        setTableCell(table, static_cast<int>(i), 1, QString::fromStdString(f.label));
        setTableCell(table, static_cast<int>(i), 2, QString::fromStdString(f.raw));
        setTableCell(table, static_cast<int>(i), 3, QString::fromStdString(f.display));
    }
}

void R9D08XocPmToolsPanel::appendOpsLogRows(QTableWidget *table,
                                            const QString &opName,
                                            const ActionStatus &st) {
    std::vector<std::pair<QString, QString> > rows;
    rows.push_back(std::make_pair(QStringLiteral("Operation"), opName));
    rows.push_back(std::make_pair(QStringLiteral("Error"), QString::number(st.error)));
    rows.push_back(std::make_pair(QStringLiteral("Quirks"), formatQuirks(st)));
    if (st.dialogShown) {
        rows.push_back(std::make_pair(
            QStringLiteral("Dialog"),
            QString::fromStdString(st.dialogTitle + ": " + st.dialogBody)));
    }
    for (std::size_t i = 0; i < st.opsLog.size(); ++i) {
        rows.push_back(std::make_pair(
            QStringLiteral("Log[%1]").arg(static_cast<unsigned>(i)),
            QString::fromStdString(st.opsLog[i])));
    }
    populateKeyValueTable(table, rows);
}

// ============================================================================
// Tab Builders (12 Subcommands)
// ============================================================================

QWidget *R9D08XocPmToolsPanel::buildAdlXocTab() {
    auto *w = new QWidget(tabs_);
    w->setObjectName(QStringLiteral("tabAdlXoc"));
    auto *lay = new QVBoxLayout(w);

    auto *riskRow = new QHBoxLayout();
    adlRiskyCheck_ = new QCheckBox(QStringLiteral("XOC! Risky! (LN2 2050mV patch when Core0 Temp == 0 C)"), w);
    adlRiskyCheck_->setObjectName(QStringLiteral("adlRiskyCheck"));
    riskRow->addWidget(adlRiskyCheck_);
    riskRow->addWidget(new QLabel(QStringLiteral("Core0 Temp (C):"), w));
    adlCore0TempSpin_ = new QSpinBox(w);
    adlCore0TempSpin_->setObjectName(QStringLiteral("adlCore0TempSpin"));
    adlCore0TempSpin_->setRange(-200, 120);
    adlCore0TempSpin_->setValue(25);
    riskRow->addWidget(adlCore0TempSpin_);
    riskRow->addStretch();
    lay->addLayout(riskRow);

    auto *ratioRow = new QHBoxLayout();
    ratioRow->addWidget(new QLabel(QStringLiteral("P-Ratio:"), w));
    adlPRatioSpin_ = new QSpinBox(w);
    adlPRatioSpin_->setObjectName(QStringLiteral("adlPRatioSpin"));
    adlPRatioSpin_->setRange(1, 120);
    adlPRatioSpin_->setValue(55);
    ratioRow->addWidget(adlPRatioSpin_);
    auto *pMinus = new QPushButton(QStringLiteral("P -1"), w);
    pMinus->setObjectName(QStringLiteral("adlPMinusBtn"));
    connect(pMinus, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onAdlStepPMinus);
    ratioRow->addWidget(pMinus);
    auto *pPlus = new QPushButton(QStringLiteral("P +1"), w);
    pPlus->setObjectName(QStringLiteral("adlPPlusBtn"));
    connect(pPlus, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onAdlStepPPlus);
    ratioRow->addWidget(pPlus);

    ratioRow->addWidget(new QLabel(QStringLiteral("E-Ratio:"), w));
    adlERatioSpin_ = new QSpinBox(w);
    adlERatioSpin_->setObjectName(QStringLiteral("adlERatioSpin"));
    adlERatioSpin_->setRange(1, 120);
    adlERatioSpin_->setValue(42);
    ratioRow->addWidget(adlERatioSpin_);
    auto *eMinus = new QPushButton(QStringLiteral("E -1"), w);
    eMinus->setObjectName(QStringLiteral("adlEMinusBtn"));
    connect(eMinus, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onAdlStepEMinus);
    ratioRow->addWidget(eMinus);
    auto *ePlus = new QPushButton(QStringLiteral("E +1"), w);
    ePlus->setObjectName(QStringLiteral("adlEPlusBtn"));
    connect(ePlus, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onAdlStepEPlus);
    ratioRow->addWidget(ePlus);

    ratioRow->addWidget(new QLabel(QStringLiteral("Ring:"), w));
    adlRingRatioSpin_ = new QSpinBox(w);
    adlRingRatioSpin_->setObjectName(QStringLiteral("adlRingRatioSpin"));
    adlRingRatioSpin_->setRange(1, 120);
    adlRingRatioSpin_->setValue(45);
    ratioRow->addWidget(adlRingRatioSpin_);
    auto *rMinus = new QPushButton(QStringLiteral("Ring -1"), w);
    rMinus->setObjectName(QStringLiteral("adlRingMinusBtn"));
    connect(rMinus, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onAdlStepRingMinus);
    ratioRow->addWidget(rMinus);
    auto *rPlus = new QPushButton(QStringLiteral("Ring +1"), w);
    rPlus->setObjectName(QStringLiteral("adlRingPlusBtn"));
    connect(rPlus, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onAdlStepRingPlus);
    ratioRow->addWidget(rPlus);
    lay->addLayout(ratioRow);

    auto *vGrid = new QGridLayout();
    adlApplyVcoreCheck_ = new QCheckBox(QStringLiteral("VCore VRM6926 (mV)"), w);
    adlApplyVcoreCheck_->setObjectName(QStringLiteral("adlApplyVcoreCheck"));
    adlApplyVcoreCheck_->setChecked(true);
    adlVcoreSpin_ = new QSpinBox(w);
    adlVcoreSpin_->setObjectName(QStringLiteral("adlVcoreSpin"));
    adlVcoreSpin_->setRange(0, 3500);
    adlVcoreSpin_->setValue(1300);
    vGrid->addWidget(adlApplyVcoreCheck_, 0, 0);
    vGrid->addWidget(adlVcoreSpin_, 0, 1);

    adlApplyVrm2940Check_ = new QCheckBox(QStringLiteral("Aux VRM2940 (mV)"), w);
    adlApplyVrm2940Check_->setObjectName(QStringLiteral("adlApplyVrm2940Check"));
    adlVrm2940Spin_ = new QSpinBox(w);
    adlVrm2940Spin_->setObjectName(QStringLiteral("adlVrm2940Spin"));
    adlVrm2940Spin_->setRange(0, 3500);
    adlVrm2940Spin_->setValue(1800);
    vGrid->addWidget(adlApplyVrm2940Check_, 0, 2);
    vGrid->addWidget(adlVrm2940Spin_, 0, 3);

    adlApplyIvrSaCheck_ = new QCheckBox(QStringLiteral("IVR SA OCMB (mV)"), w);
    adlApplyIvrSaCheck_->setObjectName(QStringLiteral("adlApplyIvrSaCheck"));
    adlIvrSaSpin_ = new QSpinBox(w);
    adlIvrSaSpin_->setObjectName(QStringLiteral("adlIvrSaSpin"));
    adlIvrSaSpin_->setRange(0, 3500);
    adlIvrSaSpin_->setValue(1200);
    vGrid->addWidget(adlApplyIvrSaCheck_, 1, 0);
    vGrid->addWidget(adlIvrSaSpin_, 1, 1);

    adlApplyIvrL2Check_ = new QCheckBox(QStringLiteral("IVR L2 OCMB (mV)"), w);
    adlApplyIvrL2Check_->setObjectName(QStringLiteral("adlApplyIvrL2Check"));
    adlIvrL2Spin_ = new QSpinBox(w);
    adlIvrL2Spin_->setObjectName(QStringLiteral("adlIvrL2Spin"));
    adlIvrL2Spin_->setRange(0, 3500);
    adlIvrL2Spin_->setValue(1150);
    vGrid->addWidget(adlApplyIvrL2Check_, 1, 2);
    vGrid->addWidget(adlIvrL2Spin_, 1, 3);
    lay->addLayout(vGrid);

    auto *actRow = new QHBoxLayout();
    auto *applyVBtn = new QPushButton(QStringLiteral("Apply Voltages"), w);
    applyVBtn->setObjectName(QStringLiteral("adlApplyVoltagesBtn"));
    connect(applyVBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onAdlApplyVoltages);
    actRow->addWidget(applyVBtn);

    auto *saveBtn = new QPushButton(QStringLiteral("Save .sav (7-line)"), w);
    saveBtn->setObjectName(QStringLiteral("adlSaveBtn"));
    connect(saveBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onAdlSaveProfile);
    actRow->addWidget(saveBtn);

    adlLoadApplyCheck_ = new QCheckBox(QStringLiteral("Apply to HW on Load"), w);
    adlLoadApplyCheck_->setObjectName(QStringLiteral("adlLoadApplyCheck"));
    actRow->addWidget(adlLoadApplyCheck_);

    auto *loadBtn = new QPushButton(QStringLiteral("Load .sav"), w);
    loadBtn->setObjectName(QStringLiteral("adlLoadBtn"));
    connect(loadBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onAdlLoadProfile);
    actRow->addWidget(loadBtn);
    actRow->addStretch();
    lay->addLayout(actRow);

    adlTable_ = makeReadOnlyTable(
        w, QStringLiteral("adlTable"),
        QStringList() << QStringLiteral("Field") << QStringLiteral("Value"));
    lay->addWidget(adlTable_, 1);
    return w;
}

QWidget *R9D08XocPmToolsPanel::buildArlXocTab() {
    auto *w = new QWidget(tabs_);
    w->setObjectName(QStringLiteral("tabArlXoc"));
    auto *lay = new QVBoxLayout(w);

    auto *topRow = new QHBoxLayout();
    auto *initBtn = new QPushButton(QStringLiteral("Init ARL XOC (VRM 0x078a)"), w);
    initBtn->setObjectName(QStringLiteral("arlInitBtn"));
    connect(initBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onArlInit);
    topRow->addWidget(initBtn);

    arlGranularStepLabel_ = new QLabel(QStringLiteral("Granular Step: 16.67 MHz"), w);
    arlGranularStepLabel_->setObjectName(QStringLiteral("arlGranularStepLabel"));
    topRow->addWidget(arlGranularStepLabel_);
    topRow->addStretch();
    lay->addLayout(topRow);

    auto *ratioRow = new QHBoxLayout();
    ratioRow->addWidget(new QLabel(QStringLiteral("P-Ratio:"), w));
    arlPRatioSpin_ = new QDoubleSpinBox(w);
    arlPRatioSpin_->setObjectName(QStringLiteral("arlPRatioSpin"));
    arlPRatioSpin_->setRange(1.0, 120.0);
    arlPRatioSpin_->setDecimals(2);
    arlPRatioSpin_->setValue(55.0);
    ratioRow->addWidget(arlPRatioSpin_);
    auto *pMinus = new QPushButton(QStringLiteral("P -Step"), w);
    pMinus->setObjectName(QStringLiteral("arlPMinusBtn"));
    connect(pMinus, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onArlStepPMinus);
    ratioRow->addWidget(pMinus);
    auto *pPlus = new QPushButton(QStringLiteral("P +Step"), w);
    pPlus->setObjectName(QStringLiteral("arlPPlusBtn"));
    connect(pPlus, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onArlStepPPlus);
    ratioRow->addWidget(pPlus);

    ratioRow->addWidget(new QLabel(QStringLiteral("E-Ratio:"), w));
    arlERatioSpin_ = new QDoubleSpinBox(w);
    arlERatioSpin_->setObjectName(QStringLiteral("arlERatioSpin"));
    arlERatioSpin_->setRange(1.0, 120.0);
    arlERatioSpin_->setDecimals(2);
    arlERatioSpin_->setValue(44.0);
    ratioRow->addWidget(arlERatioSpin_);
    auto *eMinus = new QPushButton(QStringLiteral("E -1"), w);
    eMinus->setObjectName(QStringLiteral("arlEMinusBtn"));
    connect(eMinus, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onArlStepEMinus);
    ratioRow->addWidget(eMinus);
    auto *ePlus = new QPushButton(QStringLiteral("E +1"), w);
    ePlus->setObjectName(QStringLiteral("arlEPlusBtn"));
    connect(ePlus, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onArlStepEPlus);
    ratioRow->addWidget(ePlus);

    ratioRow->addWidget(new QLabel(QStringLiteral("Ring:"), w));
    arlRingRatioSpin_ = new QSpinBox(w);
    arlRingRatioSpin_->setObjectName(QStringLiteral("arlRingRatioSpin"));
    arlRingRatioSpin_->setRange(1, 120);
    arlRingRatioSpin_->setValue(40);
    ratioRow->addWidget(arlRingRatioSpin_);
    auto *rMinus = new QPushButton(QStringLiteral("Ring -1"), w);
    rMinus->setObjectName(QStringLiteral("arlRingMinusBtn"));
    connect(rMinus, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onArlStepRingMinus);
    ratioRow->addWidget(rMinus);
    auto *rPlus = new QPushButton(QStringLiteral("Ring +1"), w);
    rPlus->setObjectName(QStringLiteral("arlRingPlusBtn"));
    connect(rPlus, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onArlStepRingPlus);
    ratioRow->addWidget(rPlus);
    lay->addLayout(ratioRow);

    auto *vGrid = new QGridLayout();
    arlVcoreEdit_ = new QLineEdit(w);
    arlVcoreEdit_->setObjectName(QStringLiteral("arlVcoreEdit"));
    arlVcoreEdit_->setPlaceholderText(QStringLiteral("blank = skip (mV)"));
    arlPCoreVEdit_ = new QLineEdit(w);
    arlPCoreVEdit_->setObjectName(QStringLiteral("arlPCoreVEdit"));
    arlPCoreVEdit_->setPlaceholderText(QStringLiteral("P-Core OCMB mV"));
    arlECoreVEdit_ = new QLineEdit(w);
    arlECoreVEdit_->setObjectName(QStringLiteral("arlECoreVEdit"));
    arlECoreVEdit_->setPlaceholderText(QStringLiteral("E-Core OCMB mV (Q04 fixed)"));
    arlV1p8Edit_ = new QLineEdit(w);
    arlV1p8Edit_->setObjectName(QStringLiteral("arlV1p8Edit"));
    arlV1p8Edit_->setPlaceholderText(QStringLiteral("EC-SMBus 0x22:1 mV (1800 base)"));
    arlRingVEdit_ = new QLineEdit(w);
    arlRingVEdit_->setObjectName(QStringLiteral("arlRingVEdit"));
    arlRingVEdit_->setPlaceholderText(QStringLiteral("Ring OCMB mV"));

    vGrid->addWidget(new QLabel(QStringLiteral("VCore (mV):"), w), 0, 0);
    vGrid->addWidget(arlVcoreEdit_, 0, 1);
    vGrid->addWidget(new QLabel(QStringLiteral("P-Core V (mV):"), w), 0, 2);
    vGrid->addWidget(arlPCoreVEdit_, 0, 3);
    vGrid->addWidget(new QLabel(QStringLiteral("E-Core V (mV):"), w), 1, 0);
    vGrid->addWidget(arlECoreVEdit_, 1, 1);
    vGrid->addWidget(new QLabel(QStringLiteral("1.8V_CPU (mV):"), w), 1, 2);
    vGrid->addWidget(arlV1p8Edit_, 1, 3);
    vGrid->addWidget(new QLabel(QStringLiteral("Ring V (mV):"), w), 2, 0);
    vGrid->addWidget(arlRingVEdit_, 2, 1);
    lay->addLayout(vGrid);

    auto *actRow = new QHBoxLayout();
    auto *applyBtn = new QPushButton(QStringLiteral("Apply Voltages"), w);
    applyBtn->setObjectName(QStringLiteral("arlApplyVoltagesBtn"));
    connect(applyBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onArlApplyVoltages);
    actRow->addWidget(applyBtn);

    auto *saveBtn = new QPushButton(QStringLiteral("Save .sav (8-line)"), w);
    saveBtn->setObjectName(QStringLiteral("arlSaveBtn"));
    connect(saveBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onArlSaveProfile);
    actRow->addWidget(saveBtn);

    auto *loadBtn = new QPushButton(QStringLiteral("Load .sav"), w);
    loadBtn->setObjectName(QStringLiteral("arlLoadBtn"));
    connect(loadBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onArlLoadProfile);
    actRow->addWidget(loadBtn);
    actRow->addStretch();
    lay->addLayout(actRow);

    arlTable_ = makeReadOnlyTable(
        w, QStringLiteral("arlTable"),
        QStringList() << QStringLiteral("Field") << QStringLiteral("Value"));
    lay->addWidget(arlTable_, 1);
    return w;
}

QWidget *R9D08XocPmToolsPanel::buildGnrXocTab() {
    auto *inner = new QWidget();
    inner->setObjectName(QStringLiteral("tabGnrXoc"));
    auto *lay = new QVBoxLayout(inner);

    auto *topRow = new QHBoxLayout();
    auto *initBtn = new QPushButton(QStringLiteral("Init GNR XOC (VRM 0x078c)"), inner);
    initBtn->setObjectName(QStringLiteral("gnrInitBtn"));
    connect(initBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onGnrInit);
    topRow->addWidget(initBtn);

    auto *cMinus = new QPushButton(QStringLiteral("Core -1"), inner);
    cMinus->setObjectName(QStringLiteral("gnrCoreMinusBtn"));
    connect(cMinus, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onGnrStepCoreMinus);
    topRow->addWidget(cMinus);

    auto *cPlus = new QPushButton(QStringLiteral("Core +1"), inner);
    cPlus->setObjectName(QStringLiteral("gnrCorePlusBtn"));
    connect(cPlus, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onGnrStepCorePlus);
    topRow->addWidget(cPlus);

    topRow->addWidget(new QLabel(QStringLiteral("CCDs:"), inner));
    gnrCcdCountSpin_ = new QSpinBox(inner);
    gnrCcdCountSpin_->setObjectName(QStringLiteral("gnrCcdCountSpin"));
    gnrCcdCountSpin_->setRange(1, 8);
    gnrCcdCountSpin_->setValue(2);
    topRow->addWidget(gnrCcdCountSpin_);

    auto *rMinus = new QPushButton(QStringLiteral("Ring -1"), inner);
    rMinus->setObjectName(QStringLiteral("gnrRingMinusBtn"));
    connect(rMinus, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onGnrStepRingMinus);
    topRow->addWidget(rMinus);

    auto *rPlus = new QPushButton(QStringLiteral("Ring +1"), inner);
    rPlus->setObjectName(QStringLiteral("gnrRingPlusBtn"));
    connect(rPlus, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onGnrStepRingPlus);
    topRow->addWidget(rPlus);

    gnrXocEmitLabel_ = new QLabel(QStringLiteral("xoc_set() emissions: 0"), inner);
    gnrXocEmitLabel_->setObjectName(QStringLiteral("gnrXocEmitLabel"));
    topRow->addWidget(gnrXocEmitLabel_);
    topRow->addStretch();
    lay->addLayout(topRow);

    auto *manGroup = new QGroupBox(QStringLiteral("Manual Voltages (VCore <= 3000 mV)"), inner);
    auto *manLay = new QHBoxLayout(manGroup);
    gnrApplyVcoreCheck_ = new QCheckBox(QStringLiteral("VCore mV:"), manGroup);
    gnrApplyVcoreCheck_->setObjectName(QStringLiteral("gnrApplyVcoreCheck"));
    gnrApplyVcoreCheck_->setChecked(true);
    gnrVcoreSpin_ = new QSpinBox(manGroup);
    gnrVcoreSpin_->setObjectName(QStringLiteral("gnrVcoreSpin"));
    gnrVcoreSpin_->setRange(0, 4000);
    gnrVcoreSpin_->setValue(1300);
    manLay->addWidget(gnrApplyVcoreCheck_);
    manLay->addWidget(gnrVcoreSpin_);

    gnrApplyPerCoreCheck_ = new QCheckBox(QStringLiteral("Per-Core mV:"), manGroup);
    gnrApplyPerCoreCheck_->setObjectName(QStringLiteral("gnrApplyPerCoreCheck"));
    gnrPerCoreSpin_ = new QSpinBox(manGroup);
    gnrPerCoreSpin_->setObjectName(QStringLiteral("gnrPerCoreSpin"));
    gnrPerCoreSpin_->setRange(0, 3500);
    gnrPerCoreSpin_->setValue(1200);
    manLay->addWidget(gnrApplyPerCoreCheck_);
    manLay->addWidget(gnrPerCoreSpin_);

    gnrApplyRingVCheck_ = new QCheckBox(QStringLiteral("Ring mV:"), manGroup);
    gnrApplyRingVCheck_->setObjectName(QStringLiteral("gnrApplyRingVCheck"));
    gnrRingVSpin_ = new QSpinBox(manGroup);
    gnrRingVSpin_->setObjectName(QStringLiteral("gnrRingVSpin"));
    gnrRingVSpin_->setRange(0, 3500);
    gnrRingVSpin_->setValue(1100);
    manLay->addWidget(gnrApplyRingVCheck_);
    manLay->addWidget(gnrRingVSpin_);

    auto *applyManBtn = new QPushButton(QStringLiteral("Apply Manual Voltages"), manGroup);
    applyManBtn->setObjectName(QStringLiteral("gnrApplyManualBtn"));
    connect(applyManBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onGnrApplyManualVoltages);
    manLay->addWidget(applyManBtn);
    lay->addWidget(manGroup);

    auto *r23Group = new QGroupBox(QStringLiteral("-110C R23 Predicted Config (Q08 3-Branch Curve)"), inner);
    auto *r23Grid = new QGridLayout(r23Group);
    gnrOptScaleSpin_ = new QDoubleSpinBox(r23Group);
    gnrOptScaleSpin_->setObjectName(QStringLiteral("gnrOptScaleSpin"));
    gnrOptScaleSpin_->setRange(1.0, 500.0);
    gnrOptScaleSpin_->setValue(100.0);

    gnrMaxVoltSpin_ = new QSpinBox(r23Group);
    gnrMaxVoltSpin_->setObjectName(QStringLiteral("gnrMaxVoltSpin"));
    gnrMaxVoltSpin_->setRange(500, 3000);
    gnrMaxVoltSpin_->setValue(1200);

    gnrMinFreqSpin_ = new QSpinBox(r23Group);
    gnrMinFreqSpin_->setObjectName(QStringLiteral("gnrMinFreqSpin"));
    gnrMinFreqSpin_->setRange(1000, 10000);
    gnrMinFreqSpin_->setSingleStep(100);
    gnrMinFreqSpin_->setValue(5400);

    gnrMaxFreqSpin_ = new QSpinBox(r23Group);
    gnrMaxFreqSpin_->setObjectName(QStringLiteral("gnrMaxFreqSpin"));
    gnrMaxFreqSpin_->setRange(1000, 10000);
    gnrMaxFreqSpin_->setSingleStep(100);
    gnrMaxFreqSpin_->setValue(5500);

    gnrLowThreshSpin_ = new QDoubleSpinBox(r23Group);
    gnrLowThreshSpin_->setObjectName(QStringLiteral("gnrLowThreshSpin"));
    gnrLowThreshSpin_->setRange(1000.0, 10000.0);
    gnrLowThreshSpin_->setValue(5500.0);

    gnrMidThreshSpin_ = new QDoubleSpinBox(r23Group);
    gnrMidThreshSpin_->setObjectName(QStringLiteral("gnrMidThreshSpin"));
    gnrMidThreshSpin_->setRange(1000.0, 10000.0);
    gnrMidThreshSpin_->setValue(5800.0);

    r23Grid->addWidget(new QLabel(QStringLiteral("Optimism Scale:"), r23Group), 0, 0);
    r23Grid->addWidget(gnrOptScaleSpin_, 0, 1);
    r23Grid->addWidget(new QLabel(QStringLiteral("Max Voltage (mV):"), r23Group), 0, 2);
    r23Grid->addWidget(gnrMaxVoltSpin_, 0, 3);
    r23Grid->addWidget(new QLabel(QStringLiteral("Min Freq (MHz):"), r23Group), 1, 0);
    r23Grid->addWidget(gnrMinFreqSpin_, 1, 1);
    r23Grid->addWidget(new QLabel(QStringLiteral("Max Freq (MHz):"), r23Group), 1, 2);
    r23Grid->addWidget(gnrMaxFreqSpin_, 1, 3);
    r23Grid->addWidget(new QLabel(QStringLiteral("Low Curve Thresh:"), r23Group), 2, 0);
    r23Grid->addWidget(gnrLowThreshSpin_, 2, 1);
    r23Grid->addWidget(new QLabel(QStringLiteral("Mid Curve Thresh:"), r23Group), 2, 2);
    r23Grid->addWidget(gnrMidThreshSpin_, 2, 3);

    auto *prevBtn = new QPushButton(QStringLiteral("Preview Curve (Read-Only)"), r23Group);
    prevBtn->setObjectName(QStringLiteral("gnrPreviewR23Btn"));
    connect(prevBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onGnrPreviewR23Curve);
    r23Grid->addWidget(prevBtn, 3, 0, 1, 2);

    auto *applyR23Btn = new QPushButton(QStringLiteral("Apply -110C R23 Config"), r23Group);
    applyR23Btn->setObjectName(QStringLiteral("gnrApplyR23Btn"));
    connect(applyR23Btn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onGnrApplyR23Config);
    r23Grid->addWidget(applyR23Btn, 3, 2, 1, 2);
    lay->addWidget(r23Group);

    gnrCurveWidget_ = new R9SimpleCurveWidget(inner);
    gnrCurveWidget_->setObjectName(QStringLiteral("gnrCurveWidget"));
    gnrCurveWidget_->setTitle(QStringLiteral("GNR-SP -110C R23 Predicted V/F Curve"));
    gnrCurveWidget_->setAxisLabels(QStringLiteral("Frequency (MHz)"), QStringLiteral("Predicted Voltage (mV)"));
    lay->addWidget(gnrCurveWidget_);

    gnrTable_ = makeReadOnlyTable(
        inner, QStringLiteral("gnrTable"),
        QStringList() << QStringLiteral("CPU") << QStringLiteral("Ratio")
                      << QStringLiteral("Predicted mV") << QStringLiteral("Curve Branch"));
    lay->addWidget(gnrTable_, 1);

    return wrapInScrollArea(inner, tabs_, QStringLiteral("tabGnrXocScroll"));
}

QWidget *R9D08XocPmToolsPanel::buildNvlXocTab() {
    auto *w = new QWidget(tabs_);
    w->setObjectName(QStringLiteral("tabNvlXoc"));
    auto *lay = new QVBoxLayout(w);

    auto *topRow = new QHBoxLayout();
    topRow->addWidget(new QLabel(QStringLiteral("checkVrm:"), w));
    nvlCheckVrmCombo_ = new QComboBox(w);
    nvlCheckVrmCombo_->setObjectName(QStringLiteral("nvlCheckVrmCombo"));
    nvlCheckVrmCombo_->addItem(QStringLiteral("0x00 -> VRM_PARENT 0x054c (Default)"), 0x00);
    nvlCheckVrmCombo_->addItem(QStringLiteral("0x16 -> VRM_PARENT 0x0b56 (Alt)"), 0x16);
    topRow->addWidget(nvlCheckVrmCombo_);

    topRow->addWidget(new QLabel(QStringLiteral("CCDs:"), w));
    nvlCcdCountSpin_ = new QSpinBox(w);
    nvlCcdCountSpin_->setObjectName(QStringLiteral("nvlCcdCountSpin"));
    nvlCcdCountSpin_->setRange(1, 2);
    nvlCcdCountSpin_->setValue(2);
    topRow->addWidget(nvlCcdCountSpin_);

    auto *initBtn = new QPushButton(QStringLiteral("Init NVL XOC"), w);
    initBtn->setObjectName(QStringLiteral("nvlInitBtn"));
    connect(initBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onNvlInit);
    topRow->addWidget(initBtn);

    auto *refreshBtn = new QPushButton(QStringLiteral("Refresh VCore"), w);
    refreshBtn->setObjectName(QStringLiteral("nvlRefreshBtn"));
    connect(refreshBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onNvlRefreshVcore);
    topRow->addWidget(refreshBtn);

    nvlVrmIdLabel_ = new QLabel(QStringLiteral("VRM: 0x054c"), w);
    nvlVrmIdLabel_->setObjectName(QStringLiteral("nvlVrmIdLabel"));
    topRow->addWidget(nvlVrmIdLabel_);

    nvlLabel14Readout_ = new QLabel(QStringLiteral("label_14: --"), w);
    nvlLabel14Readout_->setObjectName(QStringLiteral("nvlLabel14Readout"));
    topRow->addWidget(nvlLabel14Readout_);

    nvlStepdownLabel_ = new QLabel(QStringLiteral("0x12 Retries: 0"), w);
    nvlStepdownLabel_->setObjectName(QStringLiteral("nvlStepdownLabel"));
    topRow->addWidget(nvlStepdownLabel_);
    topRow->addStretch();
    lay->addLayout(topRow);

    auto *ratioRow = new QHBoxLayout();
    ratioRow->addWidget(new QLabel(QStringLiteral("P-Ratio:"), w));
    nvlPRatioSpin_ = new QDoubleSpinBox(w);
    nvlPRatioSpin_->setObjectName(QStringLiteral("nvlPRatioSpin"));
    nvlPRatioSpin_->setRange(1.0, 120.0);
    nvlPRatioSpin_->setDecimals(2);
    nvlPRatioSpin_->setValue(54.0);
    ratioRow->addWidget(nvlPRatioSpin_);
    auto *pMinus = new QPushButton(QStringLiteral("P -Step"), w);
    pMinus->setObjectName(QStringLiteral("nvlPMinusBtn"));
    connect(pMinus, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onNvlStepPMinus);
    ratioRow->addWidget(pMinus);
    auto *pPlus = new QPushButton(QStringLiteral("P +Step"), w);
    pPlus->setObjectName(QStringLiteral("nvlPPlusBtn"));
    connect(pPlus, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onNvlStepPPlus);
    ratioRow->addWidget(pPlus);

    ratioRow->addWidget(new QLabel(QStringLiteral("E-Ratio:"), w));
    nvlERatioSpin_ = new QDoubleSpinBox(w);
    nvlERatioSpin_->setObjectName(QStringLiteral("nvlERatioSpin"));
    nvlERatioSpin_->setRange(1.0, 120.0);
    nvlERatioSpin_->setDecimals(2);
    nvlERatioSpin_->setValue(44.0);
    ratioRow->addWidget(nvlERatioSpin_);
    auto *eMinus = new QPushButton(QStringLiteral("E -Step"), w);
    eMinus->setObjectName(QStringLiteral("nvlEMinusBtn"));
    connect(eMinus, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onNvlStepEMinus);
    ratioRow->addWidget(eMinus);
    auto *ePlus = new QPushButton(QStringLiteral("E +Step"), w);
    ePlus->setObjectName(QStringLiteral("nvlEPlusBtn"));
    connect(ePlus, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onNvlStepEPlus);
    ratioRow->addWidget(ePlus);

    ratioRow->addWidget(new QLabel(QStringLiteral("Ring:"), w));
    nvlRingRatioSpin_ = new QSpinBox(w);
    nvlRingRatioSpin_->setObjectName(QStringLiteral("nvlRingRatioSpin"));
    nvlRingRatioSpin_->setRange(1, 120);
    nvlRingRatioSpin_->setValue(40);
    ratioRow->addWidget(nvlRingRatioSpin_);
    auto *rMinus = new QPushButton(QStringLiteral("Ring -1"), w);
    rMinus->setObjectName(QStringLiteral("nvlRingMinusBtn"));
    connect(rMinus, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onNvlStepRingMinus);
    ratioRow->addWidget(rMinus);
    auto *rPlus = new QPushButton(QStringLiteral("Ring +1"), w);
    rPlus->setObjectName(QStringLiteral("nvlRingPlusBtn"));
    connect(rPlus, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onNvlStepRingPlus);
    ratioRow->addWidget(rPlus);
    lay->addLayout(ratioRow);

    auto *vGrid = new QGridLayout();
    nvlVcoreEdit_ = new QLineEdit(w);
    nvlVcoreEdit_->setObjectName(QStringLiteral("nvlVcoreEdit"));
    nvlVcoreEdit_->setPlaceholderText(QStringLiteral("VCore <= 2400 mV"));
    nvlPCoreVEdit_ = new QLineEdit(w);
    nvlPCoreVEdit_->setObjectName(QStringLiteral("nvlPCoreVEdit"));
    nvlPCoreVEdit_->setPlaceholderText(QStringLiteral("P-Core mV (bit20 + 0x12 stepdown)"));
    nvlECoreVEdit_ = new QLineEdit(w);
    nvlECoreVEdit_->setObjectName(QStringLiteral("nvlECoreVEdit"));
    nvlECoreVEdit_->setPlaceholderText(QStringLiteral("E-Core mV"));
    nvlV1p8Edit_ = new QLineEdit(w);
    nvlV1p8Edit_->setObjectName(QStringLiteral("nvlV1p8Edit"));
    nvlV1p8Edit_->setPlaceholderText(QStringLiteral("1.8V_CPU EC-SMBus 0x22:1"));
    nvlRingVEdit_ = new QLineEdit(w);
    nvlRingVEdit_->setObjectName(QStringLiteral("nvlRingVEdit"));
    nvlRingVEdit_->setPlaceholderText(QStringLiteral("Ring CCD0/1 mV"));

    vGrid->addWidget(new QLabel(QStringLiteral("VCore (<=2400 mV):"), w), 0, 0);
    vGrid->addWidget(nvlVcoreEdit_, 0, 1);
    vGrid->addWidget(new QLabel(QStringLiteral("P-Core V (mV):"), w), 0, 2);
    vGrid->addWidget(nvlPCoreVEdit_, 0, 3);
    vGrid->addWidget(new QLabel(QStringLiteral("E-Core V (mV):"), w), 1, 0);
    vGrid->addWidget(nvlECoreVEdit_, 1, 1);
    vGrid->addWidget(new QLabel(QStringLiteral("1.8V_CPU (mV):"), w), 1, 2);
    vGrid->addWidget(nvlV1p8Edit_, 1, 3);
    vGrid->addWidget(new QLabel(QStringLiteral("Ring V (mV):"), w), 2, 0);
    vGrid->addWidget(nvlRingVEdit_, 2, 1);
    lay->addLayout(vGrid);

    auto *actRow = new QHBoxLayout();
    auto *applyBtn = new QPushButton(QStringLiteral("Apply Voltages"), w);
    applyBtn->setObjectName(QStringLiteral("nvlApplyVoltagesBtn"));
    connect(applyBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onNvlApplyVoltages);
    actRow->addWidget(applyBtn);

    auto *saveBtn = new QPushButton(QStringLiteral("Save .sav (8-line)"), w);
    saveBtn->setObjectName(QStringLiteral("nvlSaveBtn"));
    connect(saveBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onNvlSaveProfile);
    actRow->addWidget(saveBtn);

    auto *loadBtn = new QPushButton(QStringLiteral("Load && Apply .sav"), w);
    loadBtn->setObjectName(QStringLiteral("nvlLoadBtn"));
    connect(loadBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onNvlLoadProfile);
    actRow->addWidget(loadBtn);
    actRow->addStretch();
    lay->addLayout(actRow);

    nvlTable_ = makeReadOnlyTable(
        w, QStringLiteral("nvlTable"),
        QStringList() << QStringLiteral("Field") << QStringLiteral("Value"));
    lay->addWidget(nvlTable_, 1);
    return w;
}

QWidget *R9D08XocPmToolsPanel::buildPm0Tab() {
    auto *w = new QWidget(tabs_);
    w->setObjectName(QStringLiteral("tabPm0"));
    auto *lay = new QVBoxLayout(w);

    auto *ctrl = new QHBoxLayout();
    pm0IsArlCheck_ = new QCheckBox(QStringLiteral("ARL Granular"), w);
    pm0IsArlCheck_->setObjectName(QStringLiteral("pm0IsArlCheck"));
    ctrl->addWidget(pm0IsArlCheck_);

    ctrl->addWidget(new QLabel(QStringLiteral("BCLK (0=100):"), w));
    pm0BclkSpin_ = new QDoubleSpinBox(w);
    pm0BclkSpin_->setObjectName(QStringLiteral("pm0BclkSpin"));
    pm0BclkSpin_->setRange(0.0, 1000.0);
    pm0BclkSpin_->setDecimals(2);
    pm0BclkSpin_->setValue(100.0);
    ctrl->addWidget(pm0BclkSpin_);

    ctrl->addWidget(new QLabel(QStringLiteral("TCC (C):"), w));
    pm0TccSpin_ = new QSpinBox(w);
    pm0TccSpin_->setObjectName(QStringLiteral("pm0TccSpin"));
    pm0TccSpin_->setRange(50, 130);
    pm0TccSpin_->setValue(100);
    ctrl->addWidget(pm0TccSpin_);

    ctrl->addWidget(new QLabel(QStringLiteral("Energy Unit (J):"), w));
    pm0EnergyUnitSpin_ = new QDoubleSpinBox(w);
    pm0EnergyUnitSpin_->setObjectName(QStringLiteral("pm0EnergyUnitSpin"));
    pm0EnergyUnitSpin_->setRange(0.00000001, 1.0);
    pm0EnergyUnitSpin_->setDecimals(8);
    pm0EnergyUnitSpin_->setSingleStep(0.00001);
    pm0EnergyUnitSpin_->setValue(0.00006104);
    ctrl->addWidget(pm0EnergyUnitSpin_);

    auto *initBtn = new QPushButton(QStringLiteral("Init PM0"), w);
    initBtn->setObjectName(QStringLiteral("pm0InitBtn"));
    connect(initBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onPm0Init);
    ctrl->addWidget(initBtn);

    auto *tickBtn = new QPushButton(QStringLiteral("Sample Tick"), w);
    tickBtn->setObjectName(QStringLiteral("pm0SampleBtn"));
    connect(tickBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onPm0SampleTick);
    ctrl->addWidget(tickBtn);

    pm0PollBtn_ = new QPushButton(QStringLiteral("Start 1000ms Poll"), w);
    pm0PollBtn_->setObjectName(QStringLiteral("pm0PollBtn"));
    pm0PollBtn_->setCheckable(true);
    connect(pm0PollBtn_, &QPushButton::toggled, this, &R9D08XocPmToolsPanel::onPm0TogglePoll);
    ctrl->addWidget(pm0PollBtn_);
    lay->addLayout(ctrl);

    pm0SummaryLabel_ = new QLabel(QStringLiteral("PM0 idle (Read-Only telemetry)."), w);
    pm0SummaryLabel_->setObjectName(QStringLiteral("pm0SummaryLabel"));
    lay->addWidget(pm0SummaryLabel_);

    pm0Table_ = makeReadOnlyTable(
        w, QStringLiteral("pm0Table"),
        QStringList() << QStringLiteral("Core") << QStringLiteral("Ratio")
                      << QStringLiteral("Freq (MHz)") << QStringLiteral("VID (mV)")
                      << QStringLiteral("DTS (C)") << QStringLiteral("Eff Freq (MHz)"));
    lay->addWidget(pm0Table_, 1);
    return w;
}

QWidget *R9D08XocPmToolsPanel::buildPm2Tab() {
    auto *w = new QWidget(tabs_);
    w->setObjectName(QStringLiteral("tabPm2"));
    auto *lay = new QVBoxLayout(w);

    auto *ctrl = new QHBoxLayout();
    ctrl->addWidget(new QLabel(QStringLiteral("BCLK (MHz):"), w));
    pm2BclkSpin_ = new QDoubleSpinBox(w);
    pm2BclkSpin_->setObjectName(QStringLiteral("pm2BclkSpin"));
    pm2BclkSpin_->setRange(0.0, 1000.0);
    pm2BclkSpin_->setValue(100.0);
    ctrl->addWidget(pm2BclkSpin_);

    ctrl->addWidget(new QLabel(QStringLiteral("TCC (C):"), w));
    pm2TccSpin_ = new QSpinBox(w);
    pm2TccSpin_->setObjectName(QStringLiteral("pm2TccSpin"));
    pm2TccSpin_->setRange(50, 130);
    pm2TccSpin_->setValue(100);
    ctrl->addWidget(pm2TccSpin_);

    ctrl->addWidget(new QLabel(QStringLiteral("OCMB Max Polls (Q11):"), w));
    pm2MaxPollsSpin_ = new QSpinBox(w);
    pm2MaxPollsSpin_->setObjectName(QStringLiteral("pm2MaxPollsSpin"));
    pm2MaxPollsSpin_->setRange(1, 2000);
    pm2MaxPollsSpin_->setValue(static_cast<int>(kDefaultOcmbMaxPolls));
    ctrl->addWidget(pm2MaxPollsSpin_);

    auto *tickBtn = new QPushButton(QStringLiteral("Sample PM2 Tick"), w);
    tickBtn->setObjectName(QStringLiteral("pm2SampleBtn"));
    connect(tickBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onPm2SampleTick);
    ctrl->addWidget(tickBtn);

    pm2PollBtn_ = new QPushButton(QStringLiteral("Start Poll"), w);
    pm2PollBtn_->setObjectName(QStringLiteral("pm2PollBtn"));
    pm2PollBtn_->setCheckable(true);
    connect(pm2PollBtn_, &QPushButton::toggled, this, &R9D08XocPmToolsPanel::onPm2TogglePoll);
    ctrl->addWidget(pm2PollBtn_);
    ctrl->addStretch();
    lay->addLayout(ctrl);

    pm2SummaryLabel_ = new QLabel(QStringLiteral("PM2 GNR-SP idle (bounded OCMB 0x1c)."), w);
    pm2SummaryLabel_->setObjectName(QStringLiteral("pm2SummaryLabel"));
    lay->addWidget(pm2SummaryLabel_);

    pm2Table_ = makeReadOnlyTable(
        w, QStringLiteral("pm2Table"),
        QStringList() << QStringLiteral("Core") << QStringLiteral("Ratio")
                      << QStringLiteral("Freq (MHz)") << QStringLiteral("VID (mV)")
                      << QStringLiteral("DTS (C)") << QStringLiteral("OCMB 0x1c"));
    lay->addWidget(pm2Table_, 1);
    return w;
}

QWidget *R9D08XocPmToolsPanel::buildPm3Tab() {
    auto *w = new QWidget(tabs_);
    w->setObjectName(QStringLiteral("tabPm3"));
    auto *lay = new QVBoxLayout(w);

    auto *ctrl = new QHBoxLayout();
    ctrl->addWidget(new QLabel(QStringLiteral("Board:"), w));
    pm3MoboEdit_ = new QLineEdit(QStringLiteral("GENERIC_BOARD"), w);
    pm3MoboEdit_->setObjectName(QStringLiteral("pm3MoboEdit"));
    ctrl->addWidget(pm3MoboEdit_);

    pm3UseAdcCheck_ = new QCheckBox(QStringLiteral("Use ADC (VZEDC)"), w);
    pm3UseAdcCheck_->setObjectName(QStringLiteral("pm3UseAdcCheck"));
    ctrl->addWidget(pm3UseAdcCheck_);

    ctrl->addWidget(new QLabel(QStringLiteral("BCLK:"), w));
    pm3BclkSpin_ = new QDoubleSpinBox(w);
    pm3BclkSpin_->setObjectName(QStringLiteral("pm3BclkSpin"));
    pm3BclkSpin_->setRange(0.0, 1000.0);
    pm3BclkSpin_->setValue(100.0);
    ctrl->addWidget(pm3BclkSpin_);

    ctrl->addWidget(new QLabel(QStringLiteral("TCC:"), w));
    pm3TccSpin_ = new QSpinBox(w);
    pm3TccSpin_->setObjectName(QStringLiteral("pm3TccSpin"));
    pm3TccSpin_->setRange(50, 130);
    pm3TccSpin_->setValue(100);
    ctrl->addWidget(pm3TccSpin_);

    ctrl->addWidget(new QLabel(QStringLiteral("CCDs:"), w));
    pm3CcdCountSpin_ = new QSpinBox(w);
    pm3CcdCountSpin_->setObjectName(QStringLiteral("pm3CcdCountSpin"));
    pm3CcdCountSpin_->setRange(1, 2);
    pm3CcdCountSpin_->setValue(2);
    ctrl->addWidget(pm3CcdCountSpin_);

    auto *initBtn = new QPushButton(QStringLiteral("Init PM3 (MSR 0x196)"), w);
    initBtn->setObjectName(QStringLiteral("pm3InitBtn"));
    connect(initBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onPm3Init);
    ctrl->addWidget(initBtn);

    auto *tickBtn = new QPushButton(QStringLiteral("Sample PM3 Tick"), w);
    tickBtn->setObjectName(QStringLiteral("pm3SampleBtn"));
    connect(tickBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onPm3SampleTick);
    ctrl->addWidget(tickBtn);

    pm3PollBtn_ = new QPushButton(QStringLiteral("Start Poll"), w);
    pm3PollBtn_->setObjectName(QStringLiteral("pm3PollBtn"));
    pm3PollBtn_->setCheckable(true);
    connect(pm3PollBtn_, &QPushButton::toggled, this, &R9D08XocPmToolsPanel::onPm3TogglePoll);
    ctrl->addWidget(pm3PollBtn_);
    lay->addLayout(ctrl);

    pm3SummaryLabel_ = new QLabel(
        QStringLiteral("PM3 NVL idle (MSR 0x196 fast path + 0x198 fallback + tick%15 OCMB 0x1c)."), w);
    pm3SummaryLabel_->setObjectName(QStringLiteral("pm3SummaryLabel"));
    lay->addWidget(pm3SummaryLabel_);

    pm3Table_ = makeReadOnlyTable(
        w, QStringLiteral("pm3Table"),
        QStringList() << QStringLiteral("Core") << QStringLiteral("Source")
                      << QStringLiteral("Ratio") << QStringLiteral("Freq (MHz)")
                      << QStringLiteral("VID (mV)") << QStringLiteral("DTS (C)")
                      << QStringLiteral("OCMB 0x1c"));
    lay->addWidget(pm3Table_, 1);
    return w;
}

QWidget *R9D08XocPmToolsPanel::buildPerfBiasTab() {
    auto *w = new QWidget(tabs_);
    w->setObjectName(QStringLiteral("tabPerfBias"));
    auto *lay = new QVBoxLayout(w);

    // 1. Intel GB Bias (MSR 0x48 bit 1)
    auto *gIntel = new QGroupBox(QStringLiteral("Intel GB Bias (intel_perfbias -- MSR 0x48 bit 1)"), w);
    auto *lIntel = new QHBoxLayout(gIntel);
    pbIntelEnableCheck_ = new QCheckBox(QStringLiteral("Enable STIBP Bit 1"), gIntel);
    pbIntelEnableCheck_->setObjectName(QStringLiteral("pbIntelEnableCheck"));
    lIntel->addWidget(pbIntelEnableCheck_);
    auto *readIntelBtn = new QPushButton(QStringLiteral("Read Status"), gIntel);
    readIntelBtn->setObjectName(QStringLiteral("pbIntelReadBtn"));
    connect(readIntelBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onPerfBiasReadIntel);
    lIntel->addWidget(readIntelBtn);
    auto *applyIntelBtn = new QPushButton(QStringLiteral("Apply Intel PerfBias"), gIntel);
    applyIntelBtn->setObjectName(QStringLiteral("pbIntelApplyBtn"));
    connect(applyIntelBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onPerfBiasApplyIntel);
    lIntel->addWidget(applyIntelBtn);
    pbIntelStateLabel_ = new QLabel(QStringLiteral("State: unknown"), gIntel);
    pbIntelStateLabel_->setObjectName(QStringLiteral("pbIntelStateLabel"));
    lIntel->addWidget(pbIntelStateLabel_);
    lIntel->addStretch();
    lay->addWidget(gIntel);

    // 2. ARL Perf Bias (8 presets)
    auto *gArl = new QGroupBox(QStringLiteral("ARL Perf Bias (arl_perf_bias -- MSR 0x48/0x1a4/0x1320..0x1327)"), w);
    auto *lArl = new QHBoxLayout(gArl);
    pbArlPresetCombo_ = new QComboBox(gArl);
    pbArlPresetCombo_->setObjectName(QStringLiteral("pbArlPresetCombo"));
    const ArlPerfBiasPreset arlPresets[8] = {
        ArlPerfBiasPreset::GbBias, ArlPerfBiasPreset::R23CbBias,
        ArlPerfBiasPreset::ThreeDMark, ArlPerfBiasPreset::YCruncher1B,
        ArlPerfBiasPreset::YCruncher2_5B, ArlPerfBiasPreset::R24CbBias,
        ArlPerfBiasPreset::SevenZip, ArlPerfBiasPreset::Default
    };
    for (std::size_t i = 0; i < 8u; ++i) {
        pbArlPresetCombo_->addItem(QString::fromLatin1(ArlPerfBiasTool::presetLabel(arlPresets[i])),
                                   static_cast<int>(arlPresets[i]));
    }
    lArl->addWidget(pbArlPresetCombo_);
    auto *applyArlBtn = new QPushButton(QStringLiteral("Apply ARL Preset"), gArl);
    applyArlBtn->setObjectName(QStringLiteral("pbArlApplyBtn"));
    connect(applyArlBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onPerfBiasApplyArl);
    lArl->addWidget(applyArlBtn);
    lArl->addStretch();
    lay->addWidget(gArl);

    // 3. GNR-SP Perf Bias (8 presets + L1/LLC invalidation)
    auto *gGnr = new QGroupBox(QStringLiteral("GNR-SP Perf Bias (gnr_sp_perf_bias -- MSR 0x6d/0xcd/0x1a9 + L1/LLC Flush)"), w);
    auto *lGnr = new QHBoxLayout(gGnr);
    pbGnrPresetCombo_ = new QComboBox(gGnr);
    pbGnrPresetCombo_->setObjectName(QStringLiteral("pbGnrPresetCombo"));
    const GnrSpPerfBiasPreset gnrPresets[8] = {
        GnrSpPerfBiasPreset::GbBias, GnrSpPerfBiasPreset::CbBias,
        GnrSpPerfBiasPreset::YCruncher1B, GnrSpPerfBiasPreset::YCruncher2_5B,
        GnrSpPerfBiasPreset::GpuPi, GnrSpPerfBiasPreset::ThreeDMark,
        GnrSpPerfBiasPreset::SevenZip, GnrSpPerfBiasPreset::Default
    };
    for (std::size_t i = 0; i < 8u; ++i) {
        pbGnrPresetCombo_->addItem(QString::fromLatin1(GnrSpPerfBiasTool::presetLabel(gnrPresets[i])),
                                   static_cast<int>(gnrPresets[i]));
    }
    lGnr->addWidget(pbGnrPresetCombo_);
    auto *prevGnrBtn = new QPushButton(QStringLiteral("Preview MSR Table"), gGnr);
    prevGnrBtn->setObjectName(QStringLiteral("pbGnrPreviewBtn"));
    connect(prevGnrBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onPerfBiasPreviewGnr);
    lGnr->addWidget(prevGnrBtn);
    auto *applyGnrBtn = new QPushButton(QStringLiteral("Apply GNR-SP Preset"), gGnr);
    applyGnrBtn->setObjectName(QStringLiteral("pbGnrApplyBtn"));
    connect(applyGnrBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onPerfBiasApplyGnr);
    lGnr->addWidget(applyGnrBtn);
    lGnr->addStretch();
    lay->addWidget(gGnr);

    pbTable_ = makeReadOnlyTable(
        w, QStringLiteral("pbTable"),
        QStringList() << QStringLiteral("Field / MSR") << QStringLiteral("Value"));
    lay->addWidget(pbTable_, 1);
    return w;
}

QWidget *R9D08XocPmToolsPanel::buildArcOcTab() {
    auto *w = new QWidget(tabs_);
    w->setObjectName(QStringLiteral("tabArcOc"));
    auto *lay = new QVBoxLayout(w);

    auto *topRow = new QHBoxLayout();
    auto *initBtn = new QPushButton(QStringLiteral("Init / Probe IGCL"), w);
    initBtn->setObjectName(QStringLiteral("arcInitBtn"));
    connect(initBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onArcOcInit);
    topRow->addWidget(initBtn);

    auto *refBtn = new QPushButton(QStringLiteral("Refresh"), w);
    refBtn->setObjectName(QStringLiteral("arcRefreshBtn"));
    connect(refBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onArcOcRefresh);
    topRow->addWidget(refBtn);

    auto *closeBtn = new QPushButton(QStringLiteral("Close IGCL"), w);
    closeBtn->setObjectName(QStringLiteral("arcCloseBtn"));
    connect(closeBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onArcOcClose);
    topRow->addWidget(closeBtn);

    arcSummaryLabel_ = new QLabel(QStringLiteral("IGCL not initialized (Q01 exit(0) guard active)."), w);
    arcSummaryLabel_->setObjectName(QStringLiteral("arcSummaryLabel"));
    topRow->addWidget(arcSummaryLabel_, 1);
    lay->addLayout(topRow);

    auto *grid = new QGridLayout();
    arcFreqOffsetSpin_ = new QDoubleSpinBox(w);
    arcFreqOffsetSpin_->setObjectName(QStringLiteral("arcFreqOffsetSpin"));
    arcFreqOffsetSpin_->setRange(-1000.0, 1000.0);
    arcVoltOffsetSpin_ = new QDoubleSpinBox(w);
    arcVoltOffsetSpin_->setObjectName(QStringLiteral("arcVoltOffsetSpin"));
    arcVoltOffsetSpin_->setRange(-0.5, 0.5);
    arcVoltOffsetSpin_->setDecimals(3);
    arcVoltOffsetSpin_->setSingleStep(0.01);
    arcLockFreqSpin_ = new QDoubleSpinBox(w);
    arcLockFreqSpin_->setObjectName(QStringLiteral("arcLockFreqSpin"));
    arcLockFreqSpin_->setRange(0.0, 5000.0);
    arcLockVoltSpin_ = new QDoubleSpinBox(w);
    arcLockVoltSpin_->setObjectName(QStringLiteral("arcLockVoltSpin"));
    arcLockVoltSpin_->setRange(0.0, 2.0);
    arcLockVoltSpin_->setDecimals(3);
    arcPowerLimitSpin_ = new QDoubleSpinBox(w);
    arcPowerLimitSpin_->setObjectName(QStringLiteral("arcPowerLimitSpin"));
    arcPowerLimitSpin_->setRange(0.0, 1000.0);
    arcPowerLimitSpin_->setValue(225.0);
    arcTempLimitSpin_ = new QDoubleSpinBox(w);
    arcTempLimitSpin_->setObjectName(QStringLiteral("arcTempLimitSpin"));
    arcTempLimitSpin_->setRange(40.0, 115.0);
    arcTempLimitSpin_->setValue(90.0);
    arcUseLockCheck_ = new QCheckBox(QStringLiteral("Use Lock Mode"), w);
    arcUseLockCheck_->setObjectName(QStringLiteral("arcUseLockCheck"));

    grid->addWidget(new QLabel(QStringLiteral("Freq Offset (MHz):"), w), 0, 0);
    grid->addWidget(arcFreqOffsetSpin_, 0, 1);
    grid->addWidget(new QLabel(QStringLiteral("Volt Offset (V):"), w), 0, 2);
    grid->addWidget(arcVoltOffsetSpin_, 0, 3);
    grid->addWidget(new QLabel(QStringLiteral("Lock Freq (MHz):"), w), 1, 0);
    grid->addWidget(arcLockFreqSpin_, 1, 1);
    grid->addWidget(new QLabel(QStringLiteral("Lock Volt (V):"), w), 1, 2);
    grid->addWidget(arcLockVoltSpin_, 1, 3);
    grid->addWidget(new QLabel(QStringLiteral("Power Limit (W):"), w), 2, 0);
    grid->addWidget(arcPowerLimitSpin_, 2, 1);
    grid->addWidget(new QLabel(QStringLiteral("Temp Limit (C):"), w), 2, 2);
    grid->addWidget(arcTempLimitSpin_, 2, 3);
    grid->addWidget(arcUseLockCheck_, 3, 0, 1, 2);

    auto *applyBtn = new QPushButton(QStringLiteral("Apply ARC OC"), w);
    applyBtn->setObjectName(QStringLiteral("arcApplyBtn"));
    connect(applyBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onArcOcApply);
    grid->addWidget(applyBtn, 3, 2, 1, 2);
    lay->addLayout(grid);

    arcTable_ = makeReadOnlyTable(
        w, QStringLiteral("arcTable"),
        QStringList() << QStringLiteral("Field") << QStringLiteral("Value"));
    lay->addWidget(arcTable_, 1);
    return w;
}

QWidget *R9D08XocPmToolsPanel::buildHgsTab() {
    auto *w = new QWidget(tabs_);
    w->setObjectName(QStringLiteral("tabHgs"));
    auto *lay = new QVBoxLayout(w);

    auto *row1 = new QHBoxLayout();
    row1->addWidget(new QLabel(QStringLiteral("Row (CCP 0..11):"), w));
    hgsRowSpin_ = new QSpinBox(w);
    hgsRowSpin_->setObjectName(QStringLiteral("hgsRowSpin"));
    hgsRowSpin_->setRange(0, static_cast<int>(IntelHgsTool::kMaxRows) - 1);
    row1->addWidget(hgsRowSpin_);

    row1->addWidget(new QLabel(QStringLiteral("Class (0..3):"), w));
    hgsClassSpin_ = new QSpinBox(w);
    hgsClassSpin_->setObjectName(QStringLiteral("hgsClassSpin"));
    hgsClassSpin_->setRange(0, static_cast<int>(IntelHgsTool::kMaxClasses) - 1);
    row1->addWidget(hgsClassSpin_);

    row1->addWidget(new QLabel(QStringLiteral("Max Polls:"), w));
    hgsMaxPollsSpin_ = new QSpinBox(w);
    hgsMaxPollsSpin_->setObjectName(QStringLiteral("hgsMaxPollsSpin"));
    hgsMaxPollsSpin_->setRange(1, 2000);
    hgsMaxPollsSpin_->setValue(static_cast<int>(kDefaultOcmbMaxPolls));
    row1->addWidget(hgsMaxPollsSpin_);

    auto *probeBtn = new QPushButton(QStringLiteral("Probe Support"), w);
    probeBtn->setObjectName(QStringLiteral("hgsProbeBtn"));
    connect(probeBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onHgsProbeSupport);
    row1->addWidget(probeBtn);

    auto *readBtn = new QPushButton(QStringLiteral("Read Row"), w);
    readBtn->setObjectName(QStringLiteral("hgsReadRowBtn"));
    connect(readBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onHgsReadRow);
    row1->addWidget(readBtn);

    auto *readAllBtn = new QPushButton(QStringLiteral("Read All Rows (0..11)"), w);
    readAllBtn->setObjectName(QStringLiteral("hgsReadAllBtn"));
    connect(readAllBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onHgsReadAllRows);
    row1->addWidget(readAllBtn);

    hgsSupportLabel_ = new QLabel(QStringLiteral("Support: unknown"), w);
    hgsSupportLabel_->setObjectName(QStringLiteral("hgsSupportLabel"));
    row1->addWidget(hgsSupportLabel_);
    row1->addStretch();
    lay->addLayout(row1);

    auto *row2 = new QHBoxLayout();
    row2->addWidget(new QLabel(QStringLiteral("Perf Val (0..255):"), w));
    hgsPerfValSpin_ = new QSpinBox(w);
    hgsPerfValSpin_->setObjectName(QStringLiteral("hgsPerfValSpin"));
    hgsPerfValSpin_->setRange(0, 255);
    row2->addWidget(hgsPerfValSpin_);

    row2->addWidget(new QLabel(QStringLiteral("EE Val (0..255):"), w));
    hgsEeValSpin_ = new QSpinBox(w);
    hgsEeValSpin_->setObjectName(QStringLiteral("hgsEeValSpin"));
    hgsEeValSpin_->setRange(0, 255);
    row2->addWidget(hgsEeValSpin_);

    hgsPerfNoOvCheck_ = new QCheckBox(QStringLiteral("Perf No-Override (bit30)"), w);
    hgsPerfNoOvCheck_->setObjectName(QStringLiteral("hgsPerfNoOvCheck"));
    row2->addWidget(hgsPerfNoOvCheck_);

    hgsEeNoOvCheck_ = new QCheckBox(QStringLiteral("EE No-Override (bit31)"), w);
    hgsEeNoOvCheck_->setObjectName(QStringLiteral("hgsEeNoOvCheck"));
    row2->addWidget(hgsEeNoOvCheck_);

    auto *writeBtn = new QPushButton(QStringLiteral("Write HGS Row"), w);
    writeBtn->setObjectName(QStringLiteral("hgsWriteBtn"));
    connect(writeBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onHgsWriteRow);
    row2->addWidget(writeBtn);
    row2->addStretch();
    lay->addLayout(row2);

    hgsTable_ = makeReadOnlyTable(
        w, QStringLiteral("hgsTable"),
        QStringList() << QStringLiteral("Row") << QStringLiteral("Class")
                      << QStringLiteral("Perf Raw") << QStringLiteral("EE Raw")
                      << QStringLiteral("Perf Override") << QStringLiteral("EE Override"));
    lay->addWidget(hgsTable_, 1);
    return w;
}

QWidget *R9D08XocPmToolsPanel::buildPerfMetricsTab() {
    auto *w = new QWidget(tabs_);
    w->setObjectName(QStringLiteral("tabPerfMetrics"));
    auto *lay = new QVBoxLayout(w);

    auto *ctrl = new QHBoxLayout();
    auto *availBtn = new QPushButton(QStringLiteral("Check Avail (MSR 0x345)"), w);
    availBtn->setObjectName(QStringLiteral("perfMetricAvailBtn"));
    connect(availBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onPerfMetricsCheckAvail);
    ctrl->addWidget(availBtn);

    auto *enBtn = new QPushButton(QStringLiteral("Enable Counters"), w);
    enBtn->setObjectName(QStringLiteral("perfMetricEnableBtn"));
    connect(enBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onPerfMetricsEnable);
    ctrl->addWidget(enBtn);

    auto *disBtn = new QPushButton(QStringLiteral("Disable Counters"), w);
    disBtn->setObjectName(QStringLiteral("perfMetricDisableBtn"));
    connect(disBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onPerfMetricsDisable);
    ctrl->addWidget(disBtn);

    auto *sampleBtn = new QPushButton(QStringLiteral("Sample Now"), w);
    sampleBtn->setObjectName(QStringLiteral("perfMetricSampleBtn"));
    connect(sampleBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onPerfMetricsSample);
    ctrl->addWidget(sampleBtn);

    auto *clearBtn = new QPushButton(QStringLiteral("Clear Stats"), w);
    clearBtn->setObjectName(QStringLiteral("perfMetricClearBtn"));
    connect(clearBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onPerfMetricsClearStats);
    ctrl->addWidget(clearBtn);

    perfMetricPollBtn_ = new QPushButton(QStringLiteral("Start 2000ms Poll"), w);
    perfMetricPollBtn_->setObjectName(QStringLiteral("perfMetricPollBtn"));
    perfMetricPollBtn_->setCheckable(true);
    connect(perfMetricPollBtn_, &QPushButton::toggled, this, &R9D08XocPmToolsPanel::onPerfMetricsTogglePoll);
    ctrl->addWidget(perfMetricPollBtn_);
    ctrl->addStretch();
    lay->addLayout(ctrl);

    perfMetricSummaryLabel_ = new QLabel(QStringLiteral("PerfMetrics idle (Q09 SDM order fixed in Safe mode)."), w);
    perfMetricSummaryLabel_->setObjectName(QStringLiteral("perfMetricSummaryLabel"));
    lay->addWidget(perfMetricSummaryLabel_);

    perfMetricTable_ = makeReadOnlyTable(
        w, QStringLiteral("perfMetricTable"),
        QStringList() << QStringLiteral("Row")
                      << QStringLiteral("Retiring%") << QStringLiteral("Bad_Speculation%")
                      << QStringLiteral("Frontend_Bound%") << QStringLiteral("Backend_Bound%")
                      << QStringLiteral("Heavy_Operations%") << QStringLiteral("Branch_Mispredicts%")
                      << QStringLiteral("Fetch_Latency%") << QStringLiteral("Memory_Bound%"));
    lay->addWidget(perfMetricTable_, 1);
    return w;
}

QWidget *R9D08XocPmToolsPanel::buildHedtToolsTab() {
    auto *inner = new QWidget();
    inner->setObjectName(QStringLiteral("tabHedtTools"));
    auto *lay = new QVBoxLayout(inner);

    // A. HEDT Skewed Voltage / Ratio + Hotkey Loop
    auto *gHedt = new QGroupBox(QStringLiteral("Intel HEDT Voltage && Ratio Skew (intel_hedt_window)"), inner);
    auto *lHedt = new QGridLayout(gHedt);
    hedtTargetMvSpin_ = new QDoubleSpinBox(gHedt);
    hedtTargetMvSpin_->setObjectName(QStringLiteral("hedtTargetMvSpin"));
    hedtTargetMvSpin_->setRange(1.0, 3500.0);
    hedtTargetMvSpin_->setValue(1200.0);

    hedtSkewModeCombo_ = new QComboBox(gHedt);
    hedtSkewModeCombo_->setObjectName(QStringLiteral("hedtSkewModeCombo"));
    hedtSkewModeCombo_->addItem(QStringLiteral("Normal Linear Skew (+5mV)"));
    hedtSkewModeCombo_->addItem(QStringLiteral("Conservative Mid Skew"));

    auto *applyVSkewBtn = new QPushButton(QStringLiteral("Apply Voltage Skew"), gHedt);
    applyVSkewBtn->setObjectName(QStringLiteral("hedtApplyVSkewBtn"));
    connect(applyVSkewBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onHedtApplyVoltageSkew);

    hedtBaseRatioSpin_ = new QSpinBox(gHedt);
    hedtBaseRatioSpin_->setObjectName(QStringLiteral("hedtBaseRatioSpin"));
    hedtBaseRatioSpin_->setRange(1, 120);
    hedtBaseRatioSpin_->setValue(55);

    hedtPctWorstSpin_ = new QSpinBox(gHedt);
    hedtPctWorstSpin_->setObjectName(QStringLiteral("hedtPctWorstSpin"));
    hedtPctWorstSpin_->setRange(0, 100);
    hedtPctWorstSpin_->setValue(25);

    auto *applyRSkewBtn = new QPushButton(QStringLiteral("Apply Ratio Skew"), gHedt);
    applyRSkewBtn->setObjectName(QStringLiteral("hedtApplyRSkewBtn"));
    connect(applyRSkewBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onHedtApplyRatioSkew);

    auto *hotkeyBtn = new QPushButton(QStringLiteral("Test Hotkey Loop (Q16)"), gHedt);
    hotkeyBtn->setObjectName(QStringLiteral("hedtHotkeyBtn"));
    connect(hotkeyBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onHedtTestHotkeyLoop);

    lHedt->addWidget(new QLabel(QStringLiteral("Target mV:"), gHedt), 0, 0);
    lHedt->addWidget(hedtTargetMvSpin_, 0, 1);
    lHedt->addWidget(hedtSkewModeCombo_, 0, 2);
    lHedt->addWidget(applyVSkewBtn, 0, 3);
    lHedt->addWidget(new QLabel(QStringLiteral("Base Ratio:"), gHedt), 1, 0);
    lHedt->addWidget(hedtBaseRatioSpin_, 1, 1);
    lHedt->addWidget(new QLabel(QStringLiteral("Worst %:"), gHedt), 1, 2);
    lHedt->addWidget(hedtPctWorstSpin_, 1, 3);
    lHedt->addWidget(applyRSkewBtn, 2, 0, 1, 2);
    lHedt->addWidget(hotkeyBtn, 2, 2, 1, 2);
    lay->addWidget(gHedt);

    // B. Freq Validation (Tier-2, fixes Q02)
    auto *gFv = new QGroupBox(QStringLiteral("Frequency Validation (freq_valid -- fixes Q02)"), inner);
    auto *lFv = new QGridLayout(gFv);
    fvTargetCpuSpin_ = new QSpinBox(gFv);
    fvTargetCpuSpin_->setObjectName(QStringLiteral("fvTargetCpuSpin"));
    fvTargetCpuSpin_->setRange(0, 511);
    fvTargetCpuSpin_->setValue(static_cast<int>(ctx_.initialCpu));

    fvBaseRatioSpin_ = new QSpinBox(gFv);
    fvBaseRatioSpin_->setObjectName(QStringLiteral("fvBaseRatioSpin"));
    fvBaseRatioSpin_->setRange(1, 120);
    fvBaseRatioSpin_->setValue(30);

    fvValidRatioSpin_ = new QSpinBox(gFv);
    fvValidRatioSpin_->setObjectName(QStringLiteral("fvValidRatioSpin"));
    fvValidRatioSpin_->setRange(1, 120);
    fvValidRatioSpin_->setValue(60);

    fvHybridCheck_ = new QCheckBox(QStringLiteral("Hybrid (Atom 0x650=20)"), gFv);
    fvHybridCheck_->setObjectName(QStringLiteral("fvHybridCheck"));

    fvWindowNameEdit_ = new QLineEdit(QStringLiteral("cpuz_x64.exe"), gFv);
    fvWindowNameEdit_->setObjectName(QStringLiteral("fvWindowNameEdit"));

    fvRestoreRingDbCheck_ = new QCheckBox(QStringLiteral("Restore Ring DownBin"), gFv);
    fvRestoreRingDbCheck_->setObjectName(QStringLiteral("fvRestoreRingDbCheck"));

    auto *fvInitBtn = new QPushButton(QStringLiteral("Init (Save MSRs)"), gFv);
    fvInitBtn->setObjectName(QStringLiteral("fvInitBtn"));
    connect(fvInitBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onFreqValidInit);

    auto *fvApplyBtn = new QPushButton(QStringLiteral("Apply Validation Spike"), gFv);
    fvApplyBtn->setObjectName(QStringLiteral("fvApplyBtn"));
    connect(fvApplyBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onFreqValidApply);

    auto *fvRestoreBtn = new QPushButton(QStringLiteral("Close && Restore MSRs"), gFv);
    fvRestoreBtn->setObjectName(QStringLiteral("fvRestoreBtn"));
    connect(fvRestoreBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onFreqValidCloseRestore);

    lFv->addWidget(new QLabel(QStringLiteral("Target CPU:"), gFv), 0, 0);
    lFv->addWidget(fvTargetCpuSpin_, 0, 1);
    lFv->addWidget(new QLabel(QStringLiteral("Base Ratio:"), gFv), 0, 2);
    lFv->addWidget(fvBaseRatioSpin_, 0, 3);
    lFv->addWidget(new QLabel(QStringLiteral("Valid Ratio:"), gFv), 1, 0);
    lFv->addWidget(fvValidRatioSpin_, 1, 1);
    lFv->addWidget(new QLabel(QStringLiteral("Window:"), gFv), 1, 2);
    lFv->addWidget(fvWindowNameEdit_, 1, 3);
    lFv->addWidget(fvHybridCheck_, 2, 0, 1, 2);
    lFv->addWidget(fvRestoreRingDbCheck_, 2, 2, 1, 2);
    lFv->addWidget(fvInitBtn, 3, 0);
    lFv->addWidget(fvApplyBtn, 3, 1, 1, 2);
    lFv->addWidget(fvRestoreBtn, 3, 3);
    lay->addWidget(gFv);

    // C. Intel Report & MainWindow Launch Audit
    auto *gRep = new QGroupBox(QStringLiteral("Intel OC Report (16 Concerns / 15 GNR-SP Sections) && Launch Audit"), inner);
    auto *lRep = new QVBoxLayout(gRep);

    auto *rMeta = new QHBoxLayout();
    rMeta->addWidget(new QLabel(QStringLiteral("CPU:"), gRep));
    repCpuBrandEdit_ = new QLineEdit(QStringLiteral("Intel Processor"), gRep);
    repCpuBrandEdit_->setObjectName(QStringLiteral("repCpuBrandEdit"));
    rMeta->addWidget(repCpuBrandEdit_);
    rMeta->addWidget(new QLabel(QStringLiteral("Board:"), gRep));
    repMoboEdit_ = new QLineEdit(QStringLiteral("GENERIC_BOARD"), gRep);
    repMoboEdit_->setObjectName(QStringLiteral("repMoboEdit"));
    rMeta->addWidget(repMoboEdit_);
    rMeta->addWidget(new QLabel(QStringLiteral("VR Volt Limit (mV):"), gRep));
    repVrVoltLimitSpin_ = new QSpinBox(gRep);
    repVrVoltLimitSpin_->setObjectName(QStringLiteral("repVrVoltLimitSpin"));
    repVrVoltLimitSpin_->setRange(0, 3000);
    repVrVoltLimitSpin_->setValue(1720);
    rMeta->addWidget(repVrVoltLimitSpin_);
    repGnrSpCheck_ = new QCheckBox(QStringLiteral("GNR-SP (15 Sections)"), gRep);
    repGnrSpCheck_->setObjectName(QStringLiteral("repGnrSpCheck"));
    rMeta->addWidget(repGnrSpCheck_);
    lRep->addLayout(rMeta);

    auto *flagGrid = new QGridLayout();
    repPl1MaxedCheck_ = new QCheckBox(QStringLiteral("PL1 Maxed"), gRep); repPl1MaxedCheck_->setChecked(true);
    repPl2MaxedCheck_ = new QCheckBox(QStringLiteral("PL2 Maxed"), gRep); repPl2MaxedCheck_->setChecked(true);
    repTauMaxedCheck_ = new QCheckBox(QStringLiteral("TAU Maxed"), gRep); repTauMaxedCheck_->setChecked(true);
    repIccmaxDisCheck_ = new QCheckBox(QStringLiteral("ICCMAX Disabled"), gRep); repIccmaxDisCheck_->setChecked(true);
    repIccmaxMaxedCheck_ = new QCheckBox(QStringLiteral("ICCMAX Maxed"), gRep); repIccmaxMaxedCheck_->setChecked(true);
    repHgsEnCheck_ = new QCheckBox(QStringLiteral("HWGuidedSch En"), gRep); repHgsEnCheck_->setChecked(true);
    repRthDisCheck_ = new QCheckBox(QStringLiteral("RTH Disabled"), gRep); repRthDisCheck_->setChecked(true);
    repDynMemCheck_ = new QCheckBox(QStringLiteral("Dynamic_Mem En"), gRep); repDynMemCheck_->setChecked(true);
    repVrIccMaxedCheck_ = new QCheckBox(QStringLiteral("VR ICCMax Maxed"), gRep); repVrIccMaxedCheck_->setChecked(true);
    repVrFastIccMaxedCheck_ = new QCheckBox(QStringLiteral("VR Fast ICCMax"), gRep); repVrFastIccMaxedCheck_->setChecked(true);
    repVrTdcEnCheck_ = new QCheckBox(QStringLiteral("VR TDC Enabled"), gRep); repVrTdcEnCheck_->setChecked(false);
    repPppOverrideCheck_ = new QCheckBox(QStringLiteral("PPP Override"), gRep); repPppOverrideCheck_->setChecked(true);
    repEeTurboDisCheck_ = new QCheckBox(QStringLiteral("EE_Turbo Dis"), gRep); repEeTurboDisCheck_->setChecked(true);
    repRingEeDisCheck_ = new QCheckBox(QStringLiteral("Ring_EE Dis"), gRep); repRingEeDisCheck_->setChecked(true);
    repIaCepDisCheck_ = new QCheckBox(QStringLiteral("IA_CEP Dis"), gRep); repIaCepDisCheck_->setChecked(true);

    repPl1MaxedCheck_->setObjectName(QStringLiteral("repPl1MaxedCheck"));
    repVrTdcEnCheck_->setObjectName(QStringLiteral("repVrTdcEnCheck"));

    QCheckBox *flags[15] = {
        repPl1MaxedCheck_, repPl2MaxedCheck_, repTauMaxedCheck_, repIccmaxDisCheck_, repIccmaxMaxedCheck_,
        repHgsEnCheck_, repRthDisCheck_, repDynMemCheck_, repVrIccMaxedCheck_, repVrFastIccMaxedCheck_,
        repVrTdcEnCheck_, repPppOverrideCheck_, repEeTurboDisCheck_, repRingEeDisCheck_, repIaCepDisCheck_
    };
    for (int i = 0; i < 15; ++i) {
        flagGrid->addWidget(flags[i], i / 5, i % 5);
    }
    lRep->addLayout(flagGrid);

    auto *rBtns = new QHBoxLayout();
    auto *genRepBtn = new QPushButton(QStringLiteral("Generate Report"), gRep);
    genRepBtn->setObjectName(QStringLiteral("repGenerateBtn"));
    connect(genRepBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onIntelReportGenerate);
    rBtns->addWidget(genRepBtn);

    auto *saveRepBtn = new QPushButton(QStringLiteral("Save Report"), gRep);
    saveRepBtn->setObjectName(QStringLiteral("repSaveBtn"));
    connect(saveRepBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onIntelReportSave);
    rBtns->addWidget(saveRepBtn);

    rBtns->addWidget(new QLabel(QStringLiteral("Launch Platform:"), gRep));
    launchPlatformCombo_ = new QComboBox(gRep);
    launchPlatformCombo_->setObjectName(QStringLiteral("launchPlatformCombo"));
    launchPlatformCombo_->addItem(QStringLiteral("Intel Base (ADL/RPL)"));
    launchPlatformCombo_->addItem(QStringLiteral("Intel ARL"));
    launchPlatformCombo_->addItem(QStringLiteral("Intel GNR-SP"));
    launchPlatformCombo_->addItem(QStringLiteral("Intel NVL"));
    launchPlatformCombo_->addItem(QStringLiteral("AMD (Rejects Gated Actions)"));
    rBtns->addWidget(launchPlatformCombo_);

    auto *auditBtn = new QPushButton(QStringLiteral("Run Launch Audit"), gRep);
    auditBtn->setObjectName(QStringLiteral("launchAuditBtn"));
    connect(auditBtn, &QPushButton::clicked, this, &R9D08XocPmToolsPanel::onLaunchAuditRun);
    rBtns->addWidget(auditBtn);
    rBtns->addStretch();
    lRep->addLayout(rBtns);

    repTextView_ = new QPlainTextEdit(gRep);
    repTextView_->setObjectName(QStringLiteral("repTextView"));
    repTextView_->setReadOnly(true);
    repTextView_->setMaximumHeight(120);
    lRep->addWidget(repTextView_);
    lay->addWidget(gRep);

    hedtTable_ = makeReadOnlyTable(
        inner, QStringLiteral("hedtTable"),
        QStringList() << QStringLiteral("Item") << QStringLiteral("Value"));
    lay->addWidget(hedtTable_, 1);

    return wrapInScrollArea(inner, tabs_, QStringLiteral("tabHedtToolsScroll"));
}

// ============================================================================
// Shared Offline Capture JSON Load & Table Export
// ============================================================================

bool R9D08XocPmToolsPanel::loadOfflineCaptureJson(const QString &jsonText,
                                                  const QString &actionOverride,
                                                  const QString &boardOverride) {
    const QByteArray utf8Bytes = jsonText.toUtf8();
    const std::string utf8(utf8Bytes.constData(), static_cast<std::size_t>(utf8Bytes.size()));
    try {
        const capture_json::Json root =
            capture_json::Parser(utf8, core::BoardPanelCaptureMaxBytes).parse();
        capture_json::check(root.kind == capture_json::Json::Object,
                            "Expected JSON object for D08 offline capture");

        std::string board = boardOverride.toStdString();
        std::string action = actionOverride.toStdString();
        const capture_json::Json *inputs = &root;

        if (root.has("inputs") && root.at("inputs").kind == capture_json::Json::Object) {
            inputs = &root.at("inputs");
            if (board.empty() && root.has("board") && root.at("board").kind == capture_json::Json::String) {
                board = root.at("board").text;
            }
            if (action.empty() && root.has("action") && root.at("action").kind == capture_json::Json::String) {
                action = root.at("action").text;
            }
        } else {
            if (board.empty() && root.has("board") && root.at("board").kind == capture_json::Json::String) {
                board = root.at("board").text;
            }
            if (action.empty() && root.has("action") && root.at("action").kind == capture_json::Json::String) {
                action = root.at("action").text;
            }
        }

        if (action.empty()) {
            const int curTab = tabs_ ? tabs_->currentIndex() : 0;
            if (curTab >= 0 && curTab < TabCount) {
                if (board.empty()) board = kTabDefaultActions[curTab].defaultBoard;
                action = kTabDefaultActions[curTab].defaultAction;
            }
        }

        const PanelAction *hit = findS04bActionRelaxed(board, action);
        if (!hit || !hit->decode) {
            setStatus(QStringLiteral("Unknown D08 offline capture action: %1")
                          .arg(QString::fromStdString(action)),
                      true, -EINVAL);
            return false;
        }

        BoardPanelResult res;
        res.board = hit->board ? std::string(hit->board) : board;
        res.action = hit->name ? std::string(hit->name) : action;
        hit->decode(*inputs, res, nullptr);

        const int targetTab = tabIndexForS04bAction(res.action);
        QTableWidget *targetTable =
            (targetTab >= 0) ? tableForTab(targetTab) : activeTable();
        if (targetTab >= 0 && tabs_) {
            tabs_->setCurrentIndex(targetTab);
        }
        populateBoardResultTable(targetTable, res);

        const QString msg = QStringLiteral("Offline capture decoded (%1/%2): %3 (%4 fields, err=%5)")
                                .arg(QString::fromStdString(res.board),
                                     QString::fromStdString(res.action),
                                     QString::fromStdString(res.detail))
                                .arg(static_cast<unsigned>(res.fields.size()))
                                .arg(res.error);
        setStatus(msg, res.error != 0, res.error);
        return true;
    } catch (const std::exception &ex) {
        setStatus(QStringLiteral("Offline capture parse error: %1")
                      .arg(QString::fromUtf8(ex.what())),
                  true, -EINVAL);
        return false;
    }
}

bool R9D08XocPmToolsPanel::loadOfflineCaptureFile(const QString &filePath,
                                                  const QString &actionOverride,
                                                  const QString &boardOverride) {
    QString content;
    QString err;
    if (!r9ReadBoundedUtf8File(filePath, content, core::BoardPanelCaptureMaxBytes, &err)) {
        setStatus(QStringLiteral("Failed to read capture file: %1").arg(err), true, -EIO);
        return false;
    }
    return loadOfflineCaptureJson(content, actionOverride, boardOverride);
}

bool R9D08XocPmToolsPanel::exportCurrentTableCsv(const QString &directPath) {
    QTableWidget *table = activeTable();
    if (!table) {
        setStatus(QStringLiteral("No active table to export."), true, -EINVAL);
        return false;
    }
    const QString csv = r9ExportTableToCsv(table);
    QString err;
    const bool suppressed = suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS");
    const bool ok = r9SaveTextFileOrPrompt(
        this, QStringLiteral("Export D08 Table CSV"),
        QStringLiteral("CSV Files (*.csv);;All Files (*)"),
        csv, directPath, suppressed, &err);
    if (!ok) {
        if (!err.isEmpty()) {
            setStatus(QStringLiteral("CSV export failed: %1").arg(err), true, -EIO);
        }
        return false;
    }
    setStatus(QStringLiteral("Exported %1 rows to CSV.").arg(table->rowCount()), false, 0);
    return true;
}

bool R9D08XocPmToolsPanel::exportCurrentTableJson(const QString &directPath) {
    QTableWidget *table = activeTable();
    if (!table) {
        setStatus(QStringLiteral("No active table to export."), true, -EINVAL);
        return false;
    }
    const QString json = r9ExportTableToJson(table);
    QString err;
    const bool suppressed = suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS");
    const bool ok = r9SaveTextFileOrPrompt(
        this, QStringLiteral("Export D08 Table JSON"),
        QStringLiteral("JSON Files (*.json);;All Files (*)"),
        json, directPath, suppressed, &err);
    if (!ok) {
        if (!err.isEmpty()) {
            setStatus(QStringLiteral("JSON export failed: %1").arg(err), true, -EIO);
        }
        return false;
    }
    setStatus(QStringLiteral("Exported %1 rows to JSON.").arg(table->rowCount()), false, 0);
    return true;
}

void R9D08XocPmToolsPanel::onLoadOfflineCaptureClicked() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) {
        setStatus(QStringLiteral("File dialog suppressed; call loadOfflineCaptureFile/Json directly."),
                  true, -EINVAL);
        return;
    }
    const QString path = QFileDialog::getOpenFileName(
        this, QStringLiteral("Load D08 Offline Capture JSON"),
        QString(), QStringLiteral("JSON Files (*.json);;All Files (*)"));
    if (!path.isEmpty()) {
        (void)loadOfflineCaptureFile(path);
    }
}

void R9D08XocPmToolsPanel::onExportCsvClicked() {
    (void)exportCurrentTableCsv();
}

void R9D08XocPmToolsPanel::onExportJsonClicked() {
    (void)exportCurrentTableJson();
}

// ============================================================================
// 1. adl-xoc Slots
// ============================================================================

void R9D08XocPmToolsPanel::doAdlStepP(int delta) {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("ADL XOC P-core step requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    const bool risky = adlRiskyCheck_->isChecked();
    QString details = QStringLiteral("Step ADL P-core ratio by %1 (from %2) via MSR 0x1AD + OCMB.")
                          .arg(delta).arg(adlPRatioSpin_->value());
    if (risky) {
        details += QStringLiteral("\nWARNING: XOC! Risky! is checked -- LN2 2050 mV patch may trigger at 0 C!");
    }
    if (!confirmWrite(QStringLiteral("ADL XOC Step P-Core Ratio"), details)) return;
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("ADL XOC P-core step"));
    if (!bus) return;
    {
        QString genErr;
        int genRc = 0;
        if (!checkIntelLiveGen(ctx_.transports, kIntelGenAdlRpl,
                               QStringLiteral("ADL XOC P-core step"),
                               QStringLiteral("ADL/RPL"), genErr, genRc)) {
            setStatus(genErr, true, genRc);
            return;
        }
    }

    AdlXocProfile cur = adlCtl_.state();
    cur.pRatio = adlPRatioSpin_->value();
    cur.eRatio = adlERatioSpin_->value();
    cur.ringRatio = adlRingRatioSpin_->value();
    adlCtl_.setState(cur);
    adlCtl_.setXocRiskyChecked(risky);

    std::shared_ptr<R8VrmController> vrm6926 = resolvePrimaryVrm(R8VrmFactory::TypeVrm1356);
    const ActionStatus st = adlCtl_.stepBigCoreRatio(
        *bus, *vrm6926, delta, adlCore0TempSpin_->value(), executionMode());
    adlPRatioSpin_->setValue(adlCtl_.state().pRatio);
    appendOpsLogRows(adlTable_, QStringLiteral("adl-xoc stepBigCoreRatio"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("ADL P-core ratio updated to %1.").arg(adlCtl_.state().pRatio)
                  : QStringLiteral("ADL P-core ratio step failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::doAdlStepE(int delta) {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("ADL XOC E-core step requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    if (!confirmWrite(QStringLiteral("ADL XOC Step E-Core Ratio"),
                      QStringLiteral("Step ADL E-core ratio by %1 via MSR 0x650.").arg(delta))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("ADL XOC E-core step"));
    if (!bus) return;
    {
        QString genErr;
        int genRc = 0;
        if (!checkIntelLiveGen(ctx_.transports, kIntelGenAdlRpl,
                               QStringLiteral("ADL XOC E-core step"),
                               QStringLiteral("ADL/RPL"), genErr, genRc)) {
            setStatus(genErr, true, genRc);
            return;
        }
    }
    AdlXocProfile cur = adlCtl_.state();
    cur.eRatio = adlERatioSpin_->value();
    adlCtl_.setState(cur);

    const ActionStatus st = adlCtl_.stepSmallCoreRatio(*bus, delta);
    adlERatioSpin_->setValue(adlCtl_.state().eRatio);
    appendOpsLogRows(adlTable_, QStringLiteral("adl-xoc stepSmallCoreRatio"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("ADL E-core ratio updated to %1.").arg(adlCtl_.state().eRatio)
                  : QStringLiteral("ADL E-core step failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::doAdlStepRing(int delta) {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("ADL XOC Ring step requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    if (!confirmWrite(QStringLiteral("ADL XOC Step Ring Ratio"),
                      QStringLiteral("Step ADL Ring ratio by %1 via OCMB + MSR 0x620.").arg(delta))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("ADL XOC Ring step"));
    if (!bus) return;
    {
        QString genErr;
        int genRc = 0;
        if (!checkIntelLiveGen(ctx_.transports, kIntelGenAdlRpl,
                               QStringLiteral("ADL XOC Ring step"),
                               QStringLiteral("ADL/RPL"), genErr, genRc)) {
            setStatus(genErr, true, genRc);
            return;
        }
    }
    AdlXocProfile cur = adlCtl_.state();
    cur.ringRatio = adlRingRatioSpin_->value();
    adlCtl_.setState(cur);

    const ActionStatus st = adlCtl_.stepRingRatio(*bus, delta, executionMode());
    adlRingRatioSpin_->setValue(adlCtl_.state().ringRatio);
    appendOpsLogRows(adlTable_, QStringLiteral("adl-xoc stepRingRatio"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("ADL Ring ratio updated to %1.").arg(adlCtl_.state().ringRatio)
                  : QStringLiteral("ADL Ring step failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::onAdlStepPMinus() { doAdlStepP(-1); }
void R9D08XocPmToolsPanel::onAdlStepPPlus() { doAdlStepP(1); }
void R9D08XocPmToolsPanel::onAdlStepEMinus() { doAdlStepE(-1); }
void R9D08XocPmToolsPanel::onAdlStepEPlus() { doAdlStepE(1); }
void R9D08XocPmToolsPanel::onAdlStepRingMinus() { doAdlStepRing(-1); }
void R9D08XocPmToolsPanel::onAdlStepRingPlus() { doAdlStepRing(1); }

void R9D08XocPmToolsPanel::onAdlApplyVoltages() {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("ADL XOC Apply Voltages requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    AdlXocVoltages v;
    v.vcoreMv = adlVcoreSpin_->value();
    v.vrm2940Mv = adlVrm2940Spin_->value();
    v.ivrSaMv = adlIvrSaSpin_->value();
    v.ivrL2Mv = adlIvrL2Spin_->value();
    v.applyVcore = adlApplyVcoreCheck_->isChecked();
    v.applyVrm2940 = adlApplyVrm2940Check_->isChecked();
    v.applyIvrSa = adlApplyIvrSaCheck_->isChecked();
    v.applyIvrL2 = adlApplyIvrL2Check_->isChecked();

    if (!v.applyVcore && !v.applyVrm2940 && !v.applyIvrSa && !v.applyIvrL2) {
        setStatus(QStringLiteral("ADL XOC: select at least one voltage rail to apply."), true, -EINVAL);
        return;
    }
    if (!confirmWrite(QStringLiteral("ADL XOC Apply Voltages"),
                      QStringLiteral("Write selected ADL VRM / IVR voltages (VCore=%1, Aux=%2, SA=%3, L2=%4 mV)?")
                          .arg(v.vcoreMv).arg(v.vrm2940Mv).arg(v.ivrSaMv).arg(v.ivrL2Mv))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("ADL XOC Apply Voltages"));
    if (!bus) return;
    {
        QString genErr;
        int genRc = 0;
        if (!checkIntelLiveGen(ctx_.transports, kIntelGenAdlRpl,
                               QStringLiteral("ADL XOC Apply Voltages"),
                               QStringLiteral("ADL/RPL"), genErr, genRc)) {
            setStatus(genErr, true, genRc);
            return;
        }
    }
    std::shared_ptr<R8VrmController> vrm6926 = resolvePrimaryVrm(R8VrmFactory::TypeVrm1356);
    std::shared_ptr<R8VrmController> vrm2940 = resolveAuxVrm();
    const ActionStatus st = adlCtl_.applyVoltages(*bus, *vrm6926, *vrm2940, v, executionMode());
    appendOpsLogRows(adlTable_, QStringLiteral("adl-xoc applyVoltages"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("ADL XOC voltages applied.")
                  : QStringLiteral("ADL XOC voltage apply failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

bool R9D08XocPmToolsPanel::saveAdlProfileFile(const QString &filePath) {
    AdlXocProfile cur = adlCtl_.state();
    cur.vcoreMv = adlVcoreSpin_->value();
    cur.vrm2940Mv = adlVrm2940Spin_->value();
    cur.ivrSaMv = adlIvrSaSpin_->value();
    cur.ivrL2Mv = adlIvrL2Spin_->value();
    cur.pRatio = adlPRatioSpin_->value();
    cur.eRatio = adlERatioSpin_->value();
    cur.ringRatio = adlRingRatioSpin_->value();
    adlCtl_.setState(cur);

    std::shared_ptr<ProfileStore> store = resolveProfileStore();
    const ActionStatus st = adlCtl_.saveProfile(*store, filePath.toStdString());
    appendOpsLogRows(adlTable_, QStringLiteral("adl-xoc saveProfile"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("Saved ADL 7-line profile to %1.").arg(filePath)
                  : QStringLiteral("ADL profile save failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
    return st.error == 0;
}

bool R9D08XocPmToolsPanel::loadAdlProfileFile(const QString &filePath, bool applyToHardware) {
    R8LowLevelBus *bus = nullptr;
    std::shared_ptr<R8VrmController> vrm6926;
    std::shared_ptr<R8VrmController> vrm2940;
    if (applyToHardware) {
        if (!liveLowLevelBus()) {
            setStatus(QStringLiteral("ADL profile load+apply requires live low-level bus (-ENODEV)."), true, -ENODEV);
            return false;
        }
        if (!confirmWrite(QStringLiteral("ADL XOC Load & Apply Profile"),
                          QStringLiteral("Load %1 and apply VRM/IVR voltages to hardware?").arg(filePath))) {
            return false;
        }
        bus = requireIntelLiveBus(QStringLiteral("ADL profile load+apply"));
        if (!bus) return false;
        {
            QString genErr;
            int genRc = 0;
            if (!checkIntelLiveGen(ctx_.transports, kIntelGenAdlRpl,
                                   QStringLiteral("ADL profile load+apply"),
                                   QStringLiteral("ADL/RPL"), genErr, genRc)) {
                setStatus(genErr, true, genRc);
                return false;
            }
        }
        vrm6926 = resolvePrimaryVrm(R8VrmFactory::TypeVrm1356);
        vrm2940 = resolveAuxVrm();
    }
    std::shared_ptr<ProfileStore> store = resolveProfileStore();
    const std::vector<CoreDescriptor> cores = currentCoreDescriptors();
    const int core0TempC = adlCore0TempSpin_ ? adlCore0TempSpin_->value() : 25;
    const ActionStatus st = adlCtl_.loadProfile(
        *store, filePath.toStdString(),
        bus, vrm6926.get(), vrm2940.get(), executionMode(),
        applyToHardware ? &cores : nullptr, core0TempC);
    if (st.error == 0) {
        const AdlXocProfile &p = adlCtl_.state();
        adlVcoreSpin_->setValue(p.vcoreMv);
        adlVrm2940Spin_->setValue(p.vrm2940Mv);
        adlIvrSaSpin_->setValue(p.ivrSaMv);
        adlIvrL2Spin_->setValue(p.ivrL2Mv);
        adlPRatioSpin_->setValue(p.pRatio);
        adlERatioSpin_->setValue(p.eRatio);
        adlRingRatioSpin_->setValue(p.ringRatio);
    }
    appendOpsLogRows(adlTable_, QStringLiteral("adl-xoc loadProfile"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("Loaded ADL profile from %1.").arg(filePath)
                  : QStringLiteral("ADL profile load failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
    return st.error == 0;
}

void R9D08XocPmToolsPanel::onAdlSaveProfile() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) return;
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("Save ADL XOC Profile"), QStringLiteral("adl_profile.sav"),
        QStringLiteral("XOC Profiles (*.sav);;All Files (*)"));
    if (!path.isEmpty()) (void)saveAdlProfileFile(path);
}

void R9D08XocPmToolsPanel::onAdlLoadProfile() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) return;
    const QString path = QFileDialog::getOpenFileName(
        this, QStringLiteral("Load ADL XOC Profile"), QString(),
        QStringLiteral("XOC Profiles (*.sav);;All Files (*)"));
    if (!path.isEmpty()) (void)loadAdlProfileFile(path, adlLoadApplyCheck_->isChecked());
}

// ============================================================================
// 2. arl-xoc Slots
// ============================================================================

void R9D08XocPmToolsPanel::onArlInit() {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("ARL XOC Init requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    if (!confirmWrite(QStringLiteral("ARL XOC Init"),
                      QStringLiteral("Initialize ARL XOC (HWP=1, OCMB max voltage limits 1620mV, PerfCtl=0)?"))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("ARL XOC Init"));
    if (!bus) return;
    {
        QString genErr;
        int genRc = 0;
        if (!checkIntelLiveGen(ctx_.transports, kIntelGenArl,
                               QStringLiteral("ARL XOC Init"),
                               QStringLiteral("ARL"), genErr, genRc)) {
            setStatus(genErr, true, genRc);
            return;
        }
    }
    std::shared_ptr<R8VrmController> vrm = resolvePrimaryVrm(ArlXocController::kArlVrmId);
    const ActionStatus st = arlCtl_.init(*bus, *vrm, executionMode());
    arlGranularStepLabel_->setText(
        QStringLiteral("Granular Step: %1 MHz").arg(arlCtl_.granularStepMhz(), 0, 'f', 2));
    if (st.error == 0 && arlCtl_.state().vcoreMv > 0) {
        arlVcoreEdit_->setText(QString::number(arlCtl_.state().vcoreMv));
    }
    appendOpsLogRows(arlTable_, QStringLiteral("arl-xoc init"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("ARL XOC initialized (step=%1 MHz, VCore=%2 mV).")
                        .arg(arlCtl_.granularStepMhz(), 0, 'f', 2)
                        .arg(arlCtl_.state().vcoreMv)
                  : QStringLiteral("ARL XOC init failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::doArlStepP(int sign) {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("ARL XOC P-core step requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    if (!confirmWrite(QStringLiteral("ARL XOC Step P-Core Ratio"),
                      QStringLiteral("Step ARL P-core granular ratio (%1)?")
                          .arg(sign > 0 ? QStringLiteral("+1") : QStringLiteral("-1")))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("ARL XOC P-core step"));
    if (!bus) return;
    {
        QString genErr;
        int genRc = 0;
        if (!checkIntelLiveGen(ctx_.transports, kIntelGenArl,
                               QStringLiteral("ARL XOC P-core step"),
                               QStringLiteral("ARL"), genErr, genRc)) {
            setStatus(genErr, true, genRc);
            return;
        }
    }
    ArlXocProfile cur = arlCtl_.state();
    cur.pRatio = arlPRatioSpin_->value();
    arlCtl_.setState(cur);

    const std::vector<CoreDescriptor> cores = currentCoreDescriptors();
    const ActionStatus st = arlCtl_.stepBigCoreRatio(*bus, cores, sign, executionMode());
    arlPRatioSpin_->setValue(arlCtl_.state().pRatio);
    appendOpsLogRows(arlTable_, QStringLiteral("arl-xoc stepBigCoreRatio"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("ARL P-core ratio updated to %1.").arg(arlCtl_.state().pRatio, 0, 'f', 2)
                  : QStringLiteral("ARL P-core step failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::doArlStepE(int delta) {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("ARL XOC E-core step requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    if (!confirmWrite(QStringLiteral("ARL XOC Step E-Core Ratio"),
                      QStringLiteral("Step ARL E-core ratio by %1 via MSR 0x650?").arg(delta))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("ARL XOC E-core step"));
    if (!bus) return;
    {
        QString genErr;
        int genRc = 0;
        if (!checkIntelLiveGen(ctx_.transports, kIntelGenArl,
                               QStringLiteral("ARL XOC E-core step"),
                               QStringLiteral("ARL"), genErr, genRc)) {
            setStatus(genErr, true, genRc);
            return;
        }
    }
    ArlXocProfile cur = arlCtl_.state();
    cur.eRatio = arlERatioSpin_->value();
    arlCtl_.setState(cur);

    const ActionStatus st = arlCtl_.stepSmallCoreRatio(*bus, delta);
    arlERatioSpin_->setValue(arlCtl_.state().eRatio);
    appendOpsLogRows(arlTable_, QStringLiteral("arl-xoc stepSmallCoreRatio"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("ARL E-core ratio updated to %1.").arg(arlCtl_.state().eRatio, 0, 'f', 2)
                  : QStringLiteral("ARL E-core step failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::doArlStepRing(int delta) {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("ARL XOC Ring step requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    if (!confirmWrite(QStringLiteral("ARL XOC Step Ring Ratio"),
                      QStringLiteral("Step ARL Ring ratio by %1 via OCMB 0x80000211 + MSR 0x620?").arg(delta))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("ARL XOC Ring step"));
    if (!bus) return;
    {
        QString genErr;
        int genRc = 0;
        if (!checkIntelLiveGen(ctx_.transports, kIntelGenArl,
                               QStringLiteral("ARL XOC Ring step"),
                               QStringLiteral("ARL"), genErr, genRc)) {
            setStatus(genErr, true, genRc);
            return;
        }
    }
    ArlXocProfile cur = arlCtl_.state();
    cur.ringRatio = arlRingRatioSpin_->value();
    arlCtl_.setState(cur);

    const ActionStatus st = arlCtl_.stepRingRatio(*bus, delta, executionMode());
    arlRingRatioSpin_->setValue(arlCtl_.state().ringRatio);
    appendOpsLogRows(arlTable_, QStringLiteral("arl-xoc stepRingRatio"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("ARL Ring ratio updated to %1.").arg(arlCtl_.state().ringRatio)
                  : QStringLiteral("ARL Ring step failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::onArlStepPMinus() { doArlStepP(-1); }
void R9D08XocPmToolsPanel::onArlStepPPlus() { doArlStepP(1); }
void R9D08XocPmToolsPanel::onArlStepEMinus() { doArlStepE(-1); }
void R9D08XocPmToolsPanel::onArlStepEPlus() { doArlStepE(1); }
void R9D08XocPmToolsPanel::onArlStepRingMinus() { doArlStepRing(-1); }
void R9D08XocPmToolsPanel::onArlStepRingPlus() { doArlStepRing(1); }

void R9D08XocPmToolsPanel::onArlApplyVoltages() {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("ARL XOC Apply Voltages requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    ArlXocVoltageInputs in;
    in.vcoreIn = arlVcoreEdit_->text().trimmed().toStdString();
    in.pcoreV = arlPCoreVEdit_->text().trimmed().toStdString();
    in.ecoreV = arlECoreVEdit_->text().trimmed().toStdString();
    in.v1p8Cpu = arlV1p8Edit_->text().trimmed().toStdString();
    in.ringV = arlRingVEdit_->text().trimmed().toStdString();

    if (in.vcoreIn.empty() && in.pcoreV.empty() && in.ecoreV.empty() &&
        in.v1p8Cpu.empty() && in.ringV.empty()) {
        setStatus(QStringLiteral("ARL XOC: enter at least one voltage field before applying."), true, -EINVAL);
        return;
    }
    if (!confirmWrite(QStringLiteral("ARL XOC Apply Voltages"),
                      QStringLiteral("Apply non-empty ARL voltages (VCore=%1, P=%2, E=%3, 1.8V=%4, Ring=%5)?")
                          .arg(QString::fromStdString(in.vcoreIn),
                               QString::fromStdString(in.pcoreV),
                               QString::fromStdString(in.ecoreV),
                               QString::fromStdString(in.v1p8Cpu),
                               QString::fromStdString(in.ringV)))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("ARL XOC Apply Voltages"));
    if (!bus) return;
    {
        QString genErr;
        int genRc = 0;
        if (!checkIntelLiveGen(ctx_.transports, kIntelGenArl,
                               QStringLiteral("ARL XOC Apply Voltages"),
                               QStringLiteral("ARL"), genErr, genRc)) {
            setStatus(genErr, true, genRc);
            return;
        }
    }
    std::shared_ptr<R8VrmController> vrm = resolvePrimaryVrm(ArlXocController::kArlVrmId);
    std::shared_ptr<R8SmbusI2cTransport> ecSmb = resolveEcSmbus();
    const std::vector<CoreDescriptor> cores = currentCoreDescriptors();
    const ActionStatus st = arlCtl_.applyVoltages(*bus, *vrm, *ecSmb, cores, in, executionMode());
    appendOpsLogRows(arlTable_, QStringLiteral("arl-xoc applyVoltages"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("ARL XOC voltages applied (quirks: %1).").arg(formatQuirks(st))
                  : QStringLiteral("ARL XOC apply failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

bool R9D08XocPmToolsPanel::saveArlProfileFile(const QString &filePath) {
    ArlXocProfile cur = arlCtl_.state();
    cur.pRatio = arlPRatioSpin_->value();
    cur.eRatio = arlERatioSpin_->value();
    cur.ringRatio = arlRingRatioSpin_->value();
    arlCtl_.setState(cur);

    std::shared_ptr<ProfileStore> store = resolveProfileStore();
    const ActionStatus st = arlCtl_.saveProfile(*store, filePath.toStdString());
    appendOpsLogRows(arlTable_, QStringLiteral("arl-xoc saveProfile"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("Saved ARL 8-line profile to %1.").arg(filePath)
                  : QStringLiteral("ARL profile save failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
    return st.error == 0;
}

bool R9D08XocPmToolsPanel::loadArlProfileFile(const QString &filePath, bool applyToHardware) {
    std::shared_ptr<ProfileStore> store = resolveProfileStore();
    ActionStatus st;
    if (applyToHardware) {
        if (!liveLowLevelBus()) {
            setStatus(QStringLiteral("ARL profile load+apply requires live low-level bus (-ENODEV)."),
                      true, -ENODEV);
            return false;
        }
        if (!confirmWrite(QStringLiteral("ARL XOC Load & Apply Profile"),
                          QStringLiteral("Load %1 and apply ARL voltages, granular ratios, and ring to hardware?")
                              .arg(filePath))) {
            return false;
        }
        R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("ARL profile load+apply"));
        if (!bus) return false;
        {
            QString genErr;
            int genRc = 0;
            if (!checkIntelLiveGen(ctx_.transports, kIntelGenArl,
                                   QStringLiteral("ARL profile load+apply"),
                                   QStringLiteral("ARL"), genErr, genRc)) {
                setStatus(genErr, true, genRc);
                return false;
            }
        }
        std::shared_ptr<R8VrmController> vrm = resolvePrimaryVrm(ArlXocController::kArlVrmId);
        std::shared_ptr<R8SmbusI2cTransport> ecSmb = resolveEcSmbus();
        const std::vector<CoreDescriptor> cores = currentCoreDescriptors();
        st = arlCtl_.loadProfile(*store, filePath.toStdString(), *bus, *vrm, *ecSmb, cores, executionMode());
    } else {
        st = arlCtl_.loadProfile(*store, filePath.toStdString());
    }
    if (st.error == 0) {
        const ArlXocProfile &p = arlCtl_.state();
        arlVcoreEdit_->setText(QString::number(p.vcoreMv));
        arlPCoreVEdit_->setText(QString::number(p.pcoreMv));
        arlECoreVEdit_->setText(QString::number(p.ecoreMv));
        arlRingVEdit_->setText(QString::number(p.ringMv));
        arlV1p8Edit_->setText(QString::number(p.ec1p8Mv));
        arlPRatioSpin_->setValue(p.pRatio);
        arlERatioSpin_->setValue(p.eRatio);
        arlRingRatioSpin_->setValue(p.ringRatio);
    }
    appendOpsLogRows(arlTable_, QStringLiteral("arl-xoc loadProfile"), st);
    setStatus(st.error == 0
                  ? (applyToHardware
                         ? QStringLiteral("Loaded & applied ARL profile from %1.").arg(filePath)
                         : QStringLiteral("Loaded ARL profile from %1 into fields (not yet applied to HW).")
                               .arg(filePath))
                  : QStringLiteral("ARL profile load failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
    return st.error == 0;
}

void R9D08XocPmToolsPanel::onArlSaveProfile() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) return;
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("Save ARL XOC Profile"), QStringLiteral("arl_profile.sav"),
        QStringLiteral("XOC Profiles (*.sav);;All Files (*)"));
    if (!path.isEmpty()) (void)saveArlProfileFile(path);
}

void R9D08XocPmToolsPanel::onArlLoadProfile() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) return;
    const QString path = QFileDialog::getOpenFileName(
        this, QStringLiteral("Load ARL XOC Profile"), QString(),
        QStringLiteral("XOC Profiles (*.sav);;All Files (*)"));
    if (!path.isEmpty()) (void)loadArlProfileFile(path);
}

// ============================================================================
// 3. gnr-xoc Slots
// ============================================================================

void R9D08XocPmToolsPanel::onGnrInit() {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("GNR XOC Init requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    if (!confirmWrite(QStringLiteral("GNR XOC Init"),
                      QStringLiteral("Initialize GNR-SP XOC (HWP=1, PerfCtl=0, per-core override enable)?"))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("GNR XOC Init"));
    if (!bus) return;
    {
        QString genErr;
        int genRc = 0;
        if (!checkIntelLiveGen(ctx_.transports, kIntelGenGnr,
                               QStringLiteral("GNR XOC Init"),
                               QStringLiteral("GNR"), genErr, genRc)) {
            setStatus(genErr, true, genRc);
            return;
        }
    }
    std::shared_ptr<R8VrmController> vrm = resolvePrimaryVrm(GnrXocController::kGnrVrmId);
    const ActionStatus st = gnrCtl_.init(*bus, *vrm, executionMode());
    appendOpsLogRows(gnrTable_, QStringLiteral("gnr-xoc init"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("GNR XOC initialized.")
                  : QStringLiteral("GNR XOC init failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::doGnrStepCore(int delta) {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("GNR XOC core step requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    if (!confirmWrite(QStringLiteral("GNR XOC Step Core Ratio"),
                      QStringLiteral("Step GNR-SP per-core ratio by %1 via OCMB + MSR 0x1AD?").arg(delta))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("GNR XOC core step"));
    if (!bus) return;
    {
        QString genErr;
        int genRc = 0;
        if (!checkIntelLiveGen(ctx_.transports, kIntelGenGnr,
                               QStringLiteral("GNR XOC core step"),
                               QStringLiteral("GNR"), genErr, genRc)) {
            setStatus(genErr, true, genRc);
            return;
        }
    }
    const std::vector<CoreDescriptor> cores = currentCoreDescriptors();
    const ActionStatus st = gnrCtl_.stepCoreRatio(*bus, cores, delta, executionMode());
    appendOpsLogRows(gnrTable_, QStringLiteral("gnr-xoc stepCoreRatio"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("GNR core ratio stepped by %1.").arg(delta)
                  : QStringLiteral("GNR core ratio step failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::doGnrStepRing(int delta) {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("GNR XOC ring step requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    if (!confirmWrite(QStringLiteral("GNR XOC Step Ring Ratio"),
                      QStringLiteral("Step GNR-SP ring ratio by %1 across %2 CCD(s)?")
                          .arg(delta).arg(gnrCcdCountSpin_->value()))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("GNR XOC ring step"));
    if (!bus) return;
    {
        QString genErr;
        int genRc = 0;
        if (!checkIntelLiveGen(ctx_.transports, kIntelGenGnr,
                               QStringLiteral("GNR XOC ring step"),
                               QStringLiteral("GNR"), genErr, genRc)) {
            setStatus(genErr, true, genRc);
            return;
        }
    }
    std::shared_ptr<PlatformMemCfgSeam> seam = resolveMemCfgSeam();
    const ActionStatus st = gnrCtl_.stepRingRatio(
        *bus, *seam, delta, static_cast<unsigned>(gnrCcdCountSpin_->value()), executionMode());
    appendOpsLogRows(gnrTable_, QStringLiteral("gnr-xoc stepRingRatio"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("GNR ring ratio stepped by %1.").arg(delta)
                  : QStringLiteral("GNR ring ratio step failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::onGnrStepCoreMinus() { doGnrStepCore(-1); }
void R9D08XocPmToolsPanel::onGnrStepCorePlus() { doGnrStepCore(1); }
void R9D08XocPmToolsPanel::onGnrStepRingMinus() { doGnrStepRing(-1); }
void R9D08XocPmToolsPanel::onGnrStepRingPlus() { doGnrStepRing(1); }

void R9D08XocPmToolsPanel::onGnrApplyManualVoltages() {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("GNR XOC manual voltages require live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    GnrXocManualVoltages mv;
    mv.vcoreMv = gnrVcoreSpin_->value();
    mv.perCoreMv = gnrPerCoreSpin_->value();
    mv.ringMv = gnrRingVSpin_->value();
    mv.applyVcore = gnrApplyVcoreCheck_->isChecked();
    mv.applyPerCore = gnrApplyPerCoreCheck_->isChecked();
    mv.applyRing = gnrApplyRingVCheck_->isChecked();
    if (!mv.applyVcore && !mv.applyPerCore && !mv.applyRing) {
        setStatus(QStringLiteral("GNR XOC: select at least one manual voltage rail."), true, -EINVAL);
        return;
    }
    if (!confirmWrite(QStringLiteral("GNR XOC Apply Manual Voltages"),
                      QStringLiteral("Apply GNR voltages (VCore=%1<=3000, PerCore=%2, Ring=%3 mV)?")
                          .arg(mv.vcoreMv).arg(mv.perCoreMv).arg(mv.ringMv))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("GNR XOC manual voltages"));
    if (!bus) return;
    {
        QString genErr;
        int genRc = 0;
        if (!checkIntelLiveGen(ctx_.transports, kIntelGenGnr,
                               QStringLiteral("GNR XOC manual voltages"),
                               QStringLiteral("GNR"), genErr, genRc)) {
            setStatus(genErr, true, genRc);
            return;
        }
    }
    std::shared_ptr<R8VrmController> vrm = resolvePrimaryVrm(GnrXocController::kGnrVrmId);
    const std::vector<CoreDescriptor> cores = currentCoreDescriptors();
    const ActionStatus st = gnrCtl_.applyManualVoltages(*bus, *vrm, cores, mv, executionMode());
    appendOpsLogRows(gnrTable_, QStringLiteral("gnr-xoc applyManualVoltages"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("GNR manual voltages applied.")
                  : QStringLiteral("GNR manual voltage apply failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::onGnrPreviewR23Curve() {
    const std::vector<CoreDescriptor> cores = currentCoreDescriptors();
    const double fusedRatio = cores.empty() ? 48.0 : static_cast<double>(cores[0].fusedRatio);
    const double fusedVid = cores.empty() ? 1050.0 : cores[0].fusedVidMv;
    const double optScale = gnrOptScaleSpin_->value();
    const double lowTh = gnrLowThreshSpin_->value();
    const double midTh = gnrMidThreshSpin_->value();
    const int minF = gnrMinFreqSpin_->value();
    const int maxF = gnrMaxFreqSpin_->value();
    if (maxF < minF) {
        setStatus(QStringLiteral("GNR R23 preview: maxFreq must be >= minFreq."), true, -EINVAL);
        return;
    }

    QVector<QPointF> pts;
    gnrTable_->clearContents();
    gnrTable_->setColumnCount(4);
    gnrTable_->setHorizontalHeaderLabels(
        QStringList() << QStringLiteral("Freq (MHz)") << QStringLiteral("Predicted mV")
                      << QStringLiteral("Branch") << QStringLiteral("Q08 Witness"));
    gnrTable_->setRowCount(0);

    int row = 0;
    for (int f = minF; f <= maxF; f += 100) {
        int branch = 0;
        int perr = 0;
        bool q08 = false;
        const double v = GnrXocController::predictMinus110CR23Voltage(
            static_cast<double>(f), fusedRatio, fusedVid, optScale,
            lowTh, midTh, executionMode(), branch, perr, q08);
        if (perr != 0) {
            setStatus(QStringLiteral("GNR R23 curve error (err=%1).").arg(perr), true, perr);
            return;
        }
        pts.push_back(QPointF(static_cast<double>(f), v));
        gnrTable_->insertRow(row);
        setTableCell(gnrTable_, row, 0, QString::number(f));
        setTableCell(gnrTable_, row, 1, QString::number(v, 'f', 1));
        setTableCell(gnrTable_, row, 2, QString::number(branch));
        setTableCell(gnrTable_, row, 3, q08 ? QStringLiteral("true") : QStringLiteral("false"));
        ++row;
    }

    gnrCurveWidget_->clearSeries();
    gnrCurveWidget_->addSeries(R9SimpleCurveWidget::Series(
        QStringLiteral("-110C R23 V/F"), QColor(0x4f, 0xc3, 0xf7), pts, true));
    setStatus(QStringLiteral("GNR -110C R23 curve preview generated (%1 points, Read-Only).").arg(pts.size()),
              false, 0);
}

void R9D08XocPmToolsPanel::onGnrApplyR23Config() {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("GNR -110C R23 Apply requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    GnrXocR23Config cfg;
    cfg.optimismScale = gnrOptScaleSpin_->value();
    cfg.maxVoltageMv = gnrMaxVoltSpin_->value();
    cfg.maxFreqMhz = gnrMaxFreqSpin_->value();
    cfg.minFreqMhz = gnrMinFreqSpin_->value();
    cfg.lowCurveThresholdMhz = gnrLowThreshSpin_->value();
    cfg.midCurveThresholdMhz = gnrMidThreshSpin_->value();

    if (!confirmWrite(QStringLiteral("GNR XOC Apply -110C R23 Config"),
                      QStringLiteral("Write predicted per-core ratios/VIDs (maxV=%1 mV, %2..%3 MHz)?")
                          .arg(cfg.maxVoltageMv).arg(cfg.minFreqMhz).arg(cfg.maxFreqMhz))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("GNR -110C R23 Apply"));
    if (!bus) return;
    {
        QString genErr;
        int genRc = 0;
        if (!checkIntelLiveGen(ctx_.transports, kIntelGenGnr,
                               QStringLiteral("GNR -110C R23 Apply"),
                               QStringLiteral("GNR"), genErr, genRc)) {
            setStatus(genErr, true, genRc);
            return;
        }
    }

    const std::vector<CoreDescriptor> cores = currentCoreDescriptors();
    const GnrXocR23Result res = gnrCtl_.applyMinus110CR23Config(*bus, cores, cfg, executionMode());
    gnrTable_->clearContents();
    gnrTable_->setColumnCount(4);
    gnrTable_->setHorizontalHeaderLabels(
        QStringList() << QStringLiteral("CPU") << QStringLiteral("Ratio")
                      << QStringLiteral("Predicted mV") << QStringLiteral("Curve Branch"));
    gnrTable_->setRowCount(static_cast<int>(res.selections.size()));

    QVector<QPointF> pts;
    for (std::size_t i = 0; i < res.selections.size(); ++i) {
        const GnrXocR23CoreSelection &s = res.selections[i];
        setTableCell(gnrTable_, static_cast<int>(i), 0, QString::number(s.cpuIndex));
        setTableCell(gnrTable_, static_cast<int>(i), 1, QString::number(s.selectedRatio));
        setTableCell(gnrTable_, static_cast<int>(i), 2, QString::number(s.predictedVoltageMv, 'f', 1));
        setTableCell(gnrTable_, static_cast<int>(i), 3, QString::number(s.curveBranchUsed));
        pts.push_back(QPointF(static_cast<double>(s.selectedRatio * 100), s.predictedVoltageMv));
    }
    if (!pts.isEmpty()) {
        gnrCurveWidget_->clearSeries();
        gnrCurveWidget_->addSeries(R9SimpleCurveWidget::Series(
            QStringLiteral("Applied Per-Core R23"), QColor(0x66, 0xbb, 0x6a), pts, true));
    }
    setStatus(res.status.error == 0
                  ? QStringLiteral("GNR -110C R23 applied to %1 cores (xoc_set=%2).")
                        .arg(static_cast<unsigned>(res.selections.size()))
                        .arg(gnrCtl_.xocSetEmitCount())
                  : QStringLiteral("GNR -110C R23 apply failed (err=%1).").arg(res.status.error),
              res.status.error != 0, res.status.error);
}

// ============================================================================
// 4. nvl-xoc Slots (All 7 R8 Semantic Diffs)
// ============================================================================

void R9D08XocPmToolsPanel::onNvlInit() {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("NVL XOC Init requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    const int checkCode = nvlCheckVrmCombo_->currentData().toInt();
    const std::uint16_t expectedVrm = NvlXocController::selectVrmParentId(checkCode);
    if (!confirmWrite(QStringLiteral("NVL XOC Init"),
                      QStringLiteral("Initialize NVL XOC (VRM_PARENT=%1, HWP=1, max-out limits, 1620mV domains 0..8)?")
                          .arg(formatHex16Q(expectedVrm)))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("NVL XOC Init"));
    if (!bus) return;
    {
        QString genErr;
        int genRc = 0;
        if (!checkIntelLiveGen(ctx_.transports, kIntelGenNvl,
                               QStringLiteral("NVL XOC Init"),
                               QStringLiteral("NVL"), genErr, genRc)) {
            setStatus(genErr, true, genRc);
            return;
        }
    }
    std::shared_ptr<R8VrmController> vrm = resolvePrimaryVrm(expectedVrm);
    std::shared_ptr<PlatformMemCfgSeam> seam = resolveMemCfgSeam();
    const ActionStatus st = nvlCtl_.init(*bus, *vrm, *seam, checkCode, executionMode());
    nvlVrmIdLabel_->setText(QStringLiteral("VRM: %1").arg(formatHex16Q(nvlCtl_.selectedVrmId())));
    if (st.error == 0 && nvlCtl_.state().vcoreMv > 0) {
        nvlVcoreEdit_->setText(QString::number(nvlCtl_.state().vcoreMv));
    }
    appendOpsLogRows(nvlTable_, QStringLiteral("nvl-xoc init"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("NVL XOC initialized (VRM=%1, VCore=%2 mV).")
                        .arg(formatHex16Q(nvlCtl_.selectedVrmId()))
                        .arg(nvlCtl_.state().vcoreMv)
                  : QStringLiteral("NVL XOC init failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::onNvlRefreshVcore() {
    if (!requireIntelLiveHost(QStringLiteral("NVL VCore refresh"))) return;
    {
        QString genErr;
        int genRc = 0;
        if (!checkIntelLiveGen(ctx_.transports, kIntelGenNvl,
                               QStringLiteral("NVL VCore refresh"),
                               QStringLiteral("NVL"), genErr, genRc)) {
            setStatus(genErr, true, genRc);
            return;
        }
    }
    std::shared_ptr<R8VrmController> vrm = resolvePrimaryVrm(nvlCtl_.selectedVrmId());
    int mv = 0;
    const ActionStatus st = nvlCtl_.refresh(*vrm, mv);
    if (st.error == 0) {
        nvlVcoreEdit_->setText(QString::number(mv));
    }
    std::vector<std::pair<QString, QString> > rows;
    rows.push_back(std::make_pair(QStringLiteral("VRM_PARENT"), formatHex16Q(nvlCtl_.selectedVrmId())));
    rows.push_back(std::make_pair(QStringLiteral("VCore Read (mV)"), QString::number(mv)));
    rows.push_back(std::make_pair(QStringLiteral("Error"), QString::number(st.error)));
    populateKeyValueTable(nvlTable_, rows);
    setStatus(st.error == 0
                  ? QStringLiteral("NVL VCore refreshed: %1 mV.").arg(mv)
                  : QStringLiteral("NVL VCore refresh failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::doNvlStepP(int sign) {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("NVL XOC P-core step requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    if (!confirmWrite(QStringLiteral("NVL XOC Step P-Core Ratio"),
                      QStringLiteral("Step NVL P-core ratio (%1) across %2 CCD(s)?")
                          .arg(sign > 0 ? QStringLiteral("+1") : QStringLiteral("-1"))
                          .arg(nvlCcdCountSpin_->value()))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("NVL XOC P-core step"));
    if (!bus) return;
    {
        QString genErr;
        int genRc = 0;
        if (!checkIntelLiveGen(ctx_.transports, kIntelGenNvl,
                               QStringLiteral("NVL XOC P-core step"),
                               QStringLiteral("NVL"), genErr, genRc)) {
            setStatus(genErr, true, genRc);
            return;
        }
    }
    NvlXocProfile cur = nvlCtl_.state();
    cur.pRatio = nvlPRatioSpin_->value();
    nvlCtl_.setState(cur);

    std::shared_ptr<PlatformMemCfgSeam> seam = resolveMemCfgSeam();
    const std::vector<CoreDescriptor> cores = currentCoreDescriptors();
    const ActionStatus st = nvlCtl_.stepPCoreRatio(
        *bus, *seam, cores, sign, static_cast<unsigned>(nvlCcdCountSpin_->value()), executionMode());
    nvlPRatioSpin_->setValue(nvlCtl_.state().pRatio);
    appendOpsLogRows(nvlTable_, QStringLiteral("nvl-xoc stepPCoreRatio"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("NVL P-core ratio updated to %1.").arg(nvlCtl_.state().pRatio, 0, 'f', 2)
                  : QStringLiteral("NVL P-core step failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::doNvlStepE(int sign) {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("NVL XOC E-core step requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    if (!confirmWrite(QStringLiteral("NVL XOC Step E-Core Ratio"),
                      QStringLiteral("Step NVL E-core ratio (%1) across %2 CCD(s)?")
                          .arg(sign > 0 ? QStringLiteral("+1") : QStringLiteral("-1"))
                          .arg(nvlCcdCountSpin_->value()))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("NVL XOC E-core step"));
    if (!bus) return;
    {
        QString genErr;
        int genRc = 0;
        if (!checkIntelLiveGen(ctx_.transports, kIntelGenNvl,
                               QStringLiteral("NVL XOC E-core step"),
                               QStringLiteral("NVL"), genErr, genRc)) {
            setStatus(genErr, true, genRc);
            return;
        }
    }
    NvlXocProfile cur = nvlCtl_.state();
    cur.eRatio = nvlERatioSpin_->value();
    nvlCtl_.setState(cur);

    std::shared_ptr<PlatformMemCfgSeam> seam = resolveMemCfgSeam();
    const std::vector<CoreDescriptor> cores = currentCoreDescriptors();
    const ActionStatus st = nvlCtl_.stepECoreRatio(
        *bus, *seam, cores, sign, static_cast<unsigned>(nvlCcdCountSpin_->value()), executionMode());
    nvlERatioSpin_->setValue(nvlCtl_.state().eRatio);
    appendOpsLogRows(nvlTable_, QStringLiteral("nvl-xoc stepECoreRatio"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("NVL E-core ratio updated to %1.").arg(nvlCtl_.state().eRatio, 0, 'f', 2)
                  : QStringLiteral("NVL E-core step failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::doNvlStepRing(int delta) {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("NVL XOC Ring step requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    if (!confirmWrite(QStringLiteral("NVL XOC Step Ring Ratio"),
                      QStringLiteral("Step NVL Ring ratio by %1 across %2 CCD(s) (updates label_14)?")
                          .arg(delta).arg(nvlCcdCountSpin_->value()))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("NVL XOC Ring step"));
    if (!bus) return;
    {
        QString genErr;
        int genRc = 0;
        if (!checkIntelLiveGen(ctx_.transports, kIntelGenNvl,
                               QStringLiteral("NVL XOC Ring step"),
                               QStringLiteral("NVL"), genErr, genRc)) {
            setStatus(genErr, true, genRc);
            return;
        }
    }
    NvlXocProfile cur = nvlCtl_.state();
    cur.ringRatio = nvlRingRatioSpin_->value();
    nvlCtl_.setState(cur);

    std::shared_ptr<PlatformMemCfgSeam> seam = resolveMemCfgSeam();
    const std::vector<CoreDescriptor> cores = currentCoreDescriptors();
    const ActionStatus st = nvlCtl_.stepRingRatio(
        *bus, *seam, delta, static_cast<unsigned>(nvlCcdCountSpin_->value()),
        executionMode(), &cores);
    nvlRingRatioSpin_->setValue(nvlCtl_.state().ringRatio);
    nvlLabel14Readout_->setText(
        QStringLiteral("label_14: %1").arg(QString::fromStdString(nvlCtl_.label14Text())));
    appendOpsLogRows(nvlTable_, QStringLiteral("nvl-xoc stepRingRatio"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("NVL Ring ratio updated to %1 (label_14=%2).")
                        .arg(nvlCtl_.state().ringRatio)
                        .arg(QString::fromStdString(nvlCtl_.label14Text()))
                  : QStringLiteral("NVL Ring step failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::onNvlStepPMinus() { doNvlStepP(-1); }
void R9D08XocPmToolsPanel::onNvlStepPPlus() { doNvlStepP(1); }
void R9D08XocPmToolsPanel::onNvlStepEMinus() { doNvlStepE(-1); }
void R9D08XocPmToolsPanel::onNvlStepEPlus() { doNvlStepE(1); }
void R9D08XocPmToolsPanel::onNvlStepRingMinus() { doNvlStepRing(-1); }
void R9D08XocPmToolsPanel::onNvlStepRingPlus() { doNvlStepRing(1); }

void R9D08XocPmToolsPanel::onNvlApplyVoltages() {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("NVL XOC Apply Voltages requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    NvlXocVoltageInputs in;
    in.vcoreIn = nvlVcoreEdit_->text().trimmed().toStdString();
    in.pcoreV = nvlPCoreVEdit_->text().trimmed().toStdString();
    in.ecoreV = nvlECoreVEdit_->text().trimmed().toStdString();
    in.v1p8Cpu = nvlV1p8Edit_->text().trimmed().toStdString();
    in.ringV = nvlRingVEdit_->text().trimmed().toStdString();
    if (in.vcoreIn.empty() && in.pcoreV.empty() && in.ecoreV.empty() &&
        in.v1p8Cpu.empty() && in.ringV.empty()) {
        setStatus(QStringLiteral("NVL XOC: enter at least one voltage field."), true, -EINVAL);
        return;
    }
    if (!confirmWrite(QStringLiteral("NVL XOC Apply Voltages"),
                      QStringLiteral("Apply NVL voltages (VCore<=2400=%1, P=%2, E=%3, 1.8V=%4, Ring=%5)?")
                          .arg(QString::fromStdString(in.vcoreIn),
                               QString::fromStdString(in.pcoreV),
                               QString::fromStdString(in.ecoreV),
                               QString::fromStdString(in.v1p8Cpu),
                               QString::fromStdString(in.ringV)))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("NVL XOC Apply Voltages"));
    if (!bus) return;
    {
        QString genErr;
        int genRc = 0;
        if (!checkIntelLiveGen(ctx_.transports, kIntelGenNvl,
                               QStringLiteral("NVL XOC Apply Voltages"),
                               QStringLiteral("NVL"), genErr, genRc)) {
            setStatus(genErr, true, genRc);
            return;
        }
    }
    std::shared_ptr<R8VrmController> vrm = resolvePrimaryVrm(nvlCtl_.selectedVrmId());
    std::shared_ptr<R8SmbusI2cTransport> ecSmb = resolveEcSmbus();
    const std::vector<CoreDescriptor> cores = currentCoreDescriptors();
    const ActionStatus st = nvlCtl_.applyVoltages(
        *bus, *vrm, *ecSmb, cores, in,
        static_cast<unsigned>(nvlCcdCountSpin_->value()), executionMode());
    nvlStepdownLabel_->setText(
        QStringLiteral("0x12 Retries: %1").arg(nvlCtl_.lastStepdownRetries()));
    appendOpsLogRows(nvlTable_, QStringLiteral("nvl-xoc applyVoltages"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("NVL XOC voltages applied (VCore=%1 mV, 0x12 stepdown retries=%2).")
                        .arg(nvlCtl_.state().vcoreMv)
                        .arg(nvlCtl_.lastStepdownRetries())
                  : QStringLiteral("NVL XOC apply failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

bool R9D08XocPmToolsPanel::saveNvlProfileFile(const QString &filePath) {
    NvlXocProfile cur = nvlCtl_.state();
    cur.pRatio = nvlPRatioSpin_->value();
    cur.eRatio = nvlERatioSpin_->value();
    cur.ringRatio = nvlRingRatioSpin_->value();
    nvlCtl_.setState(cur);

    std::shared_ptr<ProfileStore> store = resolveProfileStore();
    const ActionStatus st = nvlCtl_.saveProfile(*store, filePath.toStdString());
    appendOpsLogRows(nvlTable_, QStringLiteral("nvl-xoc saveProfile"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("Saved NVL 8-line profile to %1.").arg(filePath)
                  : QStringLiteral("NVL profile save failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
    return st.error == 0;
}

bool R9D08XocPmToolsPanel::loadNvlProfileFile(const QString &filePath) {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("NVL profile load & apply requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return false;
    }
    if (!confirmWrite(QStringLiteral("NVL XOC Load & Apply Profile"),
                      QStringLiteral("Load %1 and apply NVL voltages, ratios, and ring UFS to hardware?").arg(filePath))) {
        return false;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("NVL profile load & apply"));
    if (!bus) return false;
    {
        QString genErr;
        int genRc = 0;
        if (!checkIntelLiveGen(ctx_.transports, kIntelGenNvl,
                               QStringLiteral("NVL profile load & apply"),
                               QStringLiteral("NVL"), genErr, genRc)) {
            setStatus(genErr, true, genRc);
            return false;
        }
    }
    std::shared_ptr<ProfileStore> store = resolveProfileStore();
    std::shared_ptr<R8VrmController> vrm = resolvePrimaryVrm(nvlCtl_.selectedVrmId());
    std::shared_ptr<R8SmbusI2cTransport> ecSmb = resolveEcSmbus();
    std::shared_ptr<PlatformMemCfgSeam> seam = resolveMemCfgSeam();
    const std::vector<CoreDescriptor> cores = currentCoreDescriptors();

    const ActionStatus st = nvlCtl_.loadProfile(
        *store, filePath.toStdString(), *bus, *vrm, *ecSmb, *seam,
        cores, static_cast<unsigned>(nvlCcdCountSpin_->value()), executionMode());
    if (st.error == 0) {
        const NvlXocProfile &p = nvlCtl_.state();
        nvlVcoreEdit_->setText(QString::number(p.vcoreMv));
        nvlPCoreVEdit_->setText(QString::number(p.pcoreMv));
        nvlECoreVEdit_->setText(QString::number(p.ecoreMv));
        nvlRingVEdit_->setText(QString::number(p.ringMv));
        nvlV1p8Edit_->setText(QString::number(p.ec1p8Mv));
        nvlPRatioSpin_->setValue(p.pRatio);
        nvlERatioSpin_->setValue(p.eRatio);
        nvlRingRatioSpin_->setValue(p.ringRatio);
        nvlLabel14Readout_->setText(
            QStringLiteral("label_14: %1").arg(QString::fromStdString(nvlCtl_.label14Text())));
    }
    appendOpsLogRows(nvlTable_, QStringLiteral("nvl-xoc loadProfile"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("Loaded & applied NVL profile from %1.").arg(filePath)
                  : QStringLiteral("NVL profile load failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
    return st.error == 0;
}

void R9D08XocPmToolsPanel::onNvlSaveProfile() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) return;
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("Save NVL XOC Profile"), QStringLiteral("nvl_profile.sav"),
        QStringLiteral("XOC Profiles (*.sav);;All Files (*)"));
    if (!path.isEmpty()) (void)saveNvlProfileFile(path);
}

void R9D08XocPmToolsPanel::onNvlLoadProfile() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) return;
    const QString path = QFileDialog::getOpenFileName(
        this, QStringLiteral("Load && Apply NVL XOC Profile"), QString(),
        QStringLiteral("XOC Profiles (*.sav);;All Files (*)"));
    if (!path.isEmpty()) (void)loadNvlProfileFile(path);
}

// ============================================================================
// 5. pm0 Slots (Read-Only Telemetry)
// ============================================================================

void R9D08XocPmToolsPanel::onPm0Init() {
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("PM0 Init"));
    if (!bus) return;
    IntelPm0StaticSnapshot snap;
    const ActionStatus st = pm0Mon_.init(*bus, pm0IsArlCheck_->isChecked(), snap);
    if (st.error == 0 && snap.hasRaplEnergyUnit && pm0EnergyUnitSpin_) {
        pm0EnergyUnitSpin_->setValue(snap.raplEnergyUnitJoules);
    }
    const QString raplText = snap.hasRaplEnergyUnit
        ? QStringLiteral("ESU=%1 (%2 uJ)")
              .arg(static_cast<unsigned>(snap.raplEnergyStatusUnits))
              .arg(snap.raplEnergyUnitJoules * 1e6, 0, 'f', 2)
        : QStringLiteral("ESU=default");
    pm0SummaryLabel_->setText(
        QStringLiteral("uCode=%1 | 1AD=%2 | 650=%3 | ARL=%4 | %5")
            .arg(formatHex32Q(snap.ucodeRev),
                 formatHex64Q(snap.fused1ad),
                 formatHex64Q(snap.fused650),
                 snap.isArl ? QStringLiteral("true") : QStringLiteral("false"),
                 raplText));
    setStatus(st.error == 0
                  ? QStringLiteral("PM0 initialized (uCode %1, %2).")
                        .arg(formatHex32Q(snap.ucodeRev), raplText)
                  : QStringLiteral("PM0 init failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::onPm0SampleTick() {
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("PM0 sample"));
    if (!bus) {
        if (pm0Timer_ && pm0Timer_->isActive()) onPm0TogglePoll(false);
        return;
    }
    const std::vector<CoreDescriptor> cores = currentCoreDescriptors();
    const int sv = pm0Table_->verticalScrollBar() ? pm0Table_->verticalScrollBar()->value() : 0;
    const int sh = pm0Table_->horizontalScrollBar() ? pm0Table_->horizontalScrollBar()->value() : 0;
    const IntelPm0TickOutput out = pm0Mon_.tick(
        *bus, cores, pm0BclkSpin_->value(), pm0TccSpin_->value(),
        pm0EnergyUnitSpin_->value(), sv, sh, executionMode());

    pm0Table_->clearContents();
    pm0Table_->setColumnCount(6);
    pm0Table_->setHorizontalHeaderLabels(
        QStringList() << QStringLiteral("Core") << QStringLiteral("Ratio")
                      << QStringLiteral("Freq (MHz)") << QStringLiteral("VID (mV)")
                      << QStringLiteral("DTS (C)") << QStringLiteral("Eff Freq (MHz)"));
    pm0Table_->setRowCount(static_cast<int>(out.cores.size()));
    for (std::size_t i = 0; i < out.cores.size(); ++i) {
        const CoreMonitorSample &s = out.cores[i];
        setTableCell(pm0Table_, static_cast<int>(i), 0, QString::number(s.cpuIndex));
        setTableCell(pm0Table_, static_cast<int>(i), 1, QString::number(s.ratio, 'f', 2));
        setTableCell(pm0Table_, static_cast<int>(i), 2, QString::number(s.freqMhz));
        setTableCell(pm0Table_, static_cast<int>(i), 3, QString::number(s.vidMv));
        setTableCell(pm0Table_, static_cast<int>(i), 4, QString::number(s.dtsTempC));
        setTableCell(pm0Table_, static_cast<int>(i), 5, QString::number(s.effFreqMhz, 'f', 1));
    }
    if (pm0Table_->verticalScrollBar()) pm0Table_->verticalScrollBar()->setValue(out.preservedScrollV);
    if (pm0Table_->horizontalScrollBar()) pm0Table_->horizontalScrollBar()->setValue(out.preservedScrollH);

    pm0SummaryLabel_->setText(
        QStringLiteral("BCLK=%1 MHz | PkgPower=%2 W | dt=%3 ms | ThermLog=%4 | CoreLim=%5 | RingLim=%6")
            .arg(out.effectiveBclkMhz, 0, 'f', 2)
            .arg(out.packagePowerW, 0, 'f', 2)
            .arg(out.measuredDtSec * 1000.0, 0, 'f', 1)
            .arg(formatHex32Q(out.clipping.thermStatusLog),
                 formatHex32Q(out.clipping.corePerfLimitReasons),
                 formatHex32Q(out.clipping.ringPerfLimitReasons)));
    setStatus(out.error == 0
                  ? QStringLiteral("PM0 sampled %1 cores (PkgPower=%2 W).")
                        .arg(static_cast<unsigned>(out.cores.size()))
                        .arg(out.packagePowerW, 0, 'f', 2)
                  : QStringLiteral("PM0 sample failed (err=%1).").arg(out.error),
              out.error != 0, out.error);
}

void R9D08XocPmToolsPanel::onPm0TogglePoll(bool checked) {
    if (checked) {
        if (!requireIntelLiveBus(QStringLiteral("PM0 poll"))) {
            const QSignalBlocker b(pm0PollBtn_);
            pm0PollBtn_->setChecked(false);
            return;
        }
        if (!pm0Mon_.timerActive()) {
            onPm0Init();
            if (lastError_ != 0) {
                const QSignalBlocker b(pm0PollBtn_);
                pm0PollBtn_->setChecked(false);
                return;
            }
        }
        pm0PollBtn_->setText(QStringLiteral("Stop Poll"));
        pm0Timer_->start();
    } else {
        pm0Timer_->stop();
        pm0Mon_.stop();
        const QSignalBlocker b(pm0PollBtn_);
        pm0PollBtn_->setChecked(false);
        pm0PollBtn_->setText(QStringLiteral("Start 1000ms Poll"));
    }
}

// ============================================================================
// 6. pm2 Slots (GNR-SP Read-Only Telemetry, Q11 Bounded OCMB 0x1c)
// ============================================================================

void R9D08XocPmToolsPanel::onPm2SampleTick() {
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("PM2 sample"));
    if (!bus) {
        if (pm2Timer_ && pm2Timer_->isActive()) onPm2TogglePoll(false);
        return;
    }
    std::shared_ptr<PlatformMemCfgSeam> seam = resolveMemCfgSeam();
    const std::vector<CoreDescriptor> cores = currentCoreDescriptors();
    const Pm1DoneEvent ev = pm2Worker1_.runOnce(*seam);
    const PmCoreSampleBatch batch = pm2Worker2_.runOnce(
        *bus, cores, pm2BclkSpin_->value(), pm2TccSpin_->value());
    pm2Mon_.onPm3Done(batch);
    const Pm2DoneResult done = pm2Mon_.onPm2Done(
        *bus, cores, ev, executionMode(), static_cast<unsigned>(pm2MaxPollsSpin_->value()));

    pm2Table_->clearContents();
    pm2Table_->setColumnCount(6);
    pm2Table_->setHorizontalHeaderLabels(
        QStringList() << QStringLiteral("Core") << QStringLiteral("Ratio")
                      << QStringLiteral("Freq (MHz)") << QStringLiteral("VID (mV)")
                      << QStringLiteral("DTS (C)") << QStringLiteral("OCMB 0x1c"));
    const std::size_t rows = std::max(batch.cores.size(), done.ocmb1cValues.size());
    pm2Table_->setRowCount(static_cast<int>(rows));
    for (std::size_t i = 0; i < rows; ++i) {
        if (i < batch.cores.size()) {
            const CoreMonitorSample &s = batch.cores[i];
            setTableCell(pm2Table_, static_cast<int>(i), 0, QString::number(s.cpuIndex));
            setTableCell(pm2Table_, static_cast<int>(i), 1, QString::number(s.ratio, 'f', 2));
            setTableCell(pm2Table_, static_cast<int>(i), 2, QString::number(s.freqMhz));
            setTableCell(pm2Table_, static_cast<int>(i), 3, QString::number(s.vidMv));
            setTableCell(pm2Table_, static_cast<int>(i), 4, QString::number(s.dtsTempC));
        }
        if (i < done.ocmb1cValues.size()) {
            setTableCell(pm2Table_, static_cast<int>(i), 5, formatHex32Q(done.ocmb1cValues[i]));
        }
    }

    const int err = (done.status.error != 0) ? done.status.error : batch.error;
    pm2SummaryLabel_->setText(
        QStringLiteral("TelemetryLabels=%1 | Restretch=%2 | Quirks=%3 | Err=%4")
            .arg(static_cast<unsigned>(done.telemetryLabels.size()))
            .arg(pm2Mon_.restretchCount())
            .arg(formatQuirks(done.status))
            .arg(err));
    setStatus(err == 0
                  ? QStringLiteral("PM2 sampled %1 cores (restretch=%2).")
                        .arg(static_cast<unsigned>(batch.cores.size()))
                        .arg(pm2Mon_.restretchCount())
                  : QStringLiteral("PM2 sample error (err=%1, quirks=%2).")
                        .arg(err).arg(formatQuirks(done.status)),
              err != 0, err);
}

void R9D08XocPmToolsPanel::onPm2TogglePoll(bool checked) {
    if (checked) {
        if (!requireIntelLiveBus(QStringLiteral("PM2 poll"))) {
            const QSignalBlocker b(pm2PollBtn_);
            pm2PollBtn_->setChecked(false);
            return;
        }
        pm2PollBtn_->setText(QStringLiteral("Stop Poll"));
        pm2Timer_->start();
    } else {
        pm2Timer_->stop();
        pm2Mon_.close();
        const QSignalBlocker b(pm2PollBtn_);
        pm2PollBtn_->setChecked(false);
        pm2PollBtn_->setText(QStringLiteral("Start Poll"));
    }
}

// ============================================================================
// 7. pm3 Slots (NVL R8 Read-Only Telemetry: MSR 0x196 + VZEDC ADC + tick%15)
// ============================================================================

void R9D08XocPmToolsPanel::onPm3Init() {
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("PM3 Init"));
    if (!bus) return;
    const std::vector<CoreDescriptor> cores = currentCoreDescriptors();
    std::shared_ptr<PlatformEnv> env = resolvePlatformEnv();
    const Pm3InitResult res = pm3Mon_.init(*bus, cores, *env, pm3UseAdcCheck_->isChecked());
    pm3SummaryLabel_->setText(
        QStringLiteral("MSR 0x196 Flag=%1 (FastPath=%2) | AdcPrompt=%3 | UseADC=%4")
            .arg(formatHex16Q(res.pllFastPathFlag),
                 pm3Mon_.usesMsr196FastPath() ? QStringLiteral("true") : QStringLiteral("false"),
                 res.adcPromptShown ? QStringLiteral("true") : QStringLiteral("false"),
                 res.usingAdcReader ? QStringLiteral("true") : QStringLiteral("false")));
    setStatus(res.status.error == 0
                  ? QStringLiteral("PM3 initialized (MSR 0x196=%1, ADC=%2).")
                        .arg(formatHex16Q(res.pllFastPathFlag),
                             res.usingAdcReader ? QStringLiteral("true") : QStringLiteral("false"))
                  : QStringLiteral("PM3 init failed (err=%1).").arg(res.status.error),
              res.status.error != 0, res.status.error);
}

void R9D08XocPmToolsPanel::onPm3SampleTick() {
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("PM3 sample"));
    if (!bus) {
        if (pm3Timer_ && pm3Timer_->isActive()) onPm3TogglePoll(false);
        return;
    }
    std::shared_ptr<PlatformMemCfgSeam> seam = resolveMemCfgSeam();
    const std::vector<CoreDescriptor> cores = currentCoreDescriptors();
    const Pm1DoneEvent ev = pm3Worker1_.runOnce(*seam);
    const PmCoreSampleBatch batch = pm3Worker2_.runOnce(
        *bus, cores, pm3BclkSpin_->value(), pm3TccSpin_->value(),
        seam.get(), pm3Mon_.usingAdcReader(), executionMode());
    pm3Mon_.onPm3Done(batch);
    const Pm3DoneResult done = pm3Mon_.onPm2Done(
        *bus, cores, ev, seam.get(),
        static_cast<unsigned>(pm3CcdCountSpin_->value()), executionMode());

    pm3Table_->clearContents();
    pm3Table_->setColumnCount(7);
    pm3Table_->setHorizontalHeaderLabels(
        QStringList() << QStringLiteral("Core") << QStringLiteral("Source")
                      << QStringLiteral("Ratio") << QStringLiteral("Freq (MHz)")
                      << QStringLiteral("VID (mV)") << QStringLiteral("DTS (C)")
                      << QStringLiteral("OCMB 0x1c"));
    const std::size_t rows = std::max(batch.cores.size(), done.ocmb1cValues.size());
    pm3Table_->setRowCount(static_cast<int>(rows));
    for (std::size_t i = 0; i < rows; ++i) {
        if (i < batch.cores.size()) {
            const CoreMonitorSample &s = batch.cores[i];
            setTableCell(pm3Table_, static_cast<int>(i), 0, QString::number(s.cpuIndex));
            setTableCell(pm3Table_, static_cast<int>(i), 1,
                         s.usedMsr196 ? QStringLiteral("MSR 0x196") : QStringLiteral("MSR 0x198"));
            setTableCell(pm3Table_, static_cast<int>(i), 2, QString::number(s.ratio, 'f', 2));
            setTableCell(pm3Table_, static_cast<int>(i), 3, QString::number(s.freqMhz));
            setTableCell(pm3Table_, static_cast<int>(i), 4, QString::number(s.vidMv));
            setTableCell(pm3Table_, static_cast<int>(i), 5, QString::number(s.dtsTempC));
        }
        if (i < done.ocmb1cValues.size()) {
            setTableCell(pm3Table_, static_cast<int>(i), 6, formatHex32Q(done.ocmb1cValues[i]));
        } else {
            setTableCell(pm3Table_, static_cast<int>(i), 6, QStringLiteral("(skip)"));
        }
    }

    const int err = (done.status.error != 0) ? done.status.error : batch.error;
    pm3SummaryLabel_->setText(
        QStringLiteral("Tick=%1 | Polled0x1c=%2 | FastPath=%3 | UseADC=%4 | Labels=%5")
            .arg(static_cast<qulonglong>(done.tickIndex))
            .arg(done.polledOcmb1cThisTick ? QStringLiteral("true") : QStringLiteral("false"),
                 pm3Mon_.usesMsr196FastPath() ? QStringLiteral("true") : QStringLiteral("false"),
                 pm3Mon_.usingAdcReader() ? QStringLiteral("true") : QStringLiteral("false"))
            .arg(static_cast<unsigned>(done.telemetryLabels.size())));
    setStatus(err == 0
                  ? QStringLiteral("PM3 tick %1 complete (OCMB 0x1c polled=%2).")
                        .arg(static_cast<qulonglong>(done.tickIndex))
                        .arg(done.polledOcmb1cThisTick ? QStringLiteral("true") : QStringLiteral("false"))
                  : QStringLiteral("PM3 tick error (err=%1).").arg(err),
              err != 0, err);
}

void R9D08XocPmToolsPanel::onPm3TogglePoll(bool checked) {
    if (checked) {
        if (!requireIntelLiveBus(QStringLiteral("PM3 poll"))) {
            const QSignalBlocker b(pm3PollBtn_);
            pm3PollBtn_->setChecked(false);
            return;
        }
        pm3PollBtn_->setText(QStringLiteral("Stop Poll"));
        pm3Timer_->start();
    } else {
        pm3Timer_->stop();
        pm3Mon_.close();
        const QSignalBlocker b(pm3PollBtn_);
        pm3PollBtn_->setChecked(false);
        pm3PollBtn_->setText(QStringLiteral("Start Poll"));
    }
}

// ============================================================================
// 8. perfbias Slots (Intel GB Bias + ARL 8 Presets + GNR-SP 8 Presets)
// ============================================================================

void R9D08XocPmToolsPanel::onPerfBiasReadIntel() {
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("PerfBias read"));
    if (!bus) return;
    const unsigned cpu0 = baseCpuSpin_ ? static_cast<unsigned>(baseCpuSpin_->value()) : 0u;
    bool enabled = false;
    const int rc = IntelPerfBiasTool::isEnabled(*bus, cpu0, enabled);
    if (rc == 0) {
        pbIntelEnableCheck_->setChecked(enabled);
        pbIntelStateLabel_->setText(
            QStringLiteral("State: %1").arg(enabled ? QStringLiteral("ENABLED (bit1=1)")
                                                    : QStringLiteral("DISABLED (bit1=0)")));
    }
    std::vector<std::pair<QString, QString> > rows;
    rows.push_back(std::make_pair(QStringLiteral("MSR 0x48 CPU"), QString::number(cpu0)));
    rows.push_back(std::make_pair(QStringLiteral("STIBP Bit 1"), enabled ? QStringLiteral("1") : QStringLiteral("0")));
    rows.push_back(std::make_pair(QStringLiteral("Error"), QString::number(rc)));
    populateKeyValueTable(pbTable_, rows);
    setStatus(rc == 0
                  ? QStringLiteral("Intel PerfBias read: bit 1 = %1.").arg(enabled ? 1 : 0)
                  : QStringLiteral("Intel PerfBias read failed (err=%1).").arg(rc),
              rc != 0, rc);
}

void R9D08XocPmToolsPanel::onPerfBiasApplyIntel() {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("Intel PerfBias apply requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    const bool enable = pbIntelEnableCheck_->isChecked();
    const std::vector<unsigned> cpus = currentCpuIndices();
    if (!confirmWrite(QStringLiteral("Apply Intel PerfBias (MSR 0x48)"),
                      QStringLiteral("Set MSR 0x48 bit 1 = %1 across %2 CPU(s)?")
                          .arg(enable ? 1 : 0).arg(static_cast<unsigned>(cpus.size())))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("Intel PerfBias apply"));
    if (!bus) return;
    const ActionStatus st = IntelPerfBiasTool::apply(*bus, cpus, enable);
    if (st.error == 0) {
        pbIntelStateLabel_->setText(
            QStringLiteral("State: %1").arg(enable ? QStringLiteral("ENABLED (bit1=1)")
                                                   : QStringLiteral("DISABLED (bit1=0)")));
    }
    appendOpsLogRows(pbTable_, QStringLiteral("perfbias intel_perfbias"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("Intel PerfBias applied (bit1=%1).").arg(enable ? 1 : 0)
                  : QStringLiteral("Intel PerfBias apply failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::onPerfBiasApplyArl() {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("ARL PerfBias apply requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    const ArlPerfBiasPreset preset =
        static_cast<ArlPerfBiasPreset>(pbArlPresetCombo_->currentData().toInt());
    const QString label = QString::fromLatin1(ArlPerfBiasTool::presetLabel(preset));
    if (!confirmWrite(QStringLiteral("Apply ARL PerfBias Preset"),
                      QStringLiteral("Write ARL PerfBias preset '%1' (MSR 0x48/0x1a4/0x1320..0x1327)?").arg(label))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("ARL PerfBias apply"));
    if (!bus) return;
    const std::vector<CoreDescriptor> cores = currentCoreDescriptors();
    const ActionStatus st = ArlPerfBiasTool::apply(*bus, cores, preset);
    appendOpsLogRows(pbTable_, QStringLiteral("perfbias arl_perf_bias (%1)").arg(label), st);
    setStatus(st.error == 0
                  ? QStringLiteral("ARL PerfBias preset '%1' applied.").arg(label)
                  : QStringLiteral("ARL PerfBias apply failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::onPerfBiasPreviewGnr() {
    const GnrSpPerfBiasPreset preset =
        static_cast<GnrSpPerfBiasPreset>(pbGnrPresetCombo_->currentData().toInt());
    const QString label = QString::fromLatin1(GnrSpPerfBiasTool::presetLabel(preset));
    const std::vector<MsrWriteSpec> specs = GnrSpPerfBiasTool::presetMsrTable(preset);
    std::vector<std::pair<QString, QString> > rows;
    rows.push_back(std::make_pair(QStringLiteral("Preset"), label));
    for (std::size_t i = 0; i < specs.size(); ++i) {
        rows.push_back(std::make_pair(formatHex32Q(specs[i].msr), formatHex64Q(specs[i].value)));
    }
    rows.push_back(std::make_pair(QStringLiteral("Post-Write L1"), QStringLiteral("MSR 0x10b |= 1")));
    rows.push_back(std::make_pair(QStringLiteral("Post-Write LLC"), QStringLiteral("MSR 0x98 = 0xffffffffffffffff")));
    populateKeyValueTable(pbTable_, rows);
    setStatus(QStringLiteral("GNR-SP preset '%1' previewed (%2 MSRs, Read-Only).")
                  .arg(label).arg(static_cast<unsigned>(specs.size())),
              false, 0);
}

void R9D08XocPmToolsPanel::onPerfBiasApplyGnr() {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("GNR-SP PerfBias apply requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    const GnrSpPerfBiasPreset preset =
        static_cast<GnrSpPerfBiasPreset>(pbGnrPresetCombo_->currentData().toInt());
    const QString label = QString::fromLatin1(GnrSpPerfBiasTool::presetLabel(preset));
    const std::vector<unsigned> cpus = currentCpuIndices();
    if (!confirmWrite(QStringLiteral("Apply GNR-SP PerfBias Preset"),
                      QStringLiteral("Write GNR-SP preset '%1' + L1/LLC invalidation across %2 CPU(s)?")
                          .arg(label).arg(static_cast<unsigned>(cpus.size())))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("GNR-SP PerfBias apply"));
    if (!bus) return;
    {
        QString genErr;
        int genRc = 0;
        if (!checkIntelLiveGen(ctx_.transports, kIntelGenGnr,
                               QStringLiteral("GNR-SP PerfBias apply"),
                               QStringLiteral("GNR-SP"), genErr, genRc)) {
            setStatus(genErr, true, genRc);
            return;
        }
    }
    const ActionStatus st = GnrSpPerfBiasTool::apply(
        *bus, cpus, preset, std::function<int()>(), executionMode());
    appendOpsLogRows(pbTable_, QStringLiteral("perfbias gnr_sp_perf_bias (%1)").arg(label), st);
    setStatus(st.error == 0
                  ? QStringLiteral("GNR-SP PerfBias preset '%1' applied (quirks: %2).")
                        .arg(label, formatQuirks(st))
                  : QStringLiteral("GNR-SP PerfBias apply failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

// ============================================================================
// 9. arc-oc Slots (Q01 exit(0) -> -ENODEV Safe Guard + IGCL Bridge)
// ============================================================================

void R9D08XocPmToolsPanel::onArcOcInit() {
    std::shared_ptr<IgclAdapter> adapter = resolveIgclAdapter();
    const ActionStatus st = arcOcTool_.init(*adapter, executionMode());
    std::vector<std::pair<QString, QString> > rows;
    rows.push_back(std::make_pair(QStringLiteral("Initialized"),
                                  arcOcTool_.initialized() ? QStringLiteral("true") : QStringLiteral("false")));
    rows.push_back(std::make_pair(QStringLiteral("OC Write Supported"),
                                  arcOcTool_.properties().supported ? QStringLiteral("true") : QStringLiteral("false")));
    rows.push_back(std::make_pair(QStringLiteral("Adapter Count"),
                                  QString::number(static_cast<unsigned>(arcOcTool_.adapterCount()))));
    rows.push_back(std::make_pair(QStringLiteral("Last IGCL Result"), formatHex32Q(arcOcTool_.lastIgclResult())));
    rows.push_back(std::make_pair(QStringLiteral("Q01 Fatal Exit Requested"),
                                  st.fatalExitRequested ? QStringLiteral("true") : QStringLiteral("false")));
    rows.push_back(std::make_pair(QStringLiteral("Error"), QString::number(st.error)));
    rows.push_back(std::make_pair(QStringLiteral("Quirks"), formatQuirks(st)));
    populateKeyValueTable(arcTable_, rows);

    arcSummaryLabel_->setText(
        QStringLiteral("IGCL rc=%1 | Adapters=%2 | Init=%3")
            .arg(formatHex32Q(arcOcTool_.lastIgclResult()))
            .arg(static_cast<unsigned>(arcOcTool_.adapterCount()))
            .arg(arcOcTool_.initialized() ? QStringLiteral("ok") : QStringLiteral("no_device")));
    setStatus(st.error == 0
                  ? QStringLiteral("ARC OC IGCL initialized (%1 adapter(s)).")
                        .arg(static_cast<unsigned>(arcOcTool_.adapterCount()))
                  : QStringLiteral("ARC OC IGCL init returned err=%1 (rc=%2, fatalExit=%3).")
                        .arg(st.error)
                        .arg(formatHex32Q(arcOcTool_.lastIgclResult()),
                             st.fatalExitRequested ? QStringLiteral("true") : QStringLiteral("false")),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::onArcOcRefresh() {
    std::shared_ptr<IgclAdapter> adapter = resolveIgclAdapter();
    std::string summary;
    const ActionStatus st = arcOcTool_.refresh(*adapter, summary);
    const IgclOcState &cur = arcOcTool_.state();
    std::vector<std::pair<QString, QString> > rows;
    rows.push_back(std::make_pair(QStringLiteral("Summary"), QString::fromStdString(summary)));
    rows.push_back(std::make_pair(QStringLiteral("Freq Offset (MHz)"), QString::number(cur.freqOffsetMhz, 'f', 1)));
    rows.push_back(std::make_pair(QStringLiteral("Volt Offset (V)"), QString::number(cur.voltOffsetV, 'f', 3)));
    rows.push_back(std::make_pair(QStringLiteral("Lock Freq (MHz)"), QString::number(cur.lockFreqMhz, 'f', 1)));
    rows.push_back(std::make_pair(QStringLiteral("Lock Volt (mV scaled)"), QString::number(cur.lockVoltMvScaled, 'f', 1)));
    rows.push_back(std::make_pair(QStringLiteral("Power Limit (W)"), QString::number(cur.powerLimitW, 'f', 1)));
    rows.push_back(std::make_pair(QStringLiteral("Power Limit (mW scaled)"), QString::number(cur.powerLimitMwScaled, 'f', 1)));
    rows.push_back(std::make_pair(QStringLiteral("Temp Limit (C)"), QString::number(cur.tempLimitC, 'f', 1)));
    populateKeyValueTable(arcTable_, rows);

    if (st.error == 0) {
        arcSummaryLabel_->setText(QString::fromStdString(summary));
    }
    setStatus(st.error == 0
                  ? QStringLiteral("ARC OC refreshed: %1").arg(QString::fromStdString(summary))
                  : QStringLiteral("ARC OC refresh failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::onArcOcApply() {
    ArcOcApplyRequest req;
    req.freqOffsetMhz = arcFreqOffsetSpin_->value();
    req.voltOffsetV = arcVoltOffsetSpin_->value();
    req.lockFreqMhz = arcLockFreqSpin_->value();
    req.lockVoltV = arcLockVoltSpin_->value();
    req.powerLimitW = arcPowerLimitSpin_->value();
    req.tempLimitC = arcTempLimitSpin_->value();
    req.useLock = arcUseLockCheck_->isChecked();

    if (!confirmWrite(QStringLiteral("Apply Intel ARC OC Settings"),
                      QStringLiteral("Apply ARC GPU OC (FreqOff=%1 MHz, VoltOff=%2 V, Power=%3 W, Temp=%4 C, Lock=%5)?")
                          .arg(req.freqOffsetMhz, 0, 'f', 1)
                          .arg(req.voltOffsetV, 0, 'f', 3)
                          .arg(req.powerLimitW, 0, 'f', 1)
                          .arg(req.tempLimitC, 0, 'f', 1)
                          .arg(req.useLock ? QStringLiteral("true") : QStringLiteral("false")))) {
        return;
    }

    std::shared_ptr<IgclAdapter> adapter = resolveIgclAdapter();
    const ActionStatus st = arcOcTool_.apply(*adapter, req, executionMode());
    std::vector<std::pair<QString, QString> > rows;
    rows.push_back(std::make_pair(QStringLiteral("Error"), QString::number(st.error)));
    rows.push_back(std::make_pair(QStringLiteral("IGCL Result"), formatHex32Q(arcOcTool_.lastIgclResult())));
    rows.push_back(std::make_pair(QStringLiteral("Lock Volt (mV scaled)"),
                                  QString::number(arcOcTool_.state().lockVoltMvScaled, 'f', 1)));
    rows.push_back(std::make_pair(QStringLiteral("Power Limit (mW scaled)"),
                                  QString::number(arcOcTool_.state().powerLimitMwScaled, 'f', 1)));
    populateKeyValueTable(arcTable_, rows);
    setStatus(st.error == 0
                  ? QStringLiteral("ARC OC applied successfully.")
                  : QStringLiteral("ARC OC apply failed (err=%1, rc=%2).")
                        .arg(st.error).arg(formatHex32Q(arcOcTool_.lastIgclResult())),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::onArcOcClose() {
    std::shared_ptr<IgclAdapter> adapter = resolveIgclAdapter();
    arcOcTool_.close(*adapter);
    arcSummaryLabel_->setText(QStringLiteral("IGCL closed."));
    setStatus(QStringLiteral("ARC OC IGCL session closed."), false, 0);
}

// ============================================================================
// 10. hgs Slots (OCMB 0x80000026 / 0x80000027 CCP0..CCP11)
// ============================================================================

void R9D08XocPmToolsPanel::onHgsProbeSupport() {
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("HGS probe"));
    if (!bus) return;
    bool supported = false;
    const ActionStatus st = IntelHgsTool::probeSupport(
        *bus, -1, supported, executionMode(), static_cast<unsigned>(hgsMaxPollsSpin_->value()));
    hgsSupportLabel_->setText(
        QStringLiteral("Support: %1").arg(supported ? QStringLiteral("YES") : QStringLiteral("NO")));
    setStatus(st.error == 0
                  ? QStringLiteral("HGS support probe: %1 (quirks: %2).")
                        .arg(supported ? QStringLiteral("supported") : QStringLiteral("unsupported"),
                             formatQuirks(st))
                  : QStringLiteral("HGS probe failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::onHgsReadRow() {
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("HGS read"));
    if (!bus) return;
    HgsRowValue val;
    const ActionStatus st = IntelHgsTool::readRow(
        *bus,
        static_cast<std::uint8_t>(hgsRowSpin_->value()),
        static_cast<std::uint8_t>(hgsClassSpin_->value()),
        val, executionMode(), static_cast<unsigned>(hgsMaxPollsSpin_->value()));
    hgsTable_->clearContents();
    hgsTable_->setColumnCount(6);
    hgsTable_->setHorizontalHeaderLabels(
        QStringList() << QStringLiteral("Row") << QStringLiteral("Class")
                      << QStringLiteral("Perf Raw") << QStringLiteral("EE Raw")
                      << QStringLiteral("Perf Override") << QStringLiteral("EE Override"));
    if (st.error == 0) {
        hgsTable_->setRowCount(1);
        setTableCell(hgsTable_, 0, 0, QString::number(static_cast<unsigned>(val.row)));
        setTableCell(hgsTable_, 0, 1, QString::number(static_cast<unsigned>(val.cls)));
        setTableCell(hgsTable_, 0, 2, QString::number(static_cast<unsigned>(val.perfRaw)));
        setTableCell(hgsTable_, 0, 3, QString::number(static_cast<unsigned>(val.eeRaw)));
        setTableCell(hgsTable_, 0, 4, val.perfOverrideActive ? QStringLiteral("true") : QStringLiteral("false"));
        setTableCell(hgsTable_, 0, 5, val.eeOverrideActive ? QStringLiteral("true") : QStringLiteral("false"));
        hgsPerfValSpin_->setValue(static_cast<int>(val.perfRaw));
        hgsEeValSpin_->setValue(static_cast<int>(val.eeRaw));
    } else {
        hgsTable_->setRowCount(0);
    }
    setStatus(st.error == 0
                  ? QStringLiteral("HGS CCP%1 class %2: perf=%3 ee=%4.")
                        .arg(static_cast<unsigned>(val.row))
                        .arg(static_cast<unsigned>(val.cls))
                        .arg(static_cast<unsigned>(val.perfRaw))
                        .arg(static_cast<unsigned>(val.eeRaw))
                  : QStringLiteral("HGS readRow failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::onHgsReadAllRows() {
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("HGS read all"));
    if (!bus) return;
    const std::uint8_t cls = static_cast<std::uint8_t>(hgsClassSpin_->value());
    const unsigned maxPolls = static_cast<unsigned>(hgsMaxPollsSpin_->value());
    const unsigned maxRows = static_cast<unsigned>(IntelHgsTool::kMaxRows);

    hgsTable_->clearContents();
    hgsTable_->setColumnCount(6);
    hgsTable_->setHorizontalHeaderLabels(
        QStringList() << QStringLiteral("Row") << QStringLiteral("Class")
                      << QStringLiteral("Perf Raw") << QStringLiteral("EE Raw")
                      << QStringLiteral("Perf Override") << QStringLiteral("EE Override"));
    hgsTable_->setRowCount(0);

    for (unsigned r = 0; r < maxRows; ++r) {
        HgsRowValue val;
        const ActionStatus st = IntelHgsTool::readRow(
            *bus, static_cast<std::uint8_t>(r), cls, val, executionMode(), maxPolls);
        if (st.error != 0) {
            setStatus(QStringLiteral("HGS readAll failed at row %1 (err=%2).").arg(r).arg(st.error),
                      true, st.error);
            return;
        }
        const int rowIdx = hgsTable_->rowCount();
        hgsTable_->insertRow(rowIdx);
        setTableCell(hgsTable_, rowIdx, 0, QString::number(static_cast<unsigned>(val.row)));
        setTableCell(hgsTable_, rowIdx, 1, QString::number(static_cast<unsigned>(val.cls)));
        setTableCell(hgsTable_, rowIdx, 2, QString::number(static_cast<unsigned>(val.perfRaw)));
        setTableCell(hgsTable_, rowIdx, 3, QString::number(static_cast<unsigned>(val.eeRaw)));
        setTableCell(hgsTable_, rowIdx, 4, val.perfOverrideActive ? QStringLiteral("true") : QStringLiteral("false"));
        setTableCell(hgsTable_, rowIdx, 5, val.eeOverrideActive ? QStringLiteral("true") : QStringLiteral("false"));
    }
    setStatus(QStringLiteral("Read all %1 HGS rows for class %2.")
                  .arg(maxRows).arg(static_cast<unsigned>(cls)),
              false, 0);
}

void R9D08XocPmToolsPanel::onHgsWriteRow() {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("HGS write requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    HgsRowWrite req;
    req.row = static_cast<std::uint8_t>(hgsRowSpin_->value());
    req.cls = static_cast<std::uint8_t>(hgsClassSpin_->value());
    req.perfValue = static_cast<std::uint8_t>(hgsPerfValSpin_->value());
    req.eeValue = static_cast<std::uint8_t>(hgsEeValSpin_->value());
    req.perfNoOverride = hgsPerfNoOvCheck_->isChecked();
    req.eeNoOverride = hgsEeNoOvCheck_->isChecked();

    if (!confirmWrite(QStringLiteral("Write Intel HGS Row"),
                      QStringLiteral("Write HGS CCP%1 class %2 (perf=%3, ee=%4, noOvPerf=%5, noOvEe=%6) via OCMB 0x80000027?")
                          .arg(static_cast<unsigned>(req.row))
                          .arg(static_cast<unsigned>(req.cls))
                          .arg(static_cast<unsigned>(req.perfValue))
                          .arg(static_cast<unsigned>(req.eeValue))
                          .arg(req.perfNoOverride ? QStringLiteral("true") : QStringLiteral("false"),
                               req.eeNoOverride ? QStringLiteral("true") : QStringLiteral("false")))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("HGS write"));
    if (!bus) return;

    const ActionStatus st = IntelHgsTool::writeRow(
        *bus, req, executionMode(), static_cast<unsigned>(hgsMaxPollsSpin_->value()));
    setStatus(st.error == 0
                  ? QStringLiteral("HGS CCP%1 class %2 written (quirks: %3).")
                        .arg(static_cast<unsigned>(req.row))
                        .arg(static_cast<unsigned>(req.cls))
                        .arg(formatQuirks(st))
                  : QStringLiteral("HGS writeRow failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

// ============================================================================
// 11. perf-metrics Slots (MSR 0x345/38f/38d/3f1/3f2/329, fixes Q09)
// ============================================================================

void R9D08XocPmToolsPanel::onPerfMetricsCheckAvail() {
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("PerfMetrics availability check"));
    if (!bus) return;
    bool avail = false;
    const int rc = IntelPerfMetricTool::isAvailable(*bus, avail);
    perfMetricSummaryLabel_->setText(
        QStringLiteral("MSR 0x345 bit15 Available: %1 | Samples=%2")
            .arg(avail ? QStringLiteral("YES") : QStringLiteral("NO"))
            .arg(perfMetricTool_.sampleCount()));
    setStatus(rc == 0
                  ? QStringLiteral("PerfMetrics availability (MSR 0x345 bit 15): %1.")
                        .arg(avail ? QStringLiteral("available") : QStringLiteral("not available"))
                  : QStringLiteral("PerfMetrics check failed (err=%1).").arg(rc),
              rc != 0, rc);
}

void R9D08XocPmToolsPanel::onPerfMetricsEnable() {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("PerfMetrics enable requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    const std::vector<unsigned> cpus = currentCpuIndices();
    if (!confirmWrite(QStringLiteral("Enable PerfMetrics Counters"),
                      QStringLiteral("Program MSR 0x38F/0x38D/0x3F1/0x3F2 across %1 CPU(s)?")
                          .arg(static_cast<unsigned>(cpus.size())))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("PerfMetrics enable"));
    if (!bus) return;
    const ActionStatus st = perfMetricTool_.enableCounters(*bus, cpus);
    setStatus(st.error == 0
                  ? QStringLiteral("PerfMetrics counters enabled across %1 CPU(s).")
                        .arg(static_cast<unsigned>(cpus.size()))
                  : QStringLiteral("PerfMetrics enable failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::onPerfMetricsDisable() {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("PerfMetrics disable requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    const std::vector<unsigned> cpus = currentCpuIndices();
    if (!confirmWrite(QStringLiteral("Disable PerfMetrics Counters"),
                      QStringLiteral("Clear PerfMetrics bits in MSR 0x38F/0x38D/0x3F1/0x3F2 across %1 CPU(s)?")
                          .arg(static_cast<unsigned>(cpus.size())))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("PerfMetrics disable"));
    if (!bus) return;
    const ActionStatus st = perfMetricTool_.disableCounters(*bus, cpus);
    setStatus(st.error == 0
                  ? QStringLiteral("PerfMetrics counters disabled.")
                  : QStringLiteral("PerfMetrics disable failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::onPerfMetricsSample() {
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("PerfMetrics sample"));
    if (!bus) {
        if (perfMetricTimer_ && perfMetricTimer_->isActive()) onPerfMetricsTogglePoll(false);
        return;
    }
    const std::vector<unsigned> cpus = currentCpuIndices();
    const PerfMetricSnapshot snap = perfMetricTool_.sample(*bus, cpus, executionMode());

    QStringList headers;
    headers.push_back(QStringLiteral("Row"));
    for (std::size_t c = 0; c < 8u; ++c) {
        headers.push_back(QString::fromStdString(snap.columnHeaders[c]));
    }
    perfMetricTable_->clearContents();
    perfMetricTable_->setColumnCount(9);
    perfMetricTable_->setHorizontalHeaderLabels(headers);

    if (snap.status.error == 0) {
        const int threadRows = static_cast<int>(snap.threads.size());
        perfMetricTable_->setRowCount(threadRows + 3);
        for (int r = 0; r < threadRows; ++r) {
            const PerfMetricThreadSample &ts = snap.threads[static_cast<std::size_t>(r)];
            setTableCell(perfMetricTable_, r, 0, QStringLiteral("CPU %1").arg(ts.cpuIndex));
            for (int c = 0; c < 8; ++c) {
                setTableCell(perfMetricTable_, r, c + 1,
                             QString::number(ts.normalizedPct[static_cast<std::size_t>(c)], 'f', 2));
            }
        }
        setTableCell(perfMetricTable_, threadRows + 0, 0, QStringLiteral("Overall"));
        setTableCell(perfMetricTable_, threadRows + 1, 0, QStringLiteral("Min"));
        setTableCell(perfMetricTable_, threadRows + 2, 0, QStringLiteral("Max"));
        for (int c = 0; c < 8; ++c) {
            const std::size_t idx = static_cast<std::size_t>(c);
            setTableCell(perfMetricTable_, threadRows + 0, c + 1, QString::number(snap.overallValues[idx], 'f', 2));
            setTableCell(perfMetricTable_, threadRows + 1, c + 1, QString::number(snap.minValues[idx], 'f', 2));
            setTableCell(perfMetricTable_, threadRows + 2, c + 1, QString::number(snap.maxValues[idx], 'f', 2));
        }
    } else {
        perfMetricTable_->setRowCount(0);
    }

    perfMetricSummaryLabel_->setText(
        QStringLiteral("Samples=%1 | Threads=%2 | Quirks=%3")
            .arg(snap.sampleCount)
            .arg(static_cast<unsigned>(snap.threads.size()))
            .arg(formatQuirks(snap.status)));
    setStatus(snap.status.error == 0
                  ? QStringLiteral("PerfMetrics sample #%1 complete (quirks: %2).")
                        .arg(snap.sampleCount).arg(formatQuirks(snap.status))
                  : QStringLiteral("PerfMetrics sample failed (err=%1).").arg(snap.status.error),
              snap.status.error != 0, snap.status.error);
}

void R9D08XocPmToolsPanel::onPerfMetricsClearStats() {
    const ActionStatus st = perfMetricTool_.clearStats(executionMode());
    perfMetricSummaryLabel_->setText(
        QStringLiteral("Stats cleared | Samples=%1 | Quirks=%2")
            .arg(perfMetricTool_.sampleCount()).arg(formatQuirks(st)));
    setStatus(QStringLiteral("PerfMetrics Clear Stats (samples=%1, quirks=%2).")
                  .arg(perfMetricTool_.sampleCount()).arg(formatQuirks(st)),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::onPerfMetricsTogglePoll(bool checked) {
    if (checked) {
        if (!requireIntelLiveBus(QStringLiteral("PerfMetrics poll"))) {
            const QSignalBlocker b(perfMetricPollBtn_);
            perfMetricPollBtn_->setChecked(false);
            return;
        }
        perfMetricPollBtn_->setText(QStringLiteral("Stop Poll"));
        perfMetricTimer_->start();
    } else {
        perfMetricTimer_->stop();
        const QSignalBlocker b(perfMetricPollBtn_);
        perfMetricPollBtn_->setChecked(false);
        perfMetricPollBtn_->setText(QStringLiteral("Start 2000ms Poll"));
    }
}

// ============================================================================
// 12. hedt-tools Slots (HEDT Skew + FreqValid + Report + Launch Audit)
// ============================================================================

void R9D08XocPmToolsPanel::onHedtApplyVoltageSkew() {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("HEDT voltage skew requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    const double targetMv = hedtTargetMvSpin_->value();
    const HedtVoltageSkewMode skewMode = (hedtSkewModeCombo_->currentIndex() == 1)
        ? HedtVoltageSkewMode::ConservativeMidSkew
        : HedtVoltageSkewMode::NormalLinearSkew;
    if (!confirmWrite(QStringLiteral("HEDT Apply Voltage Skew"),
                      QStringLiteral("Write per-core skewed OCMB voltages (target=%1 mV, mode=%2)?")
                          .arg(targetMv, 0, 'f', 1).arg(hedtSkewModeCombo_->currentText()))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("HEDT voltage skew"));
    if (!bus) return;
    const std::vector<CoreDescriptor> cores = currentCoreDescriptors();
    const HedtVoltageSkewResult res = IntelHedtWindowTool::applyVoltageSkew(
        *bus, cores, targetMv, skewMode, executionMode());

    hedtTable_->clearContents();
    hedtTable_->setColumnCount(3);
    hedtTable_->setHorizontalHeaderLabels(
        QStringList() << QStringLiteral("CPU") << QStringLiteral("Fused VID (mV)")
                      << QStringLiteral("Applied Skewed (mV)"));
    hedtTable_->setRowCount(static_cast<int>(res.computedVoltagesMv.size()));
    for (std::size_t i = 0; i < res.computedVoltagesMv.size(); ++i) {
        setTableCell(hedtTable_, static_cast<int>(i), 0, QString::number(cores[i].cpuIndex));
        setTableCell(hedtTable_, static_cast<int>(i), 1, QString::number(cores[i].fusedVidMv, 'f', 1));
        setTableCell(hedtTable_, static_cast<int>(i), 2, QString::number(res.computedVoltagesMv[i], 'f', 1));
    }
    setStatus(res.status.error == 0
                  ? QStringLiteral("HEDT voltage skew applied to %1 cores (%2).")
                        .arg(static_cast<unsigned>(res.computedVoltagesMv.size()))
                        .arg(QString::fromStdString(res.status.dialogTitle))
                  : QStringLiteral("HEDT voltage skew failed (err=%1).").arg(res.status.error),
              res.status.error != 0, res.status.error);
}

void R9D08XocPmToolsPanel::onHedtApplyRatioSkew() {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("HEDT ratio skew requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    const std::uint8_t baseRatio = static_cast<std::uint8_t>(hedtBaseRatioSpin_->value());
    const int pctWorst = hedtPctWorstSpin_->value();
    if (!confirmWrite(QStringLiteral("HEDT Apply Ratio Skew"),
                      QStringLiteral("Write skewed per-core ratios (base=%1, worst=%2%) via MSR 0x199/1AD/1AE + OCMB?")
                          .arg(static_cast<unsigned>(baseRatio)).arg(pctWorst))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("HEDT ratio skew"));
    if (!bus) return;
    const std::vector<CoreDescriptor> cores = currentCoreDescriptors();
    const HedtRatioSkewResult res = IntelHedtWindowTool::applyRatioSkew(
        *bus, cores, baseRatio, pctWorst, executionMode());

    hedtTable_->clearContents();
    hedtTable_->setColumnCount(4);
    hedtTable_->setHorizontalHeaderLabels(
        QStringList() << QStringLiteral("CPU") << QStringLiteral("Fused VID (mV)")
                      << QStringLiteral("Target Ratio") << QStringLiteral("MaxRatioPC Write"));
    hedtTable_->setRowCount(static_cast<int>(res.perCoreRatios.size()));
    for (std::size_t i = 0; i < res.perCoreRatios.size(); ++i) {
        setTableCell(hedtTable_, static_cast<int>(i), 0, QString::number(cores[i].cpuIndex));
        setTableCell(hedtTable_, static_cast<int>(i), 1, QString::number(cores[i].fusedVidMv, 'f', 1));
        setTableCell(hedtTable_, static_cast<int>(i), 2, QString::number(static_cast<unsigned>(res.perCoreRatios[i])));
        setTableCell(hedtTable_, static_cast<int>(i), 3, QString::number(static_cast<unsigned>(res.maxRatioPcWrites[i])));
    }
    setStatus(res.status.error == 0
                  ? QStringLiteral("HEDT ratio skew applied (bestCores=%1, quirks=%2).")
                        .arg(res.bestCoreCount).arg(formatQuirks(res.status))
                  : QStringLiteral("HEDT ratio skew failed (err=%1).").arg(res.status.error),
              res.status.error != 0, res.status.error);
}

void R9D08XocPmToolsPanel::onHedtTestHotkeyLoop() {
    const ActionStatus st = IntelHedtWindowTool::startHotkeyLoop(true, executionMode());
    appendOpsLogRows(hedtTable_, QStringLiteral("hedt-tools startHotkeyLoop"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("Hotkey loop stub invoked in Replay mode (Q16).")
                  : QStringLiteral("Hotkey loop not supported on Linux (err=%1, Q16).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::onFreqValidInit() {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("FreqValid Init requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    const std::vector<unsigned> cpus = currentCpuIndices();
    if (!confirmWrite(QStringLiteral("FreqValid Init (Save MSRs & Max Limits)"),
                      QStringLiteral("Save MSR 0x1AD/1AE/650/19A and max out PL1/PL2 + ICCMAX?"))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("FreqValid Init"));
    if (!bus) return;
    const ActionStatus st = freqValidTool_.init(*bus, cpus, executionMode());
    appendOpsLogRows(hedtTable_, QStringLiteral("hedt-tools freq_valid init"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("FreqValid initialized (MSRs saved, limits maxed).")
                  : QStringLiteral("FreqValid init failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::onFreqValidApply() {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("FreqValid Apply requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    FreqValidRequest req;
    req.targetCpuIndex = static_cast<unsigned>(fvTargetCpuSpin_->value());
    req.baseRatio = static_cast<std::uint8_t>(fvBaseRatioSpin_->value());
    req.validationRatio = static_cast<std::uint8_t>(fvValidRatioSpin_->value());
    req.isHybrid = fvHybridCheck_->isChecked();
    req.targetWindowName = fvWindowNameEdit_->text().trimmed().toStdString();

    if (!confirmWrite(QStringLiteral("FreqValid Apply Validation Spike"),
                      QStringLiteral("Spike CPU %1 from base %2 to validation ratio %3 (Q02 safe seam)?")
                          .arg(req.targetCpuIndex)
                          .arg(static_cast<unsigned>(req.baseRatio))
                          .arg(static_cast<unsigned>(req.validationRatio)))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("FreqValid Apply"));
    if (!bus) return;
    std::shared_ptr<PlatformEnv> env = resolvePlatformEnv();
    const ActionStatus st = freqValidTool_.applyValidation(*bus, *env, req, executionMode());
    appendOpsLogRows(hedtTable_, QStringLiteral("hedt-tools freq_valid apply"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("FreqValid validation spike complete (windowFound=%1, quirks=%2).")
                        .arg(freqValidTool_.lastWindowFound() ? QStringLiteral("true") : QStringLiteral("false"),
                             formatQuirks(st))
                  : QStringLiteral("FreqValid apply failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::onFreqValidCloseRestore() {
    if (!liveLowLevelBus()) {
        setStatus(QStringLiteral("FreqValid Close/Restore requires live low-level bus (-ENODEV)."), true, -ENODEV);
        return;
    }
    const std::vector<unsigned> cpus = currentCpuIndices();
    const bool restoreRing = fvRestoreRingDbCheck_->isChecked();
    if (!confirmWrite(QStringLiteral("FreqValid Close & Restore MSRs"),
                      QStringLiteral("Restore saved MSR 0x1AD/1AE/650 and clear MSR 0x19A bits 0,1,4 across %1 CPU(s)?")
                          .arg(static_cast<unsigned>(cpus.size())))) {
        return;
    }
    R8LowLevelBus *bus = requireIntelLiveBus(QStringLiteral("FreqValid Close/Restore"));
    if (!bus) return;
    const ActionStatus st = freqValidTool_.closeRestore(*bus, cpus, restoreRing, executionMode());
    appendOpsLogRows(hedtTable_, QStringLiteral("hedt-tools freq_valid closeRestore"), st);
    setStatus(st.error == 0
                  ? QStringLiteral("FreqValid MSRs restored cleanly.")
                  : QStringLiteral("FreqValid restore failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
}

void R9D08XocPmToolsPanel::onIntelReportGenerate() {
    IntelReportInputs in;
    in.cpuBrand = repCpuBrandEdit_->text().toStdString();
    in.motherboard = repMoboEdit_->text().toStdString();
    in.isGnrSp = repGnrSpCheck_->isChecked();
    in.vrVoltLimitMv = repVrVoltLimitSpin_->value();
    in.pl1Maxed = repPl1MaxedCheck_->isChecked();
    in.pl2Maxed = repPl2MaxedCheck_->isChecked();
    in.tauMaxed = repTauMaxedCheck_->isChecked();
    in.iccmaxDisabled = repIccmaxDisCheck_->isChecked();
    in.iccmaxMaxed = repIccmaxMaxedCheck_->isChecked();
    in.hwGuidedSchEnabled = repHgsEnCheck_->isChecked();
    in.rthDisabled = repRthDisCheck_->isChecked();
    in.dynamicMemEnabled = repDynMemCheck_->isChecked();
    in.vrIccmaxMaxed = repVrIccMaxedCheck_->isChecked();
    in.vrFastIccmaxMaxed = repVrFastIccMaxedCheck_->isChecked();
    in.vrTdcEnabled = repVrTdcEnCheck_->isChecked();
    in.pppOverride = repPppOverrideCheck_->isChecked();
    in.eeTurboDisabled = repEeTurboDisCheck_->isChecked();
    in.ringEeDisabled = repRingEeDisCheck_->isChecked();
    in.iaCepDisabled = repIaCepDisCheck_->isChecked();

    std::shared_ptr<PlatformMemCfgSeam> seam = resolveMemCfgSeam();
    const IntelReportOutput rep = IntelReportUiTool::generateReport(
        in, in.isGnrSp ? seam.get() : nullptr);
    lastReportText_ = QString::fromStdString(rep.fullReportText);
    repTextView_->setPlainText(lastReportText_);

    std::vector<std::pair<QString, QString> > rows;
    rows.push_back(std::make_pair(QStringLiteral("OC Concerns"),
                                  QString::number(static_cast<unsigned>(rep.concerns.size()))));
    rows.push_back(std::make_pair(QStringLiteral("GNR-SP Sections"),
                                  QString::number(static_cast<unsigned>(rep.gnrSectionNames.size()))));
    for (std::size_t i = 0; i < rep.concerns.size(); ++i) {
        rows.push_back(std::make_pair(
            QStringLiteral("Concern[%1]").arg(static_cast<unsigned>(i)),
            QString::fromStdString(rep.concerns[i])));
    }
    populateKeyValueTable(hedtTable_, rows);
    setStatus(rep.status.error == 0
                  ? QStringLiteral("Intel Report generated (%1 concerns, %2 GNR sections).")
                        .arg(static_cast<unsigned>(rep.concerns.size()))
                        .arg(static_cast<unsigned>(rep.gnrSectionNames.size()))
                  : QStringLiteral("Intel Report failed (err=%1).").arg(rep.status.error),
              rep.status.error != 0, rep.status.error);
}

bool R9D08XocPmToolsPanel::saveIntelReportFile(const QString &filePath) {
    if (lastReportText_.isEmpty()) {
        onIntelReportGenerate();
    }
    std::shared_ptr<ProfileStore> store = resolveProfileStore();
    const ActionStatus st = IntelReportUiTool::saveReport(
        *store, lastReportText_.toStdString(), filePath.toStdString(), executionMode());
    setStatus(st.error == 0
                  ? QStringLiteral("Intel Report saved (%1, quirks: %2).")
                        .arg(QString::fromStdString(st.dialogBody), formatQuirks(st))
                  : QStringLiteral("Intel Report save failed (err=%1).").arg(st.error),
              st.error != 0, st.error);
    return st.error == 0;
}

void R9D08XocPmToolsPanel::onIntelReportSave() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) return;
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("Save Intel OC Report"), QStringLiteral("report.txt"),
        QStringLiteral("Text Files (*.txt);;All Files (*)"));
    if (!path.isEmpty()) (void)saveIntelReportFile(path);
}

void R9D08XocPmToolsPanel::onLaunchAuditRun() {
    S04bLaunchContext lctx;
    const int pIdx = launchPlatformCombo_->currentIndex();
    if (pIdx == 1) lctx.isArl = true;
    else if (pIdx == 2) lctx.isGnrSp = true;
    else if (pIdx == 3) lctx.isNvl = true;
    else if (pIdx == 4) lctx.isAmd = true;

    const char *kActions[8] = {
        "Monitoring", "Intel_Perf_Bais", "HGS", "Perf_Metrics",
        "Intel_HEDT", "Freq_Validation", "CPU_Report", "ARC_OC"
    };
    hedtTable_->clearContents();
    hedtTable_->setColumnCount(5);
    hedtTable_->setHorizontalHeaderLabels(
        QStringList() << QStringLiteral("Action") << QStringLiteral("Allowed")
                      << QStringLiteral("Target Panel") << QStringLiteral("Tier-2 Hidden")
                      << QStringLiteral("Error"));
    hedtTable_->setRowCount(8);

    R8LowLevelBus *bus = liveLowLevelBus();
    for (int i = 0; i < 8; ++i) {
        const S04bLaunchDecision d = evaluateS04bMainWindowLaunch(
            lctx, std::string(kActions[i]), bus, executionMode());
        setTableCell(hedtTable_, i, 0, QString::fromLatin1(kActions[i]));
        setTableCell(hedtTable_, i, 1, d.allowed ? QStringLiteral("true") : QStringLiteral("false"));
        setTableCell(hedtTable_, i, 2, QString::fromStdString(d.targetPanel));
        setTableCell(hedtTable_, i, 3, d.hiddenTier2 ? QStringLiteral("true") : QStringLiteral("false"));
        setTableCell(hedtTable_, i, 4, QString::number(d.error));
    }
    setStatus(QStringLiteral("S04b MainWindow launch audit evaluated for %1 (8 actions).")
                  .arg(launchPlatformCombo_->currentText()),
              false, 0);
}

R9D08XocPmToolsPanel *addR9D08Tab(QTabWidget *tabs, const R9PanelLiveContext &ctx) {
    if (!tabs) return nullptr;
    auto *panel = new R9D08XocPmToolsPanel(ctx, tabs);
    tabs->addTab(panel, QStringLiteral("Intel XOC & PM"));
    return panel;
}

} } // namespace octool::gui
