// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d04_board_vrm_widget.h"

#include "core/board_panel.h"
#include "core/board_qt_number.h"
#include "core/r8_bus_vrm.h"
#include "core/r9_live_transport.h"

#include <QCheckBox>
#include <QCloseEvent>
#include <QColor>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFileDialog>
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
#include <QPointF>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QStringList>
#include <QTabWidget>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTimer>
#include <QVBoxLayout>
#include <QVariant>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace octool { namespace gui {

namespace {

using namespace octool::core;
using namespace octool::core::s02a;

static const std::size_t kMaxHistoryPoints = 60u;

QStringList splitTrimmedNonEmpty(const QString &text, QChar sep) {
    QStringList out;
    const QStringList parts = text.split(sep);
    for (int i = 0; i < parts.size(); ++i) {
        const QString item = parts.at(i).trimmed();
        if (!item.isEmpty()) {
            out.push_back(item);
        }
    }
    return out;
}

bool parseStrictIntField(const QString &text, int minVal, int maxVal, int &out) {
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty()) return false;
    bool ok = false;
    const int val = trimmed.toInt(&ok, 10);
    if (!ok || val < minVal || val > maxVal) return false;
    out = val;
    return true;
}

bool parseStrictDoubleField(const QString &text, double minVal, double maxVal, double &out) {
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty()) return false;
    bool ok = false;
    const double val = trimmed.toDouble(&ok);
    if (!ok || !std::isfinite(val) || val < minVal || val > maxVal) return false;
    out = val;
    return true;
}

bool parsePortU16(const QString &text, std::uint16_t &out) {
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty()) return false;
    bool ok = false;
    unsigned int val = 0;
    if (trimmed.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)) {
        val = trimmed.mid(2).toUInt(&ok, 16);
    } else {
        val = trimmed.toUInt(&ok, 10);
    }
    if (!ok || val == 0u || val > 0xffffu) return false;
    out = static_cast<std::uint16_t>(val);
    return true;
}

bool parseOptionalIntEdit(const QLineEdit *edit, int minVal, int maxVal,
                          bool &hasOut, int &valOut, QString &errOut, const char *label) {
    hasOut = false;
    valOut = 0;
    if (!edit) return true;
    const QString t = edit->text().trimmed();
    if (t.isEmpty()) return true;
    if (!parseStrictIntField(t, minVal, maxVal, valOut)) {
        errOut = QStringLiteral("Invalid integer for %1: '%2'").arg(QString::fromLatin1(label), t);
        return false;
    }
    hasOut = true;
    return true;
}

bool parseOptionalDoubleEdit(const QLineEdit *edit, double minVal, double maxVal,
                             bool &hasOut, double &valOut, QString &errOut, const char *label) {
    hasOut = false;
    valOut = 0.0;
    if (!edit) return true;
    const QString t = edit->text().trimmed();
    if (t.isEmpty()) return true;
    if (!parseStrictDoubleField(t, minVal, maxVal, valOut)) {
        errOut = QStringLiteral("Invalid number for %1: '%2'").arg(QString::fromLatin1(label), t);
        return false;
    }
    hasOut = true;
    return true;
}

double stripUnitToDouble(const std::string &text) {
    QString s = QString::fromStdString(text).trimmed();
    if (s.endsWith(QStringLiteral("mv"), Qt::CaseInsensitive)) {
        s.chop(2);
    } else if (s.endsWith(QStringLiteral("A")) || s.endsWith(QStringLiteral("a")) ||
               s.endsWith(QStringLiteral("w")) || s.endsWith(QStringLiteral("W")) ||
               s.endsWith(QStringLiteral("C")) || s.endsWith(QStringLiteral("c"))) {
        s.chop(1);
    }
    bool ok = false;
    const double val = s.trimmed().toDouble(&ok);
    return (ok && std::isfinite(val)) ? val : 0.0;
}

QString formatS02aError(const QString &prefix, const S02aStatus &st) {
    QString msg = prefix;
    if (!st.detail.empty()) {
        msg += QStringLiteral(": ") + QString::fromStdString(st.detail);
    }
    msg += QStringLiteral(" (err=%1").arg(st.error);
    if (st.resumeError != 0) {
        msg += QStringLiteral(", resumeErr=%1").arg(st.resumeError);
    }
    msg += QLatin1Char(')');
    return msg;
}

QWidget *wrapInScrollArea(QWidget *content, QWidget *parent) {
    auto *scroll = new QScrollArea(parent);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidget(content);
    return scroll;
}

QColor seriesColorForIndex(int idx) {
    static const QRgb kPalette[6] = {
        0xff4fc3f7u,
        0xff81c784u,
        0xffffb74du,
        0xffef5350u,
        0xffba68c8u,
        0xff4dd0e1u
    };
    return QColor::fromRgb(kPalette[idx % 6]);
}

const char *vrmMonitorModeName(R9D04VrmMonitorPanel::Mode mode) {
    switch (mode) {
    case R9D04VrmMonitorPanel::ModeVrmRead:      return "vrmread";
    case R9D04VrmMonitorPanel::ModeVrmReadAm5:   return "vrmread-am5";
    case R9D04VrmMonitorPanel::ModeVrmReadFree:  return "vrmread-free";
    case R9D04VrmMonitorPanel::ModeVrmReadEcram: return "vrmread-ecram";
    case R9D04VrmMonitorPanel::ModeVrmZenith:    return "vrmzenith";
    }
    return "vrmread";
}

bool isVrmMonitorCaptureAction(const std::string &action) {
    return action == "vrmread" ||
           action == "vrmread-am5" ||
           action == "vrmread-free" ||
           action == "vrmread-free-ecram" ||
           action == "vrmzenith";
}

R9D04VrmMonitorPanel::Mode modeFromCaptureAction(const std::string &action) {
    if (action == "vrmread-am5") return R9D04VrmMonitorPanel::ModeVrmReadAm5;
    if (action == "vrmread-free") return R9D04VrmMonitorPanel::ModeVrmReadFree;
    if (action == "vrmread-free-ecram" || action == "vrmread-ecram") {
        return R9D04VrmMonitorPanel::ModeVrmReadEcram;
    }
    if (action == "vrmzenith") return R9D04VrmMonitorPanel::ModeVrmZenith;
    return R9D04VrmMonitorPanel::ModeVrmRead;
}

bool isAmdPciHost(R8LowLevelBus *lowLevel) {
    if (!lowLevel) return false;
    std::uint32_t idReg = 0u;
    if (lowLevel->pciRead(0u, 0u, 0u, 0x00u, 4, idReg) != 0) return false;
    const std::uint16_t vendor = static_cast<std::uint16_t>(idReg & 0xffffu);
    return vendor == 0x1022u || vendor == 0x1002u;
}

bool isIntelOnlyVrmTypeId(std::uint16_t typeId) {
    return typeId == R8VrmFactory::TypeVrm3701Ec ||
           typeId == R8VrmFactory::TypeVrm3701NvlI2c;
}

// Lightweight read-only probe for ASP2206 (MPS MP2857 @ EC-SMBus 0x86, MFR_ID=0x02)
// on AMD hosts so vrmread-ecram can enable SafeHardwareWrite Bank 4 pout_w modular unwrap.
// Never masks EC arbitration resumeError; cleanly returns false on Miss/BusError.
bool detectAsp2206ForEcram(const R9LiveTransportBundle &bundle,
                           int *resumeErrorOut = nullptr) {
    if (resumeErrorOut) *resumeErrorOut = 0;
    if (!bundle.ec || !bundle.ecSmbus || !isAmdPciHost(bundle.lowLevel.get())) {
        return false;
    }
    int resumeErr = 0;
    R8EcArbitrationGuard guard(bundle.ec.get(), &resumeErr);
    if (guard.acquireError() != 0) {
        return false;
    }
    bool detected = false;
    if (bundle.ecSmbus->probeAddress(0x86u) == R8BusProbeStatus::Hit) {
        std::uint8_t b99[1] = {0u};
        const std::uint8_t cmd99 = 0x99u;
        if (bundle.ecSmbus->writeByte(0x86u, 0x00u, 0x00u) == 0 &&
            bundle.ecSmbus->readBlock(0x86u, &cmd99, 1u, b99, 1u) == 0 &&
            b99[0] == 0x02u) {
            detected = true;
        }
    }
    const int relRc = guard.release();
    if (resumeErr == 0 && relRc != 0) resumeErr = relRc;
    if (resumeErrorOut) *resumeErrorOut = resumeErr;
    return detected;
}

// Read-only probe for W790 Infineon XDPE152C4 (@ EC-SMBus 0xbe, IC_DEVICE_ID 0xad = [0x03,0x8c]
// or [0x8c]) on Intel hosts so vrmread-ecram can disambiguate Bank 4 8-bit wrapping on BOTH
// iout_a and pout_w using direct PMBus Page 0 READ_IOUT (0x8c) & READ_POUT (0x96).
// Never masks EC arbitration resumeError; cleanly returns false on Miss/BusError.
bool detectW790Vrm152cForEcram(const R9LiveTransportBundle &bundle,
                               W790EcramWrapHint &hintOut,
                               int *resumeErrorOut = nullptr) {
    hintOut = W790EcramWrapHint();
    if (resumeErrorOut) *resumeErrorOut = 0;
    if (!bundle.ec || !bundle.ecSmbus || isAmdPciHost(bundle.lowLevel.get()) ||
        r9RequireIntelLiveHost(bundle) != 0) {
        return false;
    }
    int resumeErr = 0;
    R8EcArbitrationGuard guard(bundle.ec.get(), &resumeErr);
    if (guard.acquireError() != 0) {
        return false;
    }
    if (bundle.ecSmbus->probeAddress(0xbeu) == R8BusProbeStatus::Hit) {
        std::uint8_t adBuf[2] = {0u, 0u};
        const std::uint8_t cmdAd = 0xadu;
        int rc = bundle.ecSmbus->writeByte(0xbeu, 0x00u, 0x00u);
        if (rc == 0) {
            rc = bundle.ecSmbusConcrete
                     ? bundle.ecSmbusConcrete->readSmbusBlock(0xbeu, cmdAd, adBuf, 2u)
                     : bundle.ecSmbus->readBlock(0xbeu, &cmdAd, 1u, adBuf, 2u);
        }
        if (rc == 0 &&
            (adBuf[0] == 0x8cu ||
             (adBuf[0] >= 0x01u && adBuf[0] <= 0x04u && adBuf[1] == 0x8cu))) {
            std::uint16_t rawIout = 0u;
            std::uint16_t rawPout = 0u;
            if (bundle.ecSmbus->readWord(0xbeu, 0x8cu, rawIout) == 0 &&
                bundle.ecSmbus->readWord(0xbeu, 0x96u, rawPout) == 0) {
                hintOut.active = true;
                hintOut.pmbusIoutA = r8DecodeLinear11(
                    rawIout, R8ExecutionMode::SafeHardwareWrite);
                hintOut.pmbusPoutW = r8DecodeLinear11(
                    rawPout, R8ExecutionMode::SafeHardwareWrite);
            }
        }
    }
    const int relRc = guard.release();
    if (resumeErr == 0 && relRc != 0) resumeErr = relRc;
    if (resumeErrorOut) *resumeErrorOut = resumeErr;
    return hintOut.active;
}

std::uint16_t resolveComboTypeIdForProbe(std::uint16_t typeId, std::uint8_t vrmCode) {
    if (typeId == R8VrmFactory::TypeVrm2902 || (typeId == 0u && vrmCode == 0x16u)) {
        return R8VrmFactory::TypeVrm2901;
    }
    if (typeId == 0u && vrmCode == 0x0fu) {
        return R8VrmFactory::TypeVrm152c;
    }
    if (typeId == 0u && vrmCode == 0x10u) {
        return R8VrmFactory::TypeVrm1528;
    }
    if (typeId == 0u && vrmCode != 0u) {
        return R8VrmFactory::TypeVrm2308;
    }
    return typeId;
}

std::uint16_t resolveAsusVrmFallbackType(int vrmCode) {
    if (vrmCode == 0x904) return R8VrmFactory::TypeVrm2308;
    if (vrmCode == 0x0e || vrmCode == static_cast<int>(R8VrmFactory::TypeVrm2206)) {
        return R8VrmFactory::TypeVrm2206;
    }
    if (vrmCode == 0x0f || vrmCode == static_cast<int>(R8VrmFactory::TypeVrm152c)) {
        return R8VrmFactory::TypeVrm152c;
    }
    if (vrmCode == 0x10 || vrmCode == static_cast<int>(R8VrmFactory::TypeVrm1528)) {
        return R8VrmFactory::TypeVrm1528;
    }
    if (vrmCode == 0x17 || vrmCode == static_cast<int>(R8VrmFactory::TypeVrm3701Ec)) {
        return R8VrmFactory::TypeVrm3701Ec;
    }
    if (vrmCode == 0x18 || vrmCode == static_cast<int>(R8VrmFactory::TypeVrm2825)) {
        return R8VrmFactory::TypeVrm2825;
    }
    return R8VrmFactory::TypeVrm1356;
}

// Selects the AM5 FCH-SMB transport for optional VDDIO 0x60 without ever
// touching Intel PCH SMBus (0xefa0). Prefers Linux /dev/i2c-N (SMBus PIIX4)
// to avoid kernel i2c-piix4 port races, falls back to R8AmdFchSmbTransport,
// and returns nullptr on miss or BusError so primary VCore/VSOC never aborts.
R8SmbusI2cTransport *resolveAm5FchSmb(R9LiveTransportBundle &bundle) {
    if (bundle.i2cDev) {
        const R8BusProbeStatus st = bundle.i2cDev->probeAddress(0x60u);
        if (st == R8BusProbeStatus::Hit) {
            return bundle.i2cDev.get();
        }
        if (st == R8BusProbeStatus::Miss) {
            return nullptr;
        }
    }
    if (ensureAmdFchSmb(bundle) && bundle.amdFchSmb) {
        const R8BusProbeStatus st = bundle.amdFchSmb->probeAddress(0x60u);
        if (st == R8BusProbeStatus::Hit) {
            return bundle.amdFchSmb.get();
        }
    }
    return nullptr;
}

// Bridges the s02a::VrmReg virtual register contract onto live R8VrmController
// implementations created by R8VrmFactory over R9LiveTransportBundle (1:1 with
// cli/r9_d04_cmd.cpp D04LiveVrmAdapter: proper VID/LINEAR11 scaling, EC
// arbitration guard, and Vrm1356 0xcd/0xce MFR block bridge).
class D04LiveVrmAdapter final : public R8VrmController {
public:
    D04LiveVrmAdapter(std::unique_ptr<R8VrmController> inner,
                      R8EcTransport *ec,
                      R8SmbusI2cTransport *bus,
                      R8EcSmbusTransport *ecSmbus,
                      bool usesEcArb)
        : inner_(std::move(inner)),
          ec_(ec),
          bus_(bus),
          ecSmbus_(ecSmbus),
          usesEcArb_(usesEcArb),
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
        if (fam == R8VrmFamily::Vrm3701 ||
            fam == R8VrmFamily::Vrm2825 ||
            fam == R8VrmFamily::Vrm2901) {
            return (pageOrLoop <= 3u) ? 0 : -EINVAL;
        }
        if (fam == R8VrmFamily::Vrm1356) {
            int resumeErr = 0;
            R8EcArbitrationGuard guard(usesEcArb_ ? ec_ : nullptr, &resumeErr);
            if (guard.acquireError() != 0) return guard.acquireError();
            const int rc = inner_->setLoopOrPage(pageOrLoop);
            const int relRc = guard.release();
            if (resumeErr == 0 && relRc != 0) resumeErr = relRc;
            return (rc != 0) ? rc : resumeErr;
        }
        return inner_->setLoopOrPage(pageOrLoop);
    }

    R8VrmTransferResult readWord(std::uint16_t reg) override {
        R8VrmTransferResult res;
        if (!inner_) { res.error = -ENODEV; return res; }
        const R8VrmFamily fam = inner_->family();
        const unsigned rail = static_cast<unsigned>(loop_) + 1u;

        if (fam == R8VrmFamily::Vrm3701) {
            auto *v = static_cast<R8Vrm3701 *>(inner_.get());
            switch (reg) {
            case VrmReg::kTelemetryVout: return v->getVout(rail);
            case VrmReg::kTelemetryIout: return v->getIout(rail);
            case VrmReg::kTelemetryPout: return v->getPout(rail);
            case VrmReg::kTelemetryTemp: return v->getTemp(rail);
            case VrmReg::kTelemetryVin:  return v->getVin(rail);
            case VrmReg::kTelemetryIin:  return v->getIin(rail);
            case VrmReg::kTelemetryPin:  return v->getPin(rail);
            case VrmReg::kTargetVcore: {
                res = v->readVcore(rail);
                if (res.error == 0) {
                    res.rawValue = static_cast<std::uint32_t>(
                        res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                }
                return res;
            }
            case VrmReg::kVOffset: return v->readOffset(rail);
            case VrmReg::kLoadline: {
                res = v->readLoadline(rail);
                if (res.error == 0) {
                    res.rawValue = static_cast<std::uint32_t>(
                        res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                }
                return res;
            }
            case VrmReg::kOcpLimit: {
                res = v->readOcp(rail);
                if (res.error == 0) {
                    res.rawValue = static_cast<std::uint32_t>(
                        res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                }
                return res;
            }
            default:
                break;
            }
        } else if (fam == R8VrmFamily::Vrm2825) {
            auto *v = static_cast<R8Vrm2825 *>(inner_.get());
            switch (reg) {
            case VrmReg::kTelemetryVout: return v->getVout(rail);
            case VrmReg::kTelemetryIout: return v->getIout(rail);
            case VrmReg::kTelemetryPout: return v->getPout(rail);
            case VrmReg::kTelemetryTemp: return v->getTemp(rail);
            case VrmReg::kTelemetryVin:  return v->getVin(rail);
            case VrmReg::kTelemetryIin:  return v->getIin(rail);
            case VrmReg::kTelemetryPin:  return v->getPin(rail);
            case VrmReg::kTargetVcore: {
                res = v->readVcore(rail);
                if (res.error == 0) {
                    res.rawValue = static_cast<std::uint32_t>(
                        res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                }
                return res;
            }
            case VrmReg::kVOffset: return v->readOffset(rail);
            case VrmReg::kLoadline: {
                res = v->readLoadline(rail);
                if (res.error == 0) {
                    res.rawValue = static_cast<std::uint32_t>(
                        res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                }
                return res;
            }
            case VrmReg::kOcpLimit: {
                res = v->readOcp(rail);
                if (res.error == 0) {
                    res.rawValue = static_cast<std::uint32_t>(
                        res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                }
                return res;
            }
            case VrmReg::kVMin: {
                res = v->readVmin();
                if (res.error == 0) {
                    res.rawValue = static_cast<std::uint32_t>(
                        res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                }
                return res;
            }
            case VrmReg::kVMax: {
                res = v->readVmax();
                if (res.error == 0) {
                    res.rawValue = static_cast<std::uint32_t>(
                        res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                }
                return res;
            }
            default:
                break;
            }
        } else if (fam == R8VrmFamily::Vrm2901) {
            auto *v = static_cast<R8Vrm2901 *>(inner_.get());
            if (reg == VrmReg::kTargetVcore) {
                res = v->readVcore(rail);
                if (res.error == 0) {
                    res.rawValue = static_cast<std::uint32_t>(
                        res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                }
                return res;
            }
        } else if (fam == R8VrmFamily::Vrm2206) {
            auto *v = static_cast<R8Vrm2206 *>(inner_.get());
            if (reg == VrmReg::kTargetVcore && rail >= 1u && rail <= 2u) {
                res = v->readVcore(rail);
                if (res.error == 0) {
                    res.rawValue = static_cast<std::uint32_t>(
                        res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                }
                return res;
            }
            if (reg == VrmReg::kOcpLimit && rail >= 1u && rail <= 2u) {
                res = v->readOcp(rail);
                if (res.error == 0) {
                    res.rawValue = static_cast<std::uint32_t>(
                        res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                }
                return res;
            }
            // Delegate PMBus telemetry & raw words directly to R8Vrm2206 (it
            // already performs EC arbitration and exact PMBus scaling).
            return inner_->readWord(reg);
        } else if (fam == R8VrmFamily::Vrm152c || fam == R8VrmFamily::Vrm1528) {
            auto *v = static_cast<R8Vrm152c *>(inner_.get());
            if (rail >= 1u && rail <= 2u) {
                switch (reg) {
                case VrmReg::kTargetVcore: {
                    res = v->readVcore(rail);
                    if (res.error == 0) {
                        res.rawValue = static_cast<std::uint32_t>(
                            res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                    }
                    return res;
                }
                case VrmReg::kVOffset: return v->readOffset(rail);
                case VrmReg::kLoadline: {
                    res = v->readLoadline(rail);
                    if (res.error == 0) {
                        res.rawValue = static_cast<std::uint32_t>(
                            res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                    }
                    return res;
                }
                case VrmReg::kOcpLimit: {
                    res = v->readOcp(rail);
                    if (res.error == 0) {
                        res.rawValue = static_cast<std::uint32_t>(
                            res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                    }
                    return res;
                }
                case VrmReg::kVMin: {
                    res = v->readVmin(rail);
                    if (res.error == 0) {
                        res.rawValue = static_cast<std::uint32_t>(
                            res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                    }
                    return res;
                }
                case VrmReg::kVMax: {
                    res = v->readVmax(rail);
                    if (res.error == 0) {
                        res.rawValue = static_cast<std::uint32_t>(
                            res.scaledValue > 0.0 ? std::floor(res.scaledValue + 0.5) : 0.0);
                    }
                    return res;
                }
                default:
                    break;
                }
            }
            return inner_->readWord(reg);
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
        if (res.error == 0 && res.scaledValue == 0.0) {
            res.scaledValue = static_cast<double>(res.rawValue);
        }
        return res;
    }

    R8VrmTransferResult writeWord(std::uint16_t reg, std::uint16_t value) override {
        R8VrmTransferResult res;
        if (!inner_) { res.error = -ENODEV; return res; }
        const R8VrmFamily fam = inner_->family();
        const unsigned rail = static_cast<unsigned>(loop_) + 1u;

        if (fam == R8VrmFamily::Vrm3701) {
            auto *v = static_cast<R8Vrm3701 *>(inner_.get());
            switch (reg) {
            case VrmReg::kTargetVcore: return v->writeVcore(rail, static_cast<int>(value));
            case VrmReg::kVOffset:     return v->writeOffset(rail, static_cast<int>(static_cast<std::int16_t>(value)));
            case VrmReg::kLoadline:    return v->writeLoadline(rail, static_cast<int>(value));
            case VrmReg::kOcpLimit:    return v->writeOcp(rail, static_cast<double>(value));
            default: break;
            }
        } else if (fam == R8VrmFamily::Vrm2825) {
            auto *v = static_cast<R8Vrm2825 *>(inner_.get());
            switch (reg) {
            case VrmReg::kTargetVcore: return v->writeVcore(rail, static_cast<int>(value));
            case VrmReg::kVOffset:     return v->writeOffset(rail, static_cast<int>(static_cast<std::int16_t>(value)));
            case VrmReg::kLoadline:    return v->writeLoadline(rail, static_cast<int>(value));
            case VrmReg::kOcpLimit:    return v->writeOcp(rail, static_cast<double>(value));
            case VrmReg::kVMin:        return v->writeVmin(static_cast<int>(value));
            case VrmReg::kVMax:        return v->writeVmax(static_cast<int>(value));
            default: break;
            }
        } else if (fam == R8VrmFamily::Vrm2901) {
            auto *v = static_cast<R8Vrm2901 *>(inner_.get());
            if (reg == VrmReg::kTargetVcore) {
                return v->writeVcore(rail, static_cast<int>(value));
            }
        } else if (fam == R8VrmFamily::Vrm2206) {
            return inner_->writeWord(reg, value);
        } else if (fam == R8VrmFamily::Vrm152c || fam == R8VrmFamily::Vrm1528) {
            auto *v = static_cast<R8Vrm152c *>(inner_.get());
            if (rail >= 1u && rail <= 2u) {
                switch (reg) {
                case VrmReg::kTargetVcore: return v->writeVcore(rail, static_cast<int>(value));
                case VrmReg::kVOffset:     return v->writeOffset(rail, static_cast<int>(static_cast<std::int16_t>(value)));
                case VrmReg::kLoadline:    return v->writeLoadline(rail, static_cast<int>(value));
                case VrmReg::kOcpLimit:    return v->writeOcp(rail, static_cast<double>(value));
                case VrmReg::kVMin:        return v->writeVmin(rail, static_cast<int>(value));
                case VrmReg::kVMax:        return v->writeVmax(rail, static_cast<int>(value));
                default: break;
                }
            }
            return inner_->writeWord(reg, value);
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
        if (reg > 0xffu && bus_ && inner_->family() == R8VrmFamily::Vrm1356) {
            R8EcArbitrationGuard guard(usesEcArb_ ? ec_ : nullptr, &res.resumeError);
            if (guard.acquireError() != 0) {
                res.error = guard.acquireError();
                return res;
            }
            const std::uint8_t addr = inner_->address();
            int rc = bus_->writeWord(addr, 0xcdu, reg);
            std::uint8_t buf[4] = {0u, 0u, 0u, 0u};
            if (rc == 0) {
                const std::uint8_t cmdCe = 0xceu;
                rc = ecSmbus_ ? ecSmbus_->readSmbusBlock(addr, cmdCe, buf, 4u)
                              : bus_->readBlock(addr, &cmdCe, 1u, buf, 4u);
            }
            const int relRc = guard.release();
            if (res.resumeError == 0 && relRc != 0) res.resumeError = relRc;
            res.error = (rc != 0) ? rc : res.resumeError;
            if (res.error == 0) {
                res.rawValue = static_cast<std::uint32_t>(buf[0]) |
                               (static_cast<std::uint32_t>(buf[1]) << 8) |
                               (static_cast<std::uint32_t>(buf[2]) << 16) |
                               (static_cast<std::uint32_t>(buf[3]) << 24);
                res.scaledValue = static_cast<double>(res.rawValue);
            }
            return res;
        }
        return inner_->readDword(reg);
    }

    R8VrmTransferResult writeDword(std::uint16_t reg, std::uint32_t value) override {
        R8VrmTransferResult res;
        if (!inner_) { res.error = -ENODEV; return res; }
        if (reg > 0xffu && bus_ && inner_->family() == R8VrmFamily::Vrm1356) {
            R8EcArbitrationGuard guard(usesEcArb_ ? ec_ : nullptr, &res.resumeError);
            if (guard.acquireError() != 0) {
                res.error = guard.acquireError();
                return res;
            }
            res.writeAttempted = true;
            const std::uint8_t addr = inner_->address();
            const std::uint8_t buf[4] = {
                static_cast<std::uint8_t>(value & 0xffu),
                static_cast<std::uint8_t>((value >> 8) & 0xffu),
                static_cast<std::uint8_t>((value >> 16) & 0xffu),
                static_cast<std::uint8_t>((value >> 24) & 0xffu)
            };
            int rc = bus_->writeWord(addr, 0xcdu, reg);
            if (rc == 0) {
                const std::uint8_t cmdCe = 0xceu;
                rc = ecSmbus_ ? ecSmbus_->writeSmbusBlock(addr, cmdCe, buf, 4u)
                              : bus_->writeBlock(addr, &cmdCe, 1u, buf, 4u);
            }
            const int relRc = guard.release();
            if (res.resumeError == 0 && relRc != 0) res.resumeError = relRc;
            res.error = (rc != 0) ? rc : res.resumeError;
            if (res.error == 0) {
                res.rawValue = value;
                res.scaledValue = static_cast<double>(value);
            }
            return res;
        }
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
    std::unique_ptr<R8VrmController> inner_;
    R8EcTransport *ec_;
    R8SmbusI2cTransport *bus_;
    R8EcSmbusTransport *ecSmbus_;
    bool usesEcArb_;
    std::uint8_t loop_;
};

std::shared_ptr<R8VrmController> createLiveVrmBridge(
    const R9LiveTransportBundle &bundle,
    std::uint16_t typeId,
    std::uint8_t vrmCode,
    bool preferVrmCode,
    bool hasAddrOverride,
    std::uint8_t addrOverride,
    bool isStrixHalo,
    bool useMbSmb,
    R8ExecutionMode execMode = R8ExecutionMode::SafeHardwareWrite) {
    const R8VrmFactoryDeps deps =
        bundle.makeVrmFactoryDeps(isStrixHalo, execMode);

    std::unique_ptr<R8VrmController> raw;
    R8SmbusI2cTransport *activeBus = bundle.ecSmbus.get();
    R8EcSmbusTransport *activeEcSmb = bundle.ecSmbusConcrete.get();
    bool usesEcArb = true;

    if (useMbSmb && bundle.mbSmb) {
        const std::uint8_t addr = hasAddrOverride ? addrOverride : 0x40u;
        if (typeId == R8VrmFactory::TypeVrm3701Ec ||
            typeId == R8VrmFactory::TypeVrm3701NvlI2c ||
            vrmCode == 0x17u) {
            raw.reset(new R8Vrm3701(
                R8Vrm2308BusMode::MbSmb, bundle.mbSmb.get(), nullptr, addr,
                execMode));
        } else {
            raw.reset(new R8Vrm2308(
                R8Vrm2308BusMode::MbSmb, bundle.mbSmb.get(), nullptr, addr,
                execMode));
        }
        activeBus = bundle.mbSmb.get();
        activeEcSmb = nullptr;
        usesEcArb = false;
    } else {
        if (preferVrmCode && vrmCode != 0u) {
            raw = R8VrmFactory::createByVrmCode(vrmCode, deps);
        }
        if (!raw && typeId != 0u) {
            raw = R8VrmFactory::createByTypeId(typeId, deps);
        }
        if (!raw && vrmCode != 0u) {
            raw = R8VrmFactory::createByVrmCode(vrmCode, deps);
        }
        if (!raw && (typeId != 0u || vrmCode != 0u)) {
            raw = R8VrmFactory::createByTypeId(R8VrmFactory::TypeVrm2308, deps);
        }
        if (typeId == R8VrmFactory::TypeVrm3701NvlI2c && raw && raw->family() == R8VrmFamily::Vrm3701) {
            activeBus = bundle.nvlI2c.get();
            activeEcSmb = nullptr;
            usesEcArb = false;
        }
        if (raw && hasAddrOverride) {
            switch (raw->family()) {
            case R8VrmFamily::Vrm2308:
            case R8VrmFamily::Vrm3701:
                static_cast<R8Vrm2308 *>(raw.get())->setAddress(addrOverride);
                break;
            case R8VrmFamily::Vrm2825:
                static_cast<R8Vrm2825 *>(raw.get())->setAddress(addrOverride);
                break;
            case R8VrmFamily::Vrm2901:
                static_cast<R8Vrm2901 *>(raw.get())->setAddress(addrOverride);
                break;
            case R8VrmFamily::Vrm1356:
                static_cast<R8Vrm1356Svid *>(raw.get())->setAddress(addrOverride);
                break;
            case R8VrmFamily::Vrm152c:
            case R8VrmFamily::Vrm1528:
                static_cast<R8Vrm152c *>(raw.get())->setAddress(addrOverride);
                break;
            case R8VrmFamily::Vrm2206:
                static_cast<R8Vrm2206 *>(raw.get())->setAddress(addrOverride);
                break;
            default:
                break;
            }
        }
    }

    if (!raw) return std::shared_ptr<R8VrmController>();
    return std::shared_ptr<R8VrmController>(
        new D04LiveVrmAdapter(std::move(raw), bundle.ec.get(), activeBus, activeEcSmb, usesEcArb));
}

std::shared_ptr<R8VrmController> createLiveVrmOnAmdFchSmb(
    R8SmbusI2cTransport *fchSmb,
    std::uint8_t addr,
    R8ExecutionMode execMode = R8ExecutionMode::SafeHardwareWrite) {
    if (!fchSmb) return std::shared_ptr<R8VrmController>();
    std::unique_ptr<R8VrmController> raw(new R8Vrm2308(
        R8Vrm2308BusMode::MmioAmd, fchSmb, nullptr, addr,
        execMode));
    return std::shared_ptr<R8VrmController>(
        new D04LiveVrmAdapter(std::move(raw), nullptr, fchSmb, nullptr, false));
}

} // namespace

// ============================================================================
// 1. R9D04VrmMonitorPanel Implementation
// ============================================================================

R9D04VrmMonitorPanel::R9D04VrmMonitorPanel(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      suppressDialogs_(ctx.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")),
      overrideVrms_(),
      lastSamples_(),
      history_(),
      sampleCounter_(0),
      statusBanner_(nullptr),
      modeCombo_(nullptr),
      execModeCombo_(nullptr),
      vrmCodeSpin_(nullptr),
      adlEcramCheck_(nullptr),
      probeStrixHaloCheck_(nullptr),
      probeMoboEdit_(nullptr),
      vrmTypeCombo_(nullptr),
      freeChannelCountSpin_(nullptr),
      free4LoopCheck_(nullptr),
      ecramRailsEdit_(nullptr),
      plotMetricCombo_(nullptr),
      pollIntervalSpin_(nullptr),
      probeBtn_(nullptr),
      pollOnceBtn_(nullptr),
      pollToggleBtn_(nullptr),
      clearHistoryBtn_(nullptr),
      loadCaptureBtn_(nullptr),
      exportJsonBtn_(nullptr),
      exportCsvBtn_(nullptr),
      resultsTable_(nullptr),
      trendPlot_(nullptr),
      pollTimer_(nullptr) {
    setObjectName(QStringLiteral("r9D04VrmMonitorPanel"));
    setWindowTitle(QStringLiteral("Raw VRM Telemetry Monitor (Read-Only)"));

    auto *root = new QVBoxLayout(this);

    statusBanner_ = r9MakeStatusBanner(
        this,
        QStringLiteral("vrmMonitorStatusBanner"),
        QStringLiteral("Read-Only VRM Telemetry Monitor ready (polling OFF; zero hardware I/O on open)."));
    r9SetStatusBanner(statusBanner_, statusBanner_->text(), false);
    root->addWidget(statusBanner_);

    // Top control row: mode selector + read-only badge + action buttons
    auto *ctrlBox = new QGroupBox(QStringLiteral("Monitor Mode & Controls (Read-Only)"), this);
    auto *ctrlGrid = new QGridLayout(ctrlBox);

    modeCombo_ = new QComboBox(ctrlBox);
    modeCombo_->setObjectName(QStringLiteral("vrmModeCombo"));
    modeCombo_->addItem(QStringLiteral("vrmread (Single VRM / ADL EC-RAM)"), static_cast<int>(ModeVrmRead));
    modeCombo_->addItem(QStringLiteral("vrmread-am5 (AM5 4-Rail)"), static_cast<int>(ModeVrmReadAm5));
    modeCombo_->addItem(QStringLiteral("vrmread-free (Multi-Channel Free)"), static_cast<int>(ModeVrmReadFree));
    modeCombo_->addItem(QStringLiteral("vrmread-ecram (EC-RAM N-Rail)"), static_cast<int>(ModeVrmReadEcram));
    modeCombo_->addItem(QStringLiteral("vrmzenith (Zenith Core + SOC@0x44)"), static_cast<int>(ModeVrmZenith));

    vrmCodeSpin_ = new QSpinBox(ctrlBox);
    vrmCodeSpin_->setObjectName(QStringLiteral("vrmCodeSpin"));
    vrmCodeSpin_->setRange(0, 255);
    vrmCodeSpin_->setValue(0x17);

    adlEcramCheck_ = new QCheckBox(QStringLiteral("ADL EC-RAM (code 3/7)"), ctrlBox);
    adlEcramCheck_->setObjectName(QStringLiteral("vrmAdlEcramCheck"));
    adlEcramCheck_->setChecked(false);

    probeStrixHaloCheck_ = new QCheckBox(QStringLiteral("Strix Halo Probe"), ctrlBox);
    probeStrixHaloCheck_->setObjectName(QStringLiteral("vrmProbeStrixHaloCheck"));
    probeStrixHaloCheck_->setChecked(false);

    probeMoboEdit_ = new QLineEdit(QStringLiteral("Pro WS"), ctrlBox);
    probeMoboEdit_->setObjectName(QStringLiteral("vrmProbeMoboEdit"));
    probeMoboEdit_->setPlaceholderText(QStringLiteral("Motherboard product (e.g. Pro WS)"));

    vrmTypeCombo_ = new QComboBox(ctrlBox);
    vrmTypeCombo_->setObjectName(QStringLiteral("vrmTypeCombo"));
    vrmTypeCombo_->addItem(QStringLiteral("Vrm3701 EC (0x0E76)"), static_cast<int>(R8VrmFactory::TypeVrm3701Ec));
    vrmTypeCombo_->addItem(QStringLiteral("Vrm3701 NVL-I2C (0x0E75)"), static_cast<int>(R8VrmFactory::TypeVrm3701NvlI2c));
    vrmTypeCombo_->addItem(QStringLiteral("Vrm1356 (0x054C)"), static_cast<int>(R8VrmFactory::TypeVrm1356));
    vrmTypeCombo_->addItem(QStringLiteral("Vrm2825 (0x0B09)"), static_cast<int>(R8VrmFactory::TypeVrm2825));
    vrmTypeCombo_->addItem(QStringLiteral("Vrm2901 (0x0B55)"), static_cast<int>(R8VrmFactory::TypeVrm2901));
    vrmTypeCombo_->addItem(QStringLiteral("Vrm2308 (0x0904)"), static_cast<int>(R8VrmFactory::TypeVrm2308));
    vrmTypeCombo_->addItem(QStringLiteral("Vrm2206 / ASP2206 (0x089E)"), static_cast<int>(R8VrmFactory::TypeVrm2206));
    vrmTypeCombo_->addItem(QStringLiteral("Vrm152c / XDPE152C4 (0x05F0)"), static_cast<int>(R8VrmFactory::TypeVrm152c));
    vrmTypeCombo_->addItem(QStringLiteral("Vrm1528 / XDPE15284 (0x05F8)"), static_cast<int>(R8VrmFactory::TypeVrm1528));

    freeChannelCountSpin_ = new QSpinBox(ctrlBox);
    freeChannelCountSpin_->setObjectName(QStringLiteral("vrmFreeChannelCountSpin"));
    freeChannelCountSpin_->setRange(1, 4);
    freeChannelCountSpin_->setValue(2);

    free4LoopCheck_ = new QCheckBox(QStringLiteral("4-Loop Mode"), ctrlBox);
    free4LoopCheck_->setObjectName(QStringLiteral("vrmFree4LoopCheck"));
    free4LoopCheck_->setChecked(false);

    ecramRailsEdit_ = new QLineEdit(QStringLiteral("0,1,2,3"), ctrlBox);
    ecramRailsEdit_->setObjectName(QStringLiteral("vrmEcramRailsEdit"));
    ecramRailsEdit_->setPlaceholderText(QStringLiteral("e.g. 0,1,2,3"));

    plotMetricCombo_ = new QComboBox(ctrlBox);
    plotMetricCombo_->setObjectName(QStringLiteral("vrmPlotMetricCombo"));
    plotMetricCombo_->addItem(QStringLiteral("Vout (mV)"), 0);
    plotMetricCombo_->addItem(QStringLiteral("Iout (A)"), 1);
    plotMetricCombo_->addItem(QStringLiteral("Pout (W)"), 2);
    plotMetricCombo_->addItem(QStringLiteral("Temp (C)"), 3);

    pollIntervalSpin_ = new QSpinBox(ctrlBox);
    pollIntervalSpin_->setObjectName(QStringLiteral("vrmPollIntervalSpin"));
    pollIntervalSpin_->setRange(100, 10000);
    pollIntervalSpin_->setSingleStep(100);
    pollIntervalSpin_->setSuffix(QStringLiteral(" ms"));
    pollIntervalSpin_->setValue(static_cast<int>(VrmReadView::kPollIntervalMs));

    execModeCombo_ = new QComboBox(ctrlBox);
    execModeCombo_->setObjectName(QStringLiteral("vrmExecModeCombo"));
    execModeCombo_->addItem(QStringLiteral("Safe Hardware Write (default)"),
                            static_cast<int>(R8ExecutionMode::SafeHardwareWrite));
    execModeCombo_->addItem(QStringLiteral("Faithful ELF Replay (raw quirks)"),
                            static_cast<int>(R8ExecutionMode::FaithfulElfReplay));

    ctrlGrid->addWidget(new QLabel(QStringLiteral("Mode:"), ctrlBox), 0, 0);
    ctrlGrid->addWidget(modeCombo_, 0, 1, 1, 2);
    ctrlGrid->addWidget(new QLabel(QStringLiteral("checkVrm Code:"), ctrlBox), 0, 3);
    ctrlGrid->addWidget(vrmCodeSpin_, 0, 4);
    ctrlGrid->addWidget(adlEcramCheck_, 0, 5);

    ctrlGrid->addWidget(new QLabel(QStringLiteral("VRM Controller:"), ctrlBox), 1, 0);
    ctrlGrid->addWidget(vrmTypeCombo_, 1, 1);
    ctrlGrid->addWidget(new QLabel(QStringLiteral("Free Channels:"), ctrlBox), 1, 2);
    ctrlGrid->addWidget(freeChannelCountSpin_, 1, 3);
    ctrlGrid->addWidget(free4LoopCheck_, 1, 4);

    ctrlGrid->addWidget(new QLabel(QStringLiteral("EC-RAM Rails:"), ctrlBox), 2, 0);
    ctrlGrid->addWidget(ecramRailsEdit_, 2, 1);
    ctrlGrid->addWidget(new QLabel(QStringLiteral("Plot Metric:"), ctrlBox), 2, 2);
    ctrlGrid->addWidget(plotMetricCombo_, 2, 3);
    ctrlGrid->addWidget(new QLabel(QStringLiteral("Poll Interval:"), ctrlBox), 2, 4);
    ctrlGrid->addWidget(pollIntervalSpin_, 2, 5);

    ctrlGrid->addWidget(probeStrixHaloCheck_, 3, 0, 1, 2);
    ctrlGrid->addWidget(new QLabel(QStringLiteral("Probe Mobo:"), ctrlBox), 3, 2);
    ctrlGrid->addWidget(probeMoboEdit_, 3, 3, 1, 3);

    ctrlGrid->addWidget(new QLabel(QStringLiteral("Exec Mode:"), ctrlBox), 4, 0);
    ctrlGrid->addWidget(execModeCombo_, 4, 1, 1, 2);

    auto *btnRow = new QHBoxLayout();
    probeBtn_ = new QPushButton(QStringLiteral("Probe VRM"), ctrlBox);
    probeBtn_->setObjectName(QStringLiteral("vrmProbeBtn"));
    pollOnceBtn_ = new QPushButton(QStringLiteral("Poll Once"), ctrlBox);
    pollOnceBtn_->setObjectName(QStringLiteral("vrmPollOnceBtn"));
    pollToggleBtn_ = new QPushButton(QStringLiteral("Start Polling"), ctrlBox);
    pollToggleBtn_->setObjectName(QStringLiteral("vrmPollToggleBtn"));
    clearHistoryBtn_ = new QPushButton(QStringLiteral("Clear Trend"), ctrlBox);
    clearHistoryBtn_->setObjectName(QStringLiteral("vrmClearHistoryBtn"));
    loadCaptureBtn_ = new QPushButton(QStringLiteral("Load Offline Capture"), ctrlBox);
    loadCaptureBtn_->setObjectName(QStringLiteral("vrmLoadCaptureBtn"));
    exportJsonBtn_ = new QPushButton(QStringLiteral("Export JSON"), ctrlBox);
    exportJsonBtn_->setObjectName(QStringLiteral("vrmExportJsonBtn"));
    exportCsvBtn_ = new QPushButton(QStringLiteral("Export CSV"), ctrlBox);
    exportCsvBtn_->setObjectName(QStringLiteral("vrmExportCsvBtn"));

    btnRow->addWidget(probeBtn_);
    btnRow->addWidget(pollOnceBtn_);
    btnRow->addWidget(pollToggleBtn_);
    btnRow->addWidget(clearHistoryBtn_);
    btnRow->addStretch();
    btnRow->addWidget(loadCaptureBtn_);
    btnRow->addWidget(exportJsonBtn_);
    btnRow->addWidget(exportCsvBtn_);
    ctrlGrid->addLayout(btnRow, 5, 0, 1, 6);

    root->addWidget(ctrlBox);

    // Results Table
    resultsTable_ = new QTableWidget(0, 9, this);
    resultsTable_->setObjectName(QStringLiteral("vrmResultsTable"));
    QStringList headers;
    headers << QStringLiteral("Channel")
            << QStringLiteral("Vout")
            << QStringLiteral("Iout")
            << QStringLiteral("Pout")
            << QStringLiteral("Temp")
            << QStringLiteral("Vin")
            << QStringLiteral("Iin")
            << QStringLiteral("Pin")
            << QStringLiteral("Mode");
    resultsTable_->setHorizontalHeaderLabels(headers);
    resultsTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    resultsTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    resultsTable_->horizontalHeader()->setStretchLastSection(true);
    resultsTable_->setMinimumHeight(140);
    root->addWidget(resultsTable_);

    // Trend Plot (pure QPainter R9SimpleCurveWidget)
    trendPlot_ = new R9SimpleCurveWidget(this);
    trendPlot_->setObjectName(QStringLiteral("vrmTrendPlot"));
    trendPlot_->setTitle(QStringLiteral("VRM Telemetry Trend"));
    trendPlot_->setAxisLabels(QStringLiteral("Sample #"), QStringLiteral("Vout (mV)"));
    root->addWidget(trendPlot_, 1);

    // Optional user-started timer (STRICTLY OFF by default!)
    pollTimer_ = new QTimer(this);
    pollTimer_->setObjectName(QStringLiteral("vrmPollTimer"));
    pollTimer_->setInterval(pollIntervalSpin_->value());

    // Auto-probe state (dynamic QObject properties; zero hardware I/O in ctor).
    setProperty("vrmUserSelectedOrProbed", false);
    setProperty("vrmAutoProbedMode", -1);
    setProperty("vrmFreeUserCountOverridden", false);
    setProperty("vrmW790Has1528", false);
    setProperty("vrmEcramAsp2206Probed", false);
    setProperty("vrmEcramAsp2206Present", false);
    setProperty("vrmEcramW790Probed", false);
    setProperty("vrmEcramW790Present", false);

    connect(modeCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &R9D04VrmMonitorPanel::onModeChanged);
    connect(vrmCodeSpin_, QOverload<int>::of(&QSpinBox::valueChanged),
            this, [this](int) {
        setProperty("vrmUserSelectedOrProbed", true);
    });
    connect(vrmTypeCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int) {
        setProperty("vrmUserSelectedOrProbed", true);
    });
    connect(freeChannelCountSpin_, QOverload<int>::of(&QSpinBox::valueChanged),
            this, [this](int) {
        setProperty("vrmFreeUserCountOverridden", true);
    });
    connect(probeStrixHaloCheck_, &QCheckBox::toggled, this, [this](bool) {
        if (!property("vrmUserSelectedOrProbed").toBool()) {
            setProperty("vrmAutoProbedMode", -1);
        }
    });
    connect(adlEcramCheck_, &QCheckBox::toggled, this, [this](bool checked) {
        if (checked && vrmCodeSpin_->value() != 3 && vrmCodeSpin_->value() != 7) {
            vrmCodeSpin_->setValue(3);
        }
    });
    connect(plotMetricCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &R9D04VrmMonitorPanel::onMetricPlotChanged);
    connect(probeBtn_, &QPushButton::clicked, this, &R9D04VrmMonitorPanel::probeVrmCode);
    connect(pollOnceBtn_, &QPushButton::clicked, this, &R9D04VrmMonitorPanel::pollOnce);
    connect(pollToggleBtn_, &QPushButton::clicked, this, &R9D04VrmMonitorPanel::onPollToggleClicked);
    connect(clearHistoryBtn_, &QPushButton::clicked, this, &R9D04VrmMonitorPanel::clearHistory);
    connect(loadCaptureBtn_, &QPushButton::clicked, this, &R9D04VrmMonitorPanel::onLoadCaptureClicked);
    connect(exportJsonBtn_, &QPushButton::clicked, this, &R9D04VrmMonitorPanel::onExportJsonClicked);
    connect(exportCsvBtn_, &QPushButton::clicked, this, &R9D04VrmMonitorPanel::onExportCsvClicked);
    connect(pollTimer_, &QTimer::timeout, this, &R9D04VrmMonitorPanel::onPollTick);

    updateModeControls();
}

R9D04VrmMonitorPanel::~R9D04VrmMonitorPanel() {
    stopPolling();
}

void R9D04VrmMonitorPanel::closeEvent(QCloseEvent *event) {
    stopPolling();
    QWidget::closeEvent(event);
}

void R9D04VrmMonitorPanel::setVrmControllerOverrides(
    const std::shared_ptr<R8VrmController> &primary,
    const std::shared_ptr<R8VrmController> &secondary,
    const std::shared_ptr<R8VrmController> &tertiary,
    const std::shared_ptr<R8VrmController> &quaternary) {
    overrideVrms_[0] = primary;
    overrideVrms_[1] = secondary;
    overrideVrms_[2] = tertiary;
    overrideVrms_[3] = quaternary;
}

R9D04VrmMonitorPanel::Mode R9D04VrmMonitorPanel::currentMode() const {
    return static_cast<Mode>(modeCombo_->currentData().toInt());
}

void R9D04VrmMonitorPanel::setCurrentMode(Mode mode) {
    const int idx = modeCombo_->findData(static_cast<int>(mode));
    if (idx >= 0) {
        modeCombo_->setCurrentIndex(idx);
    }
}

bool R9D04VrmMonitorPanel::isPolling() const {
    return pollTimer_ && pollTimer_->isActive();
}

QString R9D04VrmMonitorPanel::statusText() const {
    return statusBanner_ ? statusBanner_->text() : QString();
}

S02aStatus R9D04VrmMonitorPanel::rejectWriteAttempt() const {
    return rejectReadOnlyVrmWrite(vrmMonitorModeName(currentMode()));
}

QString R9D04VrmMonitorPanel::exportedJsonText() const {
    return r9ExportTableToJson(resultsTable_);
}

QString R9D04VrmMonitorPanel::exportedCsvText() const {
    return r9ExportTableToCsv(resultsTable_);
}

R8ExecutionMode R9D04VrmMonitorPanel::selectedExecMode() const {
    if (!execModeCombo_) return R8ExecutionMode::SafeHardwareWrite;
    return static_cast<R8ExecutionMode>(execModeCombo_->currentData().toInt());
}

S02aExecMode R9D04VrmMonitorPanel::selectedS02aExecMode() const {
    return selectedExecMode() == R8ExecutionMode::FaithfulElfReplay
        ? S02aExecMode::FaithfulElfReplay
        : S02aExecMode::SafeHardwareWrite;
}

bool R9D04VrmMonitorPanel::requireIntelLiveHostForVrm3701(std::uint16_t typeId) {
    if (!isIntelOnlyVrmTypeId(typeId)) return true;
    std::string vendor;
    if (r9RequireIntelLiveHost(ctx_.transports, &vendor) != 0) {
        stopPolling();
        const QString v = vendor.empty() ? QStringLiteral("unknown")
                                         : QString::fromStdString(vendor);
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("Intel-only Vrm3701 (0x%1) refused on non-Intel host (%2, -ENODEV).")
                .arg(QString::number(static_cast<unsigned int>(typeId), 16))
                .arg(v),
            true);
        return false;
    }
    return true;
}

bool R9D04VrmMonitorPanel::requireAmdLiveHost(const QString &actionLabel) {
    std::string vendor;
    if (r9RequireAmdLiveHost(ctx_.transports, &vendor) != 0) {
        stopPolling();
        const QString v = vendor.empty() ? QStringLiteral("unknown")
                                         : QString::fromStdString(vendor);
        r9SetStatusBanner(
            statusBanner_,
            QStringLiteral("AMD-only %1 refused on non-AMD host (%2, -ENODEV).")
                .arg(actionLabel, v),
            true);
        return false;
    }
    return true;
}

std::shared_ptr<R8VrmController> R9D04VrmMonitorPanel::resolveController(
    int slotIndex,
    std::uint16_t fallbackTypeId,
    std::uint8_t fallbackVrmCode,
    bool hasAddrOverride,
    std::uint8_t addrOverride) const {
    if (slotIndex >= 0 && slotIndex < 4 && overrideVrms_[static_cast<std::size_t>(slotIndex)]) {
        return overrideVrms_[static_cast<std::size_t>(slotIndex)];
    }
    const bool isStrixHalo = probeStrixHaloCheck_ && probeStrixHaloCheck_->isChecked();
    return createLiveVrmBridge(ctx_.transports,
                               fallbackTypeId,
                               fallbackVrmCode,
                               false,
                               hasAddrOverride,
                               addrOverride,
                               isStrixHalo,
                               false,
                               selectedExecMode());
}

bool R9D04VrmMonitorPanel::probeVrmCode() {
    const Mode mode = currentMode();
    if (mode == ModeVrmReadAm5) {
        if (!requireAmdLiveHost(QStringLiteral("vrmread-am5 probe"))) return false;
    } else if (mode == ModeVrmZenith) {
        if (!requireAmdLiveHost(QStringLiteral("vrmzenith probe"))) return false;
    }
    const bool strixHalo = probeStrixHaloCheck_ && probeStrixHaloCheck_->isChecked();
    if (strixHalo) {
        if (!requireAmdLiveHost(QStringLiteral("Strix Halo probe"))) return false;
    }
    if (!ctx_.transports.ec || !ctx_.transports.ecSmbus) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Probe VRM failed: no live EC / EC-SMBus transport bound (-ENODEV)."),
                          true);
        return false;
    }
    R8VrmProbeContext probeCtx;
    const bool amdHost = isAmdPciHost(ctx_.transports.lowLevel.get());
    const bool isAm5Mode = (mode == ModeVrmReadAm5);
    probeCtx.isStrixHalo = strixHalo;
    probeCtx.isAmd = strixHalo || amdHost || isAm5Mode;
    probeCtx.isNvl = !probeCtx.isAmd;
    probeCtx.motherboardProduct = probeMoboEdit_ ? probeMoboEdit_->text().toStdString() : std::string();
    const R8VrmCheckResult chk = checkVrm(
        *ctx_.transports.ec,
        *ctx_.transports.ecSmbus,
        probeCtx,
        ctx_.transports.ecPort.get());
    if (chk.error != 0) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Probe VRM failed (err=%1, resumeErr=%2).")
                              .arg(chk.error)
                              .arg(chk.resumeError),
                          true);
        return false;
    }
    if (chk.vrmCode == 0u) {
        r9SetStatusBanner(statusBanner_,
                          strixHalo
                              ? QStringLiteral("Probe VRM (Strix Halo): no VRM responded on EC-SMBus 0x42 (miss).")
                              : (probeCtx.isAmd
                                     ? QStringLiteral("Probe VRM (AMD): no VRM responded on EC-SMBus (miss).")
                                     : QStringLiteral("Probe VRM (NVL): no VRM responded on EC-SMBus 0x40 (miss).")),
                          true);
        return false;
    }
    const bool prevCodeBlock = vrmCodeSpin_->blockSignals(true);
    vrmCodeSpin_->setValue(static_cast<int>(chk.vrmCode));
    vrmCodeSpin_->blockSignals(prevCodeBlock);
    const std::uint16_t comboTypeId = resolveComboTypeIdForProbe(chk.typeId, chk.vrmCode);
    const int typeIdx = vrmTypeCombo_->findData(static_cast<int>(comboTypeId));
    if (typeIdx >= 0) {
        const bool prevTypeBlock = vrmTypeCombo_->blockSignals(true);
        vrmTypeCombo_->setCurrentIndex(typeIdx);
        vrmTypeCombo_->blockSignals(prevTypeBlock);
    }
    setProperty("vrmUserSelectedOrProbed", true);
    setProperty("vrmAutoProbedMode", static_cast<int>(currentMode()));
    const QString platformTag = strixHalo
        ? QStringLiteral("Strix Halo")
        : (probeCtx.isAmd ? QStringLiteral("AMD") : QStringLiteral("NVL"));
    r9SetStatusBanner(statusBanner_,
                      QStringLiteral("Probe VRM (%1) hit: code=0x%2 typeId=0x%3 mfrId=0x%4.")
                          .arg(platformTag)
                          .arg(QString::number(static_cast<unsigned int>(chk.vrmCode), 16))
                          .arg(QString::number(static_cast<unsigned int>(chk.typeId), 16))
                          .arg(QString::number(static_cast<unsigned int>(chk.mfrId), 16)),
                      false);
    return true;
}

bool R9D04VrmMonitorPanel::pollOnce() {
    const Mode mode = currentMode();

    // Symmetric AMD-only live host guards BEFORE auto-probe or any EC/SMBus I/O.
    if (mode == ModeVrmReadAm5) {
        if (!requireAmdLiveHost(QStringLiteral("vrmread-am5"))) return false;
    } else if (mode == ModeVrmZenith) {
        if (!requireAmdLiveHost(QStringLiteral("vrmzenith"))) return false;
    } else if ((mode == ModeVrmRead || mode == ModeVrmReadFree) &&
               probeStrixHaloCheck_ && probeStrixHaloCheck_->isChecked()) {
        if (!requireAmdLiveHost(QStringLiteral("Strix Halo monitor"))) return false;
    }

    // Auto-probe live VRM on first poll when not yet probed or manually selected
    // (matches CLI vrmread / vrmread-am5 parity while keeping ctor zero-I/O).
    const bool needsVrmController =
        (mode == ModeVrmRead && !adlEcramCheck_->isChecked()) ||
        mode == ModeVrmReadAm5 ||
        mode == ModeVrmReadFree ||
        mode == ModeVrmZenith;
    if (needsVrmController &&
        !overrideVrms_[0] &&
        !property("vrmUserSelectedOrProbed").toBool() &&
        property("vrmAutoProbedMode").toInt() != static_cast<int>(mode) &&
        ctx_.transports.ec && ctx_.transports.ecSmbus) {
        R8VrmProbeContext probeCtx;
        const bool strixHalo = probeStrixHaloCheck_ && probeStrixHaloCheck_->isChecked();
        const bool amdHost = isAmdPciHost(ctx_.transports.lowLevel.get());
        const bool isAm5Mode = (mode == ModeVrmReadAm5);
        probeCtx.isStrixHalo = strixHalo;
        probeCtx.isAmd = strixHalo || amdHost || isAm5Mode;
        probeCtx.isNvl = !probeCtx.isAmd;
        probeCtx.motherboardProduct =
            probeMoboEdit_ ? probeMoboEdit_->text().toStdString() : std::string();
        const R8VrmCheckResult chk = checkVrm(
            *ctx_.transports.ec,
            *ctx_.transports.ecSmbus,
            probeCtx,
            ctx_.transports.ecPort.get());
        if (chk.error != 0) {
            setProperty("vrmAutoProbedMode", static_cast<int>(mode));
            r9SetStatusBanner(statusBanner_,
                              QStringLiteral("Auto-probe VRM failed (err=%1, resumeErr=%2).")
                                  .arg(chk.error)
                                  .arg(chk.resumeError),
                              true);
            return false;
        }
        if (chk.vrmCode != 0u) {
            const bool prevCodeBlock = vrmCodeSpin_->blockSignals(true);
            vrmCodeSpin_->setValue(static_cast<int>(chk.vrmCode));
            vrmCodeSpin_->blockSignals(prevCodeBlock);
            const std::uint16_t comboTypeId = resolveComboTypeIdForProbe(chk.typeId, chk.vrmCode);
            const int typeIdx = vrmTypeCombo_->findData(static_cast<int>(comboTypeId));
            if (typeIdx >= 0) {
                const bool prevTypeBlock = vrmTypeCombo_->blockSignals(true);
                vrmTypeCombo_->setCurrentIndex(typeIdx);
                vrmTypeCombo_->blockSignals(prevTypeBlock);
            }
            if (chk.vrmCode == 0x0fu) {
                int bcResumeErr = 0;
                R8EcArbitrationGuard bcGuard(ctx_.transports.ec.get(), &bcResumeErr);
                if (bcGuard.acquireError() != 0) {
                    r9SetStatusBanner(
                        statusBanner_,
                        QStringLiteral("Auto-probe W790 secondary VRM 0xbc failed (err=%1).")
                            .arg(bcGuard.acquireError()),
                        true);
                    return false;
                }
                R8BusStatus bcDiag;
                const R8BusProbeStatus bcSt =
                    ctx_.transports.ecSmbus->probeAddress(0xbcu, &bcDiag);
                const int bcRelRc = bcGuard.release();
                if (bcResumeErr == 0 && bcRelRc != 0) bcResumeErr = bcRelRc;
                if (bcSt == R8BusProbeStatus::BusError || bcResumeErr != 0) {
                    r9SetStatusBanner(
                        statusBanner_,
                        QStringLiteral("Auto-probe W790 secondary VRM 0xbc failed (err=%1, resumeErr=%2).")
                            .arg(bcDiag.error != 0 ? bcDiag.error : -EIO)
                            .arg(bcResumeErr),
                        true);
                    return false;
                }
                const bool has1528 = (bcSt == R8BusProbeStatus::Hit);
                setProperty("vrmW790Has1528", has1528);
                if (mode == ModeVrmReadFree && !property("vrmFreeUserCountOverridden").toBool()) {
                    const bool prevCntBlock = freeChannelCountSpin_->blockSignals(true);
                    freeChannelCountSpin_->setValue(has1528 ? 4 : 2);
                    freeChannelCountSpin_->blockSignals(prevCntBlock);
                }
            }
            setProperty("vrmUserSelectedOrProbed", true);
            setProperty("vrmAutoProbedMode", static_cast<int>(mode));
        } else if (isAm5Mode) {
            setProperty("vrmAutoProbedMode", static_cast<int>(mode));
            const R8BusProbeStatus p80 = ctx_.transports.ecSmbus->probeAddress(0x80u);
            if (p80 == R8BusProbeStatus::BusError) {
                r9SetStatusBanner(statusBanner_,
                                  QStringLiteral("Auto-probe VRM (AM5) failed: EC-SMB bus error probing 0x80 (-EIO)."),
                                  true);
                return false;
            }
            if (p80 == R8BusProbeStatus::Hit) {
                const int typeIdx = vrmTypeCombo_->findData(static_cast<int>(R8VrmFactory::TypeVrm2308));
                if (typeIdx >= 0) {
                    const bool prevTypeBlock = vrmTypeCombo_->blockSignals(true);
                    vrmTypeCombo_->setCurrentIndex(typeIdx);
                    vrmTypeCombo_->blockSignals(prevTypeBlock);
                }
                setProperty("vrmUserSelectedOrProbed", true);
            }
        } else if (mode == ModeVrmReadFree) {
            stopPolling();
            r9SetStatusBanner(
                statusBanner_,
                QStringLiteral("Auto-probe VRM missed (checkVrm()==0, -ENODEV); select VRM Controller manually to override."),
                true);
            return false;
        } else {
            setProperty("vrmAutoProbedMode", static_cast<int>(mode));
        }
    }

    const int vrmCode = vrmCodeSpin_->value();
    const std::uint16_t selectedType =
        static_cast<std::uint16_t>(vrmTypeCombo_->currentData().toInt());

    if (needsVrmController && !overrideVrms_[0]) {
        if (!requireIntelLiveHostForVrm3701(selectedType)) {
            return false;
        }
    }

    if (mode == ModeVrmRead) {
        VrmReadView view;
        S02aStatus st = view.init(vrmCode, adlEcramCheck_->isChecked(),
                                  S02aExecMode::SafeHardwareWrite);
        if (st.error != 0) {
            r9SetStatusBanner(statusBanner_, formatS02aError(QStringLiteral("vrmread init failed"), st), true);
            return false;
        }
        std::shared_ptr<R8VrmController> vrm;
        if (!view.usesAdlEcram()) {
            vrm = resolveController(0, selectedType, static_cast<std::uint8_t>(vrmCode));
        }
        VrmTelemetrySample sample;
        st = view.poll(ctx_.transports.ec.get(), vrm.get(), sample);
        if (st.error != 0) {
            r9SetStatusBanner(statusBanner_, formatS02aError(QStringLiteral("vrmread poll failed"), st), true);
            return false;
        }
        std::vector<VrmTelemetrySample> samples;
        samples.push_back(sample);
        applySamples(samples,
                     QStringLiteral("vrmread"),
                     view.usesAdlEcram()
                         ? QStringLiteral("Polled vrmread (ADL EC-RAM synthetic input, read-only).")
                         : QStringLiteral("Polled vrmread (live VRM controller, read-only)."));
        return true;
    }

    if (mode == ModeVrmReadAm5) {
        R8SmbusI2cTransport *fchSmb = resolveAm5FchSmb(ctx_.transports);
        VrmReadAm5View view;
        S02aStatus st = view.init(vrmCode,
                                  ctx_.transports.ecSmbus.get(),
                                  fchSmb,
                                  ctx_.transports.ecSmbus.get(),
                                  S02aExecMode::SafeHardwareWrite);
        if (st.error != 0) {
            r9SetStatusBanner(statusBanner_, formatS02aError(QStringLiteral("vrmread-am5 init failed"), st), true);
            return false;
        }
        std::shared_ptr<R8VrmController> primary =
            resolveController(0, selectedType, static_cast<std::uint8_t>(vrmCode));
        std::shared_ptr<R8VrmController> vmisc = overrideVrms_[1];
        if (!vmisc && view.vmiscModel() != 0u) {
            const std::uint8_t addr = (view.vmiscModel() == 0x08f8u) ? 0xc2u : 0x1cu;
            vmisc = resolveController(1, R8VrmFactory::TypeVrm2308, 0u, true, addr);
        }
        std::shared_ptr<R8VrmController> vddio = overrideVrms_[2];
        if (!vddio && view.vddioModel() != 0u) {
            if (view.vddioModel() == 0x0788u) {
                vddio = createLiveVrmOnAmdFchSmb(fchSmb, 0x60u, selectedExecMode());
            } else {
                vddio = resolveController(2, R8VrmFactory::TypeVrm2308, 0u, true, 0xc0u);
            }
        }
        std::array<VrmTelemetrySample, 4> outArr;
        st = view.poll(primary.get(), vmisc.get(), vddio.get(), outArr);
        (void)view.close(S02aExecMode::SafeHardwareWrite);
        if (st.error != 0) {
            r9SetStatusBanner(statusBanner_, formatS02aError(QStringLiteral("vrmread-am5 poll failed"), st), true);
            return false;
        }
        std::vector<VrmTelemetrySample> samples(outArr.begin(), outArr.end());
        applySamples(samples,
                     QStringLiteral("vrmread-am5"),
                     QStringLiteral("Polled vrmread-am5 (4 channels, read-only)."));
        return true;
    }

    if (mode == ModeVrmReadFree) {
        const int count = freeChannelCountSpin_->value();
        const bool use4Loop = free4LoopCheck_->isChecked();
        const bool autoW790 =
            (selectedType == R8VrmFactory::TypeVrm152c &&
             !overrideVrms_[0] &&
             !property("vrmFreeUserCountOverridden").toBool() &&
             !use4Loop);
        static const char *const kDefaultNames[4] = {"VCore", "VSOC", "VCCSA", "AuxRail"};
        static const char *const kW790Names[4] = {"VCore_1.8V", "FIVRA_1.8V", "FAON_1.0v", "EHV_1.8v"};
        std::vector<std::uint16_t> models;
        std::vector<std::string> names;
        std::vector<bool> isLoop2;
        std::vector<std::uint8_t> loopIndices;
        std::vector<std::array<double, 7> > ratios;
        std::vector<std::shared_ptr<R8VrmController> > holders;
        std::vector<R8VrmController *> rawPtrs;

        const int effectiveCount = autoW790
            ? (property("vrmW790Has1528").toBool() ? 4 : 2)
            : count;
        for (int i = 0; i < effectiveCount; ++i) {
            const std::uint16_t chModel =
                (autoW790 && i >= 2) ? R8VrmFactory::TypeVrm1528 : selectedType;
            const std::uint8_t chCode =
                (autoW790 && i >= 2) ? static_cast<std::uint8_t>(0x10u)
                                     : static_cast<std::uint8_t>(vrmCode);
            models.push_back(chModel);
            names.push_back(autoW790 ? kW790Names[i] : kDefaultNames[i]);
            isLoop2.push_back((i % 2) != 0);
            loopIndices.push_back(static_cast<std::uint8_t>(use4Loop ? i : (i % 2)));
            std::array<double, 7> unitRatio = {{1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0}};
            ratios.push_back(unitRatio);
            std::shared_ptr<R8VrmController> ctrl =
                resolveController(i, chModel, chCode);
            if (!ctrl) {
                ctrl = resolveController(0, chModel, chCode);
            }
            holders.push_back(ctrl);
            rawPtrs.push_back(ctrl.get());
        }

        const VrmReadFreeView view = use4Loop
            ? VrmReadFreeView::fromRatios4Loop(models, names, loopIndices, ratios)
            : VrmReadFreeView::fromDefaultRatios(models, names, isLoop2);
        std::vector<VrmTelemetrySample> samples;
        const S02aStatus st = view.poll(rawPtrs, samples);
        if (st.error != 0) {
            r9SetStatusBanner(statusBanner_, formatS02aError(QStringLiteral("vrmread-free poll failed"), st), true);
            return false;
        }
        applySamples(samples,
                     QStringLiteral("vrmread-free"),
                     QStringLiteral("Polled vrmread-free (%1 channel(s), %2, read-only).")
                         .arg(effectiveCount)
                         .arg(use4Loop ? QStringLiteral("4-loop") : QStringLiteral("2-loop")));
        return true;
    }

    if (mode == ModeVrmReadEcram) {
        if (!ctx_.transports.ec) {
            r9SetStatusBanner(statusBanner_,
                              QStringLiteral("vrmread-ecram failed: no live EC transport bound (-ENODEV)."),
                              true);
            return false;
        }
        const QStringList tokens = splitTrimmedNonEmpty(ecramRailsEdit_->text(), QLatin1Char(','));
        if (tokens.isEmpty()) {
            r9SetStatusBanner(statusBanner_,
                              QStringLiteral("vrmread-ecram failed: enter at least one EC-RAM rail index (0..255)."),
                              true);
            return false;
        }
        std::vector<std::uint8_t> rails;
        std::vector<std::string> names;
        for (int i = 0; i < tokens.size(); ++i) {
            int railNum = 0;
            if (!parseStrictIntField(tokens.at(i), 0, 255, railNum)) {
                r9SetStatusBanner(statusBanner_,
                                  QStringLiteral("vrmread-ecram failed: invalid rail index '%1'.")
                                      .arg(tokens.at(i)),
                                  true);
                return false;
            }
            rails.push_back(static_cast<std::uint8_t>(railNum));
            names.push_back("Rail" + std::to_string(railNum));
        }
        bool asp2206Present = property("vrmEcramAsp2206Present").toBool();
        if (!property("vrmEcramAsp2206Probed").toBool()) {
            int probeResumeErr = 0;
            asp2206Present = detectAsp2206ForEcram(ctx_.transports, &probeResumeErr);
            if (probeResumeErr != 0) {
                r9SetStatusBanner(
                    statusBanner_,
                    QStringLiteral("vrmread-ecram failed: EC arbitration resume error (%1).")
                        .arg(probeResumeErr),
                    true);
                return false;
            }
            setProperty("vrmEcramAsp2206Probed", true);
            setProperty("vrmEcramAsp2206Present", asp2206Present);
        }
        W790EcramWrapHint w790Hint;
        if (!asp2206Present) {
            const bool w790Probed = property("vrmEcramW790Probed").toBool();
            const bool w790Present = property("vrmEcramW790Present").toBool();
            if (!w790Probed || w790Present) {
                int w790ResumeErr = 0;
                const bool detected = detectW790Vrm152cForEcram(
                    ctx_.transports, w790Hint, &w790ResumeErr);
                if (w790ResumeErr != 0) {
                    r9SetStatusBanner(
                        statusBanner_,
                        QStringLiteral("vrmread-ecram failed: EC arbitration resume error (%1).")
                            .arg(w790ResumeErr),
                        true);
                    return false;
                }
                if (!w790Probed) {
                    setProperty("vrmEcramW790Probed", true);
                    setProperty("vrmEcramW790Present", detected);
                }
            }
        }
        const S02aExecMode s02aMode = selectedS02aExecMode();
        VrmReadFreeEcramView view(rails, names);
        std::vector<VrmTelemetrySample> samples;
        const S02aStatus st = view.poll(
            *ctx_.transports.ec, samples, s02aMode, asp2206Present, w790Hint);
        if (st.error != 0) {
            r9SetStatusBanner(statusBanner_, formatS02aError(QStringLiteral("vrmread-ecram poll failed"), st), true);
            return false;
        }
        const bool aspUnwrapActive = asp2206Present && (s02aMode == S02aExecMode::SafeHardwareWrite);
        const bool w790UnwrapActive = w790Hint.active && (s02aMode == S02aExecMode::SafeHardwareWrite);
        applySamples(samples,
                     QStringLiteral("vrmread-ecram"),
                     aspUnwrapActive
                         ? QStringLiteral("Polled vrmread-ecram (%1 rail(s), ASP2206 pout unwrap active, read-only).")
                               .arg(static_cast<int>(samples.size()))
                         : (w790UnwrapActive
                                ? QStringLiteral("Polled vrmread-ecram (%1 rail(s), W790 PMBus unwrap active, read-only).")
                                      .arg(static_cast<int>(samples.size()))
                                : QStringLiteral("Polled vrmread-ecram (%1 rail(s), 4 metrics each, read-only).")
                                      .arg(static_cast<int>(samples.size()))));
        return true;
    }

    // ModeVrmZenith (Core + SOC@0x44)
    std::shared_ptr<R8VrmController> coreVrm =
        resolveController(0, selectedType, static_cast<std::uint8_t>(vrmCode));
    std::shared_ptr<R8VrmController> socVrm =
        resolveController(1, R8VrmFactory::TypeVrm2308, 0u, true, VrmZenithView::kSocAddress);
    if (!coreVrm || !socVrm) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("vrmzenith poll failed: missing Core or SOC@0x44 VRM controller (-ENODEV)."),
                          true);
        return false;
    }
    VrmZenithView view;
    std::array<VrmTelemetrySample, 2> outArr;
    const S02aStatus st = view.poll(*coreVrm, *socVrm, outArr);
    if (st.error != 0) {
        r9SetStatusBanner(statusBanner_, formatS02aError(QStringLiteral("vrmzenith poll failed"), st), true);
        return false;
    }
    std::vector<VrmTelemetrySample> samples(outArr.begin(), outArr.end());
    applySamples(samples,
                 QStringLiteral("vrmzenith"),
                 QStringLiteral("Polled vrmzenith (Core + SOC@0x44, read-only)."));
    return true;
}

void R9D04VrmMonitorPanel::startPolling() {
    if (!pollTimer_) return;
    pollTimer_->setInterval(pollIntervalSpin_->value());
    pollTimer_->start();
    if (pollToggleBtn_) {
        pollToggleBtn_->setText(QStringLiteral("Stop Polling"));
    }
    r9SetStatusBanner(statusBanner_,
                      QStringLiteral("VRM polling started (%1 ms, read-only).")
                          .arg(pollTimer_->interval()),
                      false);
}

void R9D04VrmMonitorPanel::stopPolling() {
    if (pollTimer_ && pollTimer_->isActive()) {
        pollTimer_->stop();
    }
    if (pollToggleBtn_) {
        pollToggleBtn_->setText(QStringLiteral("Start Polling"));
    }
}

void R9D04VrmMonitorPanel::clearHistory() {
    history_.clear();
    sampleCounter_ = 0;
    refreshTrendPlot();
    r9SetStatusBanner(statusBanner_, QStringLiteral("Cleared VRM trend history."), false);
}

bool R9D04VrmMonitorPanel::loadOfflineCaptureJson(const QString &jsonText) {
    if (jsonText.trimmed().isEmpty()) {
        r9SetStatusBanner(statusBanner_, QStringLiteral("Offline capture JSON is empty."), true);
        return false;
    }

    QJsonParseError parseErr;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonText.toUtf8(), &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Offline capture JSON parse failed: %1")
                              .arg(parseErr.errorString()),
                          true);
        return false;
    }

    const QJsonObject rootObj = doc.object();

    // Path A: Canonical BoardPanelCapture JSON (`schema == 1`)
    if (rootObj.contains(QStringLiteral("schema"))) {
        const BoardPanelResult res = decodeBoardPanelCapture(jsonText.toStdString());
        if (res.error != 0) {
            r9SetStatusBanner(statusBanner_,
                              QStringLiteral("Offline VRM capture decode error (%1): %2")
                                  .arg(res.error)
                                  .arg(QString::fromStdString(res.detail)),
                              true);
            return false;
        }
        if (!isVrmMonitorCaptureAction(res.action)) {
            r9SetStatusBanner(statusBanner_,
                              QStringLiteral("Offline capture action '%1' is not a read-only VRM monitor action.")
                                  .arg(QString::fromStdString(res.action)),
                              true);
            return false;
        }

        VrmTelemetrySample sample;
        sample.name = res.action;
        sample.hasInputMetrics = (res.action != "vrmread-free-ecram");
        sample.syntheticInput = (res.action == "vrmread");
        for (std::size_t i = 0; i < res.fields.size(); ++i) {
            const std::string &lbl = res.fields[i].label;
            const double val = stripUnitToDouble(res.fields[i].display);
            if (lbl == "Vout") sample.voutMv = val;
            else if (lbl == "Iout") sample.ioutA = val;
            else if (lbl == "Pout") sample.poutW = val;
            else if (lbl == "Temp") sample.tempC = val;
            else if (lbl == "Vin") sample.vinMv = val;
            else if (lbl == "Iin") sample.iinA = val;
            else if (lbl == "Pin") sample.pinW = val;
        }

        const bool prevBlock = modeCombo_->blockSignals(true);
        setCurrentMode(modeFromCaptureAction(res.action));
        modeCombo_->blockSignals(prevBlock);
        updateModeControls();

        std::vector<VrmTelemetrySample> samples;
        samples.push_back(sample);
        applySamples(samples,
                     QString::fromStdString(res.action) + QStringLiteral(" [offline]"),
                     QStringLiteral("Loaded offline VRM capture (%1): %2")
                         .arg(QString::fromStdString(res.action),
                              QString::fromStdString(res.detail)));
        return true;
    }

    // Path B: Direct multi-channel VRM telemetry JSON (`{"mode":"...","samples":[...]}`)
    if (rootObj.contains(QStringLiteral("samples")) && rootObj.value(QStringLiteral("samples")).isArray()) {
        const QString modeStr = rootObj.value(QStringLiteral("mode")).toString(QStringLiteral("vrmread-free"));
        const QJsonArray arr = rootObj.value(QStringLiteral("samples")).toArray();
        if (arr.isEmpty()) {
            r9SetStatusBanner(statusBanner_, QStringLiteral("Offline capture has an empty samples array."), true);
            return false;
        }
        std::vector<VrmTelemetrySample> samples;
        samples.reserve(static_cast<std::size_t>(arr.size()));
        for (int i = 0; i < arr.size(); ++i) {
            if (!arr.at(i).isObject()) {
                r9SetStatusBanner(statusBanner_, QStringLiteral("Invalid sample entry in offline capture."), true);
                return false;
            }
            const QJsonObject o = arr.at(i).toObject();
            VrmTelemetrySample s;
            s.name = o.value(QStringLiteral("name")).toString(QStringLiteral("Ch%1").arg(i)).toStdString();
            s.voutMv = o.value(QStringLiteral("vout_mv")).toDouble(0.0);
            s.ioutA = o.value(QStringLiteral("iout_a")).toDouble(0.0);
            s.poutW = o.value(QStringLiteral("pout_w")).toDouble(0.0);
            s.tempC = o.value(QStringLiteral("temp_c")).toDouble(0.0);
            s.vinMv = o.value(QStringLiteral("vin_mv")).toDouble(0.0);
            s.iinA = o.value(QStringLiteral("iin_a")).toDouble(0.0);
            s.pinW = o.value(QStringLiteral("pin_w")).toDouble(0.0);
            s.hasInputMetrics = o.value(QStringLiteral("has_input_metrics")).toBool(true);
            s.syntheticInput = o.value(QStringLiteral("synthetic_input")).toBool(false);
            samples.push_back(s);
        }
        const bool prevBlock = modeCombo_->blockSignals(true);
        setCurrentMode(modeFromCaptureAction(modeStr.toStdString()));
        modeCombo_->blockSignals(prevBlock);
        updateModeControls();

        applySamples(samples,
                     modeStr + QStringLiteral(" [offline]"),
                     QStringLiteral("Loaded %1 offline VRM sample(s) (%2).")
                         .arg(static_cast<int>(samples.size()))
                         .arg(modeStr));
        return true;
    }

    r9SetStatusBanner(statusBanner_,
                      QStringLiteral("Unsupported offline VRM capture format (expected schema=1 or samples[])."),
                      true);
    return false;
}

bool R9D04VrmMonitorPanel::loadOfflineCaptureFile(const QString &directPath) {
    QString path = directPath;
    if (path.isEmpty()) {
        if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) {
            r9SetStatusBanner(statusBanner_,
                              QStringLiteral("No capture path provided while dialogs are suppressed."),
                              true);
            return false;
        }
        path = QFileDialog::getOpenFileName(
            this,
            QStringLiteral("Load Offline VRM Capture JSON"),
            QString(),
            QStringLiteral("JSON Files (*.json);;All Files (*)"));
        if (path.isEmpty()) return false;
    }
    QString content;
    QString err;
    if (!r9ReadBoundedUtf8File(path, content, 4u * 1024u * 1024u, &err)) {
        r9SetStatusBanner(statusBanner_,
                          QStringLiteral("Failed to read capture file: %1").arg(err),
                          true);
        return false;
    }
    return loadOfflineCaptureJson(content);
}

bool R9D04VrmMonitorPanel::exportJson(const QString &directPath) {
    QString err;
    const QString text = exportedJsonText();
    if (!r9SaveTextFileOrPrompt(this,
                                QStringLiteral("Export VRM Telemetry JSON"),
                                QStringLiteral("JSON Files (*.json);;All Files (*)"),
                                text,
                                directPath,
                                suppressDialogs_,
                                &err)) {
        if (!err.isEmpty()) {
            r9SetStatusBanner(statusBanner_, QStringLiteral("Export JSON failed: %1").arg(err), true);
        }
        return false;
    }
    r9SetStatusBanner(statusBanner_, QStringLiteral("Exported VRM telemetry JSON."), false);
    return true;
}

bool R9D04VrmMonitorPanel::exportCsv(const QString &directPath) {
    QString err;
    const QString text = exportedCsvText();
    if (!r9SaveTextFileOrPrompt(this,
                                QStringLiteral("Export VRM Telemetry CSV"),
                                QStringLiteral("CSV Files (*.csv);;All Files (*)"),
                                text,
                                directPath,
                                suppressDialogs_,
                                &err)) {
        if (!err.isEmpty()) {
            r9SetStatusBanner(statusBanner_, QStringLiteral("Export CSV failed: %1").arg(err), true);
        }
        return false;
    }
    r9SetStatusBanner(statusBanner_, QStringLiteral("Exported VRM telemetry CSV."), false);
    return true;
}

void R9D04VrmMonitorPanel::onModeChanged(int) {
    updateModeControls();
}

void R9D04VrmMonitorPanel::onMetricPlotChanged(int) {
    refreshTrendPlot();
}

void R9D04VrmMonitorPanel::onPollToggleClicked() {
    if (isPolling()) {
        stopPolling();
        r9SetStatusBanner(statusBanner_, QStringLiteral("VRM polling stopped."), false);
    } else {
        startPolling();
    }
}

void R9D04VrmMonitorPanel::onPollTick() {
    (void)pollOnce();
}

void R9D04VrmMonitorPanel::onLoadCaptureClicked() {
    (void)loadOfflineCaptureFile(QString());
}

void R9D04VrmMonitorPanel::onExportJsonClicked() {
    (void)exportJson(QString());
}

void R9D04VrmMonitorPanel::onExportCsvClicked() {
    (void)exportCsv(QString());
}

void R9D04VrmMonitorPanel::updateModeControls() {
    const Mode mode = currentMode();
    adlEcramCheck_->setEnabled(mode == ModeVrmRead);
    freeChannelCountSpin_->setEnabled(mode == ModeVrmReadFree);
    free4LoopCheck_->setEnabled(mode == ModeVrmReadFree);
    ecramRailsEdit_->setEnabled(mode == ModeVrmReadEcram);
    vrmCodeSpin_->setEnabled(mode == ModeVrmRead || mode == ModeVrmReadAm5 || mode == ModeVrmReadFree);

    // Update default interval suggestion without starting the timer.
    int defaultMs = static_cast<int>(VrmReadView::kPollIntervalMs);
    if (mode == ModeVrmReadAm5) defaultMs = static_cast<int>(VrmReadAm5View::kPollIntervalMs);
    else if (mode == ModeVrmZenith) defaultMs = static_cast<int>(VrmZenithView::kPollIntervalMs);
    pollIntervalSpin_->setValue(defaultMs);
    if (pollTimer_) {
        pollTimer_->setInterval(defaultMs);
    }
}

void R9D04VrmMonitorPanel::applySamples(const std::vector<VrmTelemetrySample> &samples,
                                        const QString &modeTag,
                                        const QString &statusDetail) {
    lastSamples_ = samples;
    resultsTable_->setRowCount(static_cast<int>(samples.size()));

    const S02aExecMode displayMode = selectedS02aExecMode();
    const bool isReplay = (displayMode == S02aExecMode::FaithfulElfReplay);
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const VrmTelemetrySample &s = samples[i];
        const std::vector<std::string> disp = formatVrmTelemetryDisplay(s, displayMode);
        const int row = static_cast<int>(i);
        resultsTable_->setItem(row, 0, new QTableWidgetItem(QString::fromStdString(s.name)));
        resultsTable_->setItem(row, 1, new QTableWidgetItem(disp.size() > 0 ? QString::fromStdString(disp[0]) : QStringLiteral("--")));
        resultsTable_->setItem(row, 2, new QTableWidgetItem(disp.size() > 1 ? QString::fromStdString(disp[1]) : QStringLiteral("--")));
        resultsTable_->setItem(row, 3, new QTableWidgetItem(disp.size() > 2 ? QString::fromStdString(disp[2]) : QStringLiteral("--")));
        resultsTable_->setItem(row, 4, new QTableWidgetItem(disp.size() > 3 ? QString::fromStdString(disp[3]) : QStringLiteral("--")));
        resultsTable_->setItem(row, 5, new QTableWidgetItem(s.hasInputMetrics && disp.size() > 4 ? QString::fromStdString(disp[4]) : QStringLiteral("--")));
        resultsTable_->setItem(row, 6, new QTableWidgetItem(s.hasInputMetrics && disp.size() > 5 ? QString::fromStdString(disp[5]) : QStringLiteral("--")));
        resultsTable_->setItem(row, 7, new QTableWidgetItem(s.hasInputMetrics && disp.size() > 6 ? QString::fromStdString(disp[6]) : QStringLiteral("--")));
        QString modeCol = modeTag;
        if (s.syntheticInput) {
            modeCol += QStringLiteral(" (synth-in)");
        }
        if (isReplay) {
            modeCol += QStringLiteral(" [replay]");
        }
        resultsTable_->setItem(row, 8, new QTableWidgetItem(modeCol));
    }

    ++sampleCounter_;
    HistoryEntry entry;
    entry.sampleIndex = sampleCounter_;
    entry.samples = samples;
    history_.push_back(entry);
    if (history_.size() > kMaxHistoryPoints) {
        history_.erase(history_.begin());
    }

    refreshTrendPlot();
    r9SetStatusBanner(statusBanner_, statusDetail, false);
}

void R9D04VrmMonitorPanel::refreshTrendPlot() {
    if (!trendPlot_) return;
    const int metric = plotMetricCombo_ ? plotMetricCombo_->currentData().toInt() : 0;
    QString yLabel = QStringLiteral("Vout (mV)");
    if (metric == 1) yLabel = QStringLiteral("Iout (A)");
    else if (metric == 2) yLabel = QStringLiteral("Pout (W)");
    else if (metric == 3) yLabel = QStringLiteral("Temp (C)");
    trendPlot_->setAxisLabels(QStringLiteral("Sample #"), yLabel);

    if (history_.empty()) {
        trendPlot_->clearSeries();
        return;
    }

    // Collect distinct channel names in encounter order across history.
    QStringList channelNames;
    for (std::size_t h = 0; h < history_.size(); ++h) {
        const std::vector<VrmTelemetrySample> &smps = history_[h].samples;
        for (std::size_t c = 0; c < smps.size(); ++c) {
            const QString name = QString::fromStdString(smps[c].name);
            if (!channelNames.contains(name)) {
                channelNames.push_back(name);
            }
        }
    }

    QVector<R9SimpleCurveWidget::Series> allSeries;
    for (int ci = 0; ci < channelNames.size(); ++ci) {
        R9SimpleCurveWidget::Series ser(channelNames.at(ci), seriesColorForIndex(ci));
        for (std::size_t h = 0; h < history_.size(); ++h) {
            const std::vector<VrmTelemetrySample> &smps = history_[h].samples;
            for (std::size_t c = 0; c < smps.size(); ++c) {
                if (QString::fromStdString(smps[c].name) == channelNames.at(ci)) {
                    double y = smps[c].voutMv;
                    if (metric == 1) y = smps[c].ioutA;
                    else if (metric == 2) y = smps[c].poutW;
                    else if (metric == 3) y = smps[c].tempC;
                    ser.points.push_back(QPointF(static_cast<double>(history_[h].sampleIndex), y));
                    break;
                }
            }
        }
        allSeries.push_back(ser);
    }
    trendPlot_->setAutoBounds(true);
    trendPlot_->setSeries(allSeries);
}

// ============================================================================
// 2. R9D04BoardVrmTuningPanel Implementation
// ============================================================================

R9D04BoardVrmTuningPanel::R9D04BoardVrmTuningPanel(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      suppressDialogs_(ctx.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")),
      defaultConfirmWhenSuppressed_(true),
      confirmHook_(),
      overrideVrms_(),
      asusVrmCodeUserOverridden_(false),
      asusAmdUserOverridden_(false),
      asusAutoProbed_(false),
      vclampAmdUserOverridden_(false),
      vclampBank1UserOverridden_(false),
      asusVrmCtrl_(),
      fanSession_(),
      fanChannels_(),
      lastNvlProbe_(),
      statusBanner_(nullptr),
      tabs_(nullptr),
      asusVrmCodeSpin_(nullptr),
      asusMoboEdit_(nullptr),
      asusAmdCheck_(nullptr),
      asusAywOcCheck_(nullptr),
      asusResolvedCodeLabel_(nullptr),
      asusVcoreReadout_(nullptr),
      asusDramAbReadout_(nullptr),
      asusDramCdReadout_(nullptr),
      asusVcoreEdit_(nullptr),
      asusLoadlineEdit_(nullptr),
      asusDramAbEdit_(nullptr),
      asusDramCdEdit_(nullptr),
      asusZenithGroup_(nullptr),
      vclampArl3Check_(nullptr),
      vclampAmdCheck_(nullptr),
      vclampBank1BaseCombo_(nullptr),
      vclampVMinEdit_(nullptr),
      vclampVMaxEdit_(nullptr),
      vclampCoMitigatorLabel_(nullptr),
      vclampCoMitigatorEdit_(nullptr),
      vclampStaticEnableCheck_(nullptr),
      vclampCeilLowSpin_(nullptr),
      vclampCeilHighSpin_(nullptr),
      vclampCeilColdSpin_(nullptr),
      vclampCeilHotSpin_(nullptr),
      vclampFloorLowSpin_(nullptr),
      vclampFloorHighSpin_(nullptr),
      vclampFloorColdSpin_(nullptr),
      vclampFloorHotSpin_(nullptr),
      vclampDynamicEnableCheck_(nullptr),
      vclampTempPreviewLabel_(nullptr),
      vclampCurvePlot_(nullptr),
      vlatchVMinLabel_(nullptr),
      vlatchVMaxLabel_(nullptr),
      vlatchPkToPkLabel_(nullptr),
      vlatchPollToggleBtn_(nullptr),
      vlatchPollTimer_(nullptr),
      dosCurrentSpin_(nullptr),
      dosTempSpin_(nullptr),
      dosHystSpin_(nullptr),
      heavyDosCurrentSpin_(nullptr),
      heavyDosTempSpin_(nullptr),
      heavyDosHystSpin_(nullptr),
      heavyDosDynCoCheck_(nullptr),
      heavyDosPeakEnableCheck_(nullptr),
      heavyDosPeakSpin_(nullptr),
      ringDosECoresSpin_(nullptr),
      ringDosPThreadsSpin_(nullptr),
      ringDosHtCheck_(nullptr),
      ringDosCurrentEdit_(nullptr),
      ringDosLowRatioEdit_(nullptr),
      ringDosHighRatioEdit_(nullptr),
      ringDosSleepThreadsEdit_(nullptr),
      ringDosLowMvEdit_(nullptr),
      ringDosHighMvEdit_(nullptr),
      dynEdcSlotSpin_(nullptr),
      dynEdcEnableCheck_(nullptr),
      dynEdcCondSpin_(nullptr),
      dynEdcActionSpin_(nullptr),
      dynEdcCurrentLevelLabel_(nullptr),
      dynEdcT1Spin_(nullptr),
      dynEdcT2Spin_(nullptr),
      dynEdcV1Spin_(nullptr),
      dynEdcV2Spin_(nullptr),
      dynEdcV3Spin_(nullptr),
      fanHwmPortEdit_(nullptr),
      fanSioStatusLabel_(nullptr),
      fanChannelCombo_(nullptr),
      fanLiveDutyLabel_(nullptr),
      fanLiveRpmLabel_(nullptr),
      fanLiveTempLabel_(nullptr),
      fanModeSpin_(nullptr),
      fanManualDutySpin_(nullptr),
      fanManualPctLabel_(nullptr),
      fanTempSrcSpins_(),
      fanTempCompCheck_(nullptr),
      fanSmartFan4Check_(nullptr),
      fanTempSpins_(),
      fanPwmSpins_(),
      fanCritTempSpin_(nullptr),
      fanCritDutySpin_(nullptr),
      fanCritDutyEnableCheck_(nullptr),
      fanTempTolSpin_(nullptr),
      fanCritTolSpin_(nullptr),
      fanStepUpTimeSpin_(nullptr),
      fanStepUpSpeedPctLabel_(nullptr),
      fanStepUpValSpin_(nullptr),
      fanStepDownTimeSpin_(nullptr),
      fanStepDownSpeedPctLabel_(nullptr),
      fanStepDownValSpin_(nullptr),
      fanCurvePlot_(nullptr),
      adlBoardKindCombo_(nullptr),
      adlRailReadouts_(),
      adlRailEdits_(),
      adlTxVddqNameLabel_(nullptr),
      adlTuningReadouts_(),
      adlTuningEdits_(),
      arlRailReadouts_(),
      arlRailEdits_(),
      arlTuningReadouts_(),
      arlTuningEdits_(),
      nvlCheckVrmSpin_(nullptr),
      nvlMaximusCheck_(nullptr),
      nvlMultiRailCheck_(nullptr),
      nvlVzedcModeCheck_(nullptr),
      nvlProbeStatusLabel_(nullptr),
      nvlCascaded1v8SocLabel_(nullptr),
      nvlRailEdits_(),
      nvlVccioQuietNameLabel_(nullptr),
      nvlVccioQuietValLabel_(nullptr),
      nvlVnnQuietNameLabel_(nullptr),
      nvlVnnQuietValLabel_(nullptr),
      nvlTuningEdits_(),
      nvlVMaxEdit_(nullptr),
      nvlVMinEdit_(nullptr),
      nvlTunerCuDie1Check_(nullptr),
      nvlTunerCuDie0Check_(nullptr),
      nvlTunerHubDieCheck_(nullptr),
      nvlTunerLn2Check_(nullptr),
      nvlTunerCuDie0BoostSpin_(nullptr),
      nvlTunerHubDieBoostSpin_(nullptr),
      nvlTunerCuDie1BoostSpin_(nullptr),
      nvlModVMinSpin_(nullptr),
      nvlModVMaxSpin_(nullptr),
      nvlModGamerLlSpin_(nullptr),
      nvlModIoutScaleSpin_(nullptr),
      nvlModTempScaleSpin_(nullptr),
      nvlModSlewUpSpin_(nullptr),
      nvlModSlewDownSpin_(nullptr),
      captureTable_(nullptr),
      captureMetaLabel_(nullptr) {
    setObjectName(QStringLiteral("r9D04BoardVrmTuningPanel"));
    setWindowTitle(QStringLiteral("Board / VRM / Clamp / DOS / Fan Tuning"));

    fanTempSrcSpins_.fill(nullptr);
    fanTempSpins_.fill(nullptr);
    fanPwmSpins_.fill(nullptr);
    adlRailReadouts_.fill(nullptr);
    adlRailEdits_.fill(nullptr);
    adlTuningReadouts_.fill(nullptr);
    adlTuningEdits_.fill(nullptr);
    arlRailReadouts_.fill(nullptr);
    arlRailEdits_.fill(nullptr);
    arlTuningReadouts_.fill(nullptr);
    arlTuningEdits_.fill(nullptr);
    nvlRailEdits_.fill(nullptr);
    nvlTuningEdits_.fill(nullptr);

    // Seed sensible default fan curves in offline cache (no hardware I/O).
    for (int ch = 0; ch < 7; ++ch) {
        fanChannels_[ch].mode = 4u;
        fanChannels_[ch].smartFan4Enable = true;
        fanChannels_[ch].manualDuty = 128u;
        fanChannels_[ch].temp[0] = 30u;
        fanChannels_[ch].temp[1] = 50u;
        fanChannels_[ch].temp[2] = 70u;
        fanChannels_[ch].temp[3] = 85u;
        fanChannels_[ch].pwm[0] = 64u;
        fanChannels_[ch].pwm[1] = 128u;
        fanChannels_[ch].pwm[2] = 192u;
        fanChannels_[ch].pwm[3] = 255u;
        fanChannels_[ch].critTemp = 95u;
        fanChannels_[ch].critDuty = 255u;
        fanChannels_[ch].critDutyEnable = false;
    }

    auto *root = new QVBoxLayout(this);

    // Top bar: status banner + offline capture actions
    auto *topBar = new QHBoxLayout();
    statusBanner_ = r9MakeStatusBanner(
        this,
        QStringLiteral("d04TuningStatusBanner"),
        QStringLiteral("Board/VRM Tuning ready (zero hardware I/O on open; all writes explicitly gated)."));
    r9SetStatusBanner(statusBanner_, statusBanner_->text(), false);

    auto *loadCapBtn = new QPushButton(QStringLiteral("Load Capture JSON"), this);
    loadCapBtn->setObjectName(QStringLiteral("d04LoadCaptureBtn"));
    auto *expJsonBtn = new QPushButton(QStringLiteral("Export Capture JSON"), this);
    expJsonBtn->setObjectName(QStringLiteral("d04ExportCaptureJsonBtn"));
    auto *expCsvBtn = new QPushButton(QStringLiteral("Export Capture CSV"), this);
    expCsvBtn->setObjectName(QStringLiteral("d04ExportCaptureCsvBtn"));

    topBar->addWidget(statusBanner_, 1);
    topBar->addWidget(loadCapBtn);
    topBar->addWidget(expJsonBtn);
    topBar->addWidget(expCsvBtn);
    root->addLayout(topBar);

    tabs_ = new QTabWidget(this);
    tabs_->setObjectName(QStringLiteral("d04TuningTabs"));
    tabs_->addTab(buildAsusVrmTab(), QStringLiteral("ASUS VRM"));
    tabs_->addTab(buildVClampVLatchTab(), QStringLiteral("VClamp & VLatch"));
    tabs_->addTab(buildDosHeavyDosTab(), QStringLiteral("DOS & Heavy DOS"));
    tabs_->addTab(buildRingDosDynEdcTab(), QStringLiteral("Ring DOS & Dyn EDC"));
    tabs_->addTab(buildFanControlTab(), QStringLiteral("Fan Control"));
    tabs_->addTab(buildAdlMbTab(), QStringLiteral("ADL MB"));
    tabs_->addTab(buildArlMbTab(), QStringLiteral("ARL MB"));
    tabs_->addTab(buildNvlMbTab(), QStringLiteral("NVL MB"));
    tabs_->addTab(buildOfflineCaptureTab(), QStringLiteral("Offline Capture"));
    root->addWidget(tabs_, 1);

    connect(loadCapBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::onLoadCaptureClicked);
    connect(expJsonBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::onExportCaptureJsonClicked);
    connect(expCsvBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::onExportCaptureCsvClicked);

    // Sync pure UI widgets without touching hardware or starting any timer.
    onVClampModeToggled();
    updateVClampCurvePlot();
    loadFanChannelToUi(fanChannels_[0]);
    onAdlBoardKindChanged(adlBoardKindCombo_->currentIndex());

    // Track explicit user overrides AFTER ctor UI sync (zero ctor I/O).
    connect(asusVrmCodeSpin_, QOverload<int>::of(&QSpinBox::valueChanged),
            this, [this](int) { asusVrmCodeUserOverridden_ = true; });
    connect(asusAmdCheck_, &QCheckBox::toggled, this, [this](bool) {
        asusAmdUserOverridden_ = true;
        if (!asusVrmCodeUserOverridden_) {
            asusAutoProbed_ = false;
        }
    });
    connect(vclampAmdCheck_, &QCheckBox::toggled, this, [this](bool) {
        vclampAmdUserOverridden_ = true;
    });
    connect(vclampBank1BaseCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int) { vclampBank1UserOverridden_ = true; });
}

R9D04BoardVrmTuningPanel::~R9D04BoardVrmTuningPanel() {
    if (vlatchPollTimer_ && vlatchPollTimer_->isActive()) {
        vlatchPollTimer_->stop();
    }
}

void R9D04BoardVrmTuningPanel::closeEvent(QCloseEvent *event) {
    if (vlatchPollTimer_ && vlatchPollTimer_->isActive()) {
        vlatchPollTimer_->stop();
    }
    QWidget::closeEvent(event);
}

void R9D04BoardVrmTuningPanel::setVrmControllerOverrides(
    const std::shared_ptr<R8VrmController> &primary,
    const std::shared_ptr<R8VrmController> &secondary,
    const std::shared_ptr<R8VrmController> &tertiary) {
    overrideVrms_[0] = primary;
    overrideVrms_[1] = secondary;
    overrideVrms_[2] = tertiary;
}

QString R9D04BoardVrmTuningPanel::statusText() const {
    return statusBanner_ ? statusBanner_->text() : QString();
}

bool R9D04BoardVrmTuningPanel::isVlatchPolling() const {
    return vlatchPollTimer_ && vlatchPollTimer_->isActive();
}

const FanChannelSettings &R9D04BoardVrmTuningPanel::fanChannelCache(std::size_t idx) const {
    return fanChannels_[idx < 7u ? idx : 0u];
}

QString R9D04BoardVrmTuningPanel::exportFanProfileCsvText() const {
    return QString::fromStdString(serializeFanProfileCsv(fanChannels_));
}

QString R9D04BoardVrmTuningPanel::exportNvlVroCsvText() const {
    NvlMbVroProfile p;
    double v = 0.0;
    if (parseStrictDoubleField(nvlRailEdits_[2]->text(), 0.0, 4000.0, v)) p.vccsaMv = v;
    if (parseStrictDoubleField(nvlRailEdits_[0]->text(), 0.0, 4000.0, v)) p.vcoreMv = v;
    if (parseStrictDoubleField(nvlTuningEdits_[1]->text(), 0.0, 16.0, v)) {
        p.vcoreLl = v;
        p.vcoreLlRow4 = v;
    }
    if (parseStrictDoubleField(nvlTuningEdits_[2]->text(), 0.0, 16.0, v)) p.vccsaLl = v;
    if (parseStrictDoubleField(nvlTuningEdits_[3]->text(), 0.0, 1000.0, v)) p.vcoreOcp = v;
    if (parseStrictDoubleField(nvlTuningEdits_[4]->text(), 0.0, 1000.0, v)) p.vccsaOcp = v;
    if (parseStrictDoubleField(nvlRailEdits_[8]->text(), 0.0, 4000.0, v)) p.vnnaonMv = v;
    if (parseStrictDoubleField(nvlRailEdits_[9]->text(), 0.0, 4000.0, v)) p.vnnQuietMv = v;
    if (parseStrictDoubleField(nvlRailEdits_[4]->text(), 0.0, 4000.0, v)) p.vccioMv = v;
    if (parseStrictDoubleField(nvlRailEdits_[5]->text(), 0.0, 4000.0, v)) p.rail1v8CpuMv = v;
    if (parseStrictDoubleField(nvlRailEdits_[6]->text(), 0.0, 4000.0, v)) p.rail1v8SocMv = v;
    if (parseStrictDoubleField(nvlRailEdits_[7]->text(), 0.0, 4000.0, v)) p.rail1v8QuietMv = v;
    if (parseStrictDoubleField(nvlRailEdits_[10]->text(), 0.0, 4000.0, v)) p.mcVoltMv = v;
    if (parseStrictDoubleField(nvlRailEdits_[11]->text(), 0.0, 4000.0, v)) p.rail1v8AMv = v;
    if (parseStrictDoubleField(nvlRailEdits_[12]->text(), 0.0, 4000.0, v)) p.rail0v85Mv = v;
    if (parseStrictDoubleField(nvlRailEdits_[3]->text(), 0.0, 4000.0, v)) p.vccioQuietMv = v;
    return QString::fromStdString(serializeNvlMbVroCsv(p));
}

QString R9D04BoardVrmTuningPanel::exportNvlMb2VroCsvText() const {
    NvlMb2VroProfile p;
    double v = 0.0;
    if (parseStrictDoubleField(nvlRailEdits_[2]->text(), 0.0, 4000.0, v)) p.vccsaMv = v;
    if (parseStrictDoubleField(nvlRailEdits_[0]->text(), 0.0, 4000.0, v)) p.vcoreMv = v;
    if (parseStrictDoubleField(nvlTuningEdits_[1]->text(), 0.0, 16.0, v)) {
        p.vcoreLl = v;
        p.vcoreLlRow3 = v;
    }
    if (parseStrictDoubleField(nvlTuningEdits_[2]->text(), 0.0, 16.0, v)) p.vccsaLl = v;
    if (parseStrictDoubleField(nvlTuningEdits_[3]->text(), 0.0, 1000.0, v)) p.vcoreOcp = v;
    if (parseStrictDoubleField(nvlTuningEdits_[4]->text(), 0.0, 1000.0, v)) p.vccsaOcp = v;
    if (parseStrictDoubleField(nvlRailEdits_[5]->text(), 0.0, 4000.0, v)) p.rail1v8CpuMv = v;
    if (parseStrictDoubleField(nvlRailEdits_[6]->text(), 0.0, 4000.0, v)) p.rail1v8SocMv = v;
    if (parseStrictDoubleField(nvlRailEdits_[7]->text(), 0.0, 4000.0, v)) p.rail1v8QuietMv = v;
    if (parseStrictDoubleField(nvlRailEdits_[10]->text(), 0.0, 4000.0, v)) p.mcVoltMv = v;
    if (parseStrictDoubleField(nvlRailEdits_[11]->text(), 0.0, 4000.0, v)) p.rail1v8AMv = v;
    return QString::fromStdString(serializeNvlMb2VroCsv(p));
}

bool R9D04BoardVrmTuningPanel::confirmWrite(const QString &title, const QString &details) {
    const bool ok = r9ConfirmHardwareWrite(
        this, title, details, suppressDialogs_, defaultConfirmWhenSuppressed_, confirmHook_);
    if (!ok) {
        setStatus(QStringLiteral("Cancelled: %1 (zero hardware writes issued).").arg(title), false);
    }
    return ok;
}

bool R9D04BoardVrmTuningPanel::isAmdHostFromContext() const {
    return isAmdPciHost(ctx_.transports.lowLevel.get());
}

bool R9D04BoardVrmTuningPanel::requireIntelLiveHost(const QString &actionLabel) {
    std::string vendor;
    if (r9RequireIntelLiveHost(ctx_.transports, &vendor) != 0) {
        const QString v = vendor.empty() ? QStringLiteral("unknown")
                                         : QString::fromStdString(vendor);
        setStatus(QStringLiteral("Intel-only %1 refused on non-Intel host (%2, -ENODEV).")
                      .arg(actionLabel, v),
                  true);
        return false;
    }
    return true;
}

bool R9D04BoardVrmTuningPanel::requireIntelLiveGen(std::uint32_t allowedMask,
                                                   const QString &actionLabel) {
    if (!requireIntelLiveHost(actionLabel)) return false;
    std::string detail;
    if (r9RequireIntelLiveGen(ctx_.transports, allowedMask, &detail) != 0) {
        const QString d = detail.empty() ? QStringLiteral("unsupported Intel generation")
                                         : QString::fromStdString(detail);
        setStatus(QStringLiteral("Generation-specific %1 refused on %2 (-ENODEV).")
                      .arg(actionLabel, d),
                  true);
        return false;
    }
    return true;
}

bool R9D04BoardVrmTuningPanel::requireAmdLiveHost(const QString &actionLabel) {
    std::string vendor;
    if (r9RequireAmdLiveHost(ctx_.transports, &vendor) != 0) {
        const QString v = vendor.empty() ? QStringLiteral("unknown")
                                         : QString::fromStdString(vendor);
        setStatus(QStringLiteral("AMD-only %1 refused on non-AMD host (%2, -ENODEV).")
                      .arg(actionLabel, v),
                  true);
        return false;
    }
    return true;
}

void R9D04BoardVrmTuningPanel::autoDetectVClampHostIfNeeded() {
    if (vclampAmdUserOverridden_ || !vclampAmdCheck_) return;
    if (vclampArl3Check_ && vclampArl3Check_->isChecked()) return;
    if (!isAmdHostFromContext()) return;
    const bool prevAmdBlock = vclampAmdCheck_->blockSignals(true);
    vclampAmdCheck_->setChecked(true);
    vclampAmdCheck_->blockSignals(prevAmdBlock);
    if (!vclampBank1UserOverridden_ && vclampBank1BaseCombo_) {
        const int idx12 = vclampBank1BaseCombo_->findData(0x12);
        if (idx12 >= 0) {
            const bool prevBankBlock = vclampBank1BaseCombo_->blockSignals(true);
            vclampBank1BaseCombo_->setCurrentIndex(idx12);
            vclampBank1BaseCombo_->blockSignals(prevBankBlock);
        }
    }
    onVClampModeToggled();
}

void R9D04BoardVrmTuningPanel::setStatus(const QString &text, bool isError) {
    r9SetStatusBanner(statusBanner_, text, isError);
}

std::shared_ptr<R8VrmController> R9D04BoardVrmTuningPanel::resolveController(
    int slotIndex,
    std::uint16_t fallbackTypeId,
    std::uint8_t fallbackVrmCode,
    bool hasAddrOverride,
    std::uint8_t addrOverride,
    bool useMbSmb) const {
    if (slotIndex >= 0 && slotIndex < 3 && overrideVrms_[static_cast<std::size_t>(slotIndex)]) {
        return overrideVrms_[static_cast<std::size_t>(slotIndex)];
    }
    return createLiveVrmBridge(ctx_.transports,
                               fallbackTypeId,
                               fallbackVrmCode,
                               fallbackVrmCode != 0u,
                               hasAddrOverride,
                               addrOverride,
                               false,
                               useMbSmb);
}

// ---------------------------------------------------------------------------
// Tab Builders
// ---------------------------------------------------------------------------

QWidget *R9D04BoardVrmTuningPanel::buildAsusVrmTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("tabAsusVrm"));
    auto *layout = new QVBoxLayout(page);

    auto *initGroup = new QGroupBox(QStringLiteral("ASUS VRM Init & Readout (asusvrm)"), page);
    auto *initGrid = new QGridLayout(initGroup);

    asusVrmCodeSpin_ = new QSpinBox(initGroup);
    asusVrmCodeSpin_->setObjectName(QStringLiteral("asusVrmCodeSpin"));
    asusVrmCodeSpin_->setRange(0, 4095);
    asusVrmCodeSpin_->setValue(0x15);

    asusMoboEdit_ = new QLineEdit(QStringLiteral("ROG MAXIMUS"), initGroup);
    asusMoboEdit_->setObjectName(QStringLiteral("asusMoboEdit"));

    asusAmdCheck_ = new QCheckBox(QStringLiteral("AMD"), initGroup);
    asusAmdCheck_->setObjectName(QStringLiteral("asusAmdCheck"));
    asusAywOcCheck_ = new QCheckBox(QStringLiteral("AYW OC"), initGroup);
    asusAywOcCheck_->setObjectName(QStringLiteral("asusAywOcCheck"));

    auto *initReadBtn = new QPushButton(QStringLiteral("Init & Read VCore"), initGroup);
    initReadBtn->setObjectName(QStringLiteral("asusVrmReadBtn"));

    asusResolvedCodeLabel_ = new QLabel(QStringLiteral("--"), initGroup);
    asusResolvedCodeLabel_->setObjectName(QStringLiteral("asusResolvedCodeLabel"));
    asusVcoreReadout_ = new QLabel(QStringLiteral("--"), initGroup);
    asusVcoreReadout_->setObjectName(QStringLiteral("asusVcoreReadout"));

    initGrid->addWidget(new QLabel(QStringLiteral("checkVrm Code:"), initGroup), 0, 0);
    initGrid->addWidget(asusVrmCodeSpin_, 0, 1);
    initGrid->addWidget(new QLabel(QStringLiteral("Motherboard:"), initGroup), 0, 2);
    initGrid->addWidget(asusMoboEdit_, 0, 3);
    initGrid->addWidget(asusAmdCheck_, 0, 4);
    initGrid->addWidget(asusAywOcCheck_, 0, 5);
    initGrid->addWidget(initReadBtn, 0, 6);
    initGrid->addWidget(new QLabel(QStringLiteral("Resolved Code:"), initGroup), 1, 0);
    initGrid->addWidget(asusResolvedCodeLabel_, 1, 1);
    initGrid->addWidget(new QLabel(QStringLiteral("VCore Readout:"), initGroup), 1, 2);
    initGrid->addWidget(asusVcoreReadout_, 1, 3);
    layout->addWidget(initGroup);

    auto *writeGroup = new QGroupBox(QStringLiteral("Direct VRM Controls (Gated Hardware Writes)"), page);
    auto *wGrid = new QGridLayout(writeGroup);

    asusVcoreEdit_ = new QLineEdit(writeGroup);
    asusVcoreEdit_->setObjectName(QStringLiteral("asusVcoreEdit"));
    asusVcoreEdit_->setPlaceholderText(QStringLiteral("Target VCore mV (e.g. 1250)"));
    auto *applyVcBtn = new QPushButton(QStringLiteral("Apply VCore"), writeGroup);
    applyVcBtn->setObjectName(QStringLiteral("asusApplyVcoreBtn"));

    asusLoadlineEdit_ = new QLineEdit(writeGroup);
    asusLoadlineEdit_->setObjectName(QStringLiteral("asusLoadlineEdit"));
    asusLoadlineEdit_->setPlaceholderText(QStringLiteral("Loadline level (e.g. 4)"));
    auto *applyLlBtn = new QPushButton(QStringLiteral("Apply Loadline"), writeGroup);
    applyLlBtn->setObjectName(QStringLiteral("asusApplyLoadlineBtn"));

    auto *disOcpBtn = new QPushButton(QStringLiteral("Disable VRM OCP"), writeGroup);
    disOcpBtn->setObjectName(QStringLiteral("asusDisableOcpBtn"));

    wGrid->addWidget(new QLabel(QStringLiteral("Target VCore (mV):"), writeGroup), 0, 0);
    wGrid->addWidget(asusVcoreEdit_, 0, 1);
    wGrid->addWidget(applyVcBtn, 0, 2);
    wGrid->addWidget(new QLabel(QStringLiteral("Loadline Level:"), writeGroup), 1, 0);
    wGrid->addWidget(asusLoadlineEdit_, 1, 1);
    wGrid->addWidget(applyLlBtn, 1, 2);
    wGrid->addWidget(disOcpBtn, 2, 0, 1, 3);
    layout->addWidget(writeGroup);

    auto *zenithGroup = new QGroupBox(QStringLiteral("Zenith DRAM VRM1103 Controls (0x74 / 0x76)"), page);
    zenithGroup->setObjectName(QStringLiteral("asusZenithGroup"));
    asusZenithGroup_ = zenithGroup;
    auto *zGrid = new QGridLayout(zenithGroup);

    asusDramAbReadout_ = new QLabel(QStringLiteral("--"), zenithGroup);
    asusDramAbReadout_->setObjectName(QStringLiteral("asusDramAbReadout"));
    asusDramCdReadout_ = new QLabel(QStringLiteral("--"), zenithGroup);
    asusDramCdReadout_->setObjectName(QStringLiteral("asusDramCdReadout"));
    asusDramAbEdit_ = new QLineEdit(zenithGroup);
    asusDramAbEdit_->setObjectName(QStringLiteral("asusDramAbEdit"));
    asusDramAbEdit_->setPlaceholderText(QStringLiteral("245..2220 mV"));
    asusDramCdEdit_ = new QLineEdit(zenithGroup);
    asusDramCdEdit_->setObjectName(QStringLiteral("asusDramCdEdit"));
    asusDramCdEdit_->setPlaceholderText(QStringLiteral("245..2220 mV"));

    auto *applyAbBtn = new QPushButton(QStringLiteral("Apply DRAM AB"), zenithGroup);
    applyAbBtn->setObjectName(QStringLiteral("asusApplyDramAbBtn"));
    auto *applyCdBtn = new QPushButton(QStringLiteral("Apply DRAM CD"), zenithGroup);
    applyCdBtn->setObjectName(QStringLiteral("asusApplyDramCdBtn"));
    auto *maxAbcdBtn = new QPushButton(QStringLiteral("Max ABCD OCP"), zenithGroup);
    maxAbcdBtn->setObjectName(QStringLiteral("asusMaxDramOcpBtn"));

    zGrid->addWidget(new QLabel(QStringLiteral("DRAM AB (0x74):"), zenithGroup), 0, 0);
    zGrid->addWidget(asusDramAbReadout_, 0, 1);
    zGrid->addWidget(asusDramAbEdit_, 0, 2);
    zGrid->addWidget(applyAbBtn, 0, 3);
    zGrid->addWidget(new QLabel(QStringLiteral("DRAM CD (0x76):"), zenithGroup), 1, 0);
    zGrid->addWidget(asusDramCdReadout_, 1, 1);
    zGrid->addWidget(asusDramCdEdit_, 1, 2);
    zGrid->addWidget(applyCdBtn, 1, 3);
    zGrid->addWidget(maxAbcdBtn, 2, 0, 1, 4);
    layout->addWidget(zenithGroup);
    layout->addStretch();

    connect(initReadBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::initAndReadAsusVrm);
    connect(applyVcBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::applyAsusVrmVcore);
    connect(applyLlBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::applyAsusVrmLoadline);
    connect(disOcpBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::disableAsusVrmOcp);
    connect(applyAbBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::applyAsusVrmZenithDramAb);
    connect(applyCdBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::applyAsusVrmZenithDramCd);
    connect(maxAbcdBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::maxAsusVrmZenithOcp);

    return wrapInScrollArea(page, this);
}

QWidget *R9D04BoardVrmTuningPanel::buildVClampVLatchTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("tabVClampVLatch"));
    auto *layout = new QVBoxLayout(page);

    auto *vcBox = new QGroupBox(QStringLiteral("Voltage Clamp (v_clamp2 6.25 mV/LSB & v_clamp3 ARL 0.25 mV/LSB)"), page);
    auto *vcGrid = new QGridLayout(vcBox);

    vclampArl3Check_ = new QCheckBox(QStringLiteral("ARL v_clamp3 (0.25 mV/LSB Bank 1)"), vcBox);
    vclampArl3Check_->setObjectName(QStringLiteral("vclampArl3Check"));
    vclampAmdCheck_ = new QCheckBox(QStringLiteral("AMD Layout"), vcBox);
    vclampAmdCheck_->setObjectName(QStringLiteral("vclampAmdCheck"));
    vclampBank1BaseCombo_ = new QComboBox(vcBox);
    vclampBank1BaseCombo_->setObjectName(QStringLiteral("vclampBank1BaseCombo"));
    vclampBank1BaseCombo_->addItem(QStringLiteral("Bank1 Base 0x12 (Standard)"), 0x12);
    vclampBank1BaseCombo_->addItem(QStringLiteral("Bank1 Base 0x00 (ADL/ARL)"), 0x00);

    auto *readVcBtn = new QPushButton(QStringLiteral("Read VClamp"), vcBox);
    readVcBtn->setObjectName(QStringLiteral("vclampReadBtn"));
    auto *readTempBtn = new QPushButton(QStringLiteral("Read Live Temp"), vcBox);
    readTempBtn->setObjectName(QStringLiteral("vclampReadTempBtn"));

    vclampVMinEdit_ = new QLineEdit(vcBox);
    vclampVMinEdit_->setObjectName(QStringLiteral("vclampVMinEdit"));
    vclampVMinEdit_->setPlaceholderText(QStringLiteral("VMin mV"));
    vclampVMaxEdit_ = new QLineEdit(vcBox);
    vclampVMaxEdit_->setObjectName(QStringLiteral("vclampVMaxEdit"));
    vclampVMaxEdit_->setPlaceholderText(QStringLiteral("VMax mV"));
    vclampCoMitigatorLabel_ = new QLabel(QStringLiteral("CO Mitigator (mV):"), vcBox);
    vclampCoMitigatorEdit_ = new QLineEdit(vcBox);
    vclampCoMitigatorEdit_->setObjectName(QStringLiteral("vclampCoMitigatorEdit"));
    vclampCoMitigatorEdit_->setPlaceholderText(QStringLiteral("AMD CO mV"));
    vclampStaticEnableCheck_ = new QCheckBox(QStringLiteral("Enable Static Clamp"), vcBox);
    vclampStaticEnableCheck_->setObjectName(QStringLiteral("vclampStaticEnableCheck"));
    auto *applyStaticBtn = new QPushButton(QStringLiteral("Apply Static Clamp"), vcBox);
    applyStaticBtn->setObjectName(QStringLiteral("vclampApplyStaticBtn"));

    vclampCeilLowSpin_ = new QDoubleSpinBox(vcBox);
    vclampCeilLowSpin_->setObjectName(QStringLiteral("vclampCeilLowSpin"));
    vclampCeilLowSpin_->setRange(0.0, 3000.0);
    vclampCeilLowSpin_->setValue(1350.0);
    vclampCeilHighSpin_ = new QDoubleSpinBox(vcBox);
    vclampCeilHighSpin_->setObjectName(QStringLiteral("vclampCeilHighSpin"));
    vclampCeilHighSpin_->setRange(0.0, 3000.0);
    vclampCeilHighSpin_->setValue(1250.0);
    vclampCeilColdSpin_ = new QSpinBox(vcBox);
    vclampCeilColdSpin_->setObjectName(QStringLiteral("vclampCeilColdSpin"));
    vclampCeilColdSpin_->setRange(0, 125);
    vclampCeilColdSpin_->setValue(30);
    vclampCeilHotSpin_ = new QSpinBox(vcBox);
    vclampCeilHotSpin_->setObjectName(QStringLiteral("vclampCeilHotSpin"));
    vclampCeilHotSpin_->setRange(0, 125);
    vclampCeilHotSpin_->setValue(85);

    vclampFloorLowSpin_ = new QDoubleSpinBox(vcBox);
    vclampFloorLowSpin_->setObjectName(QStringLiteral("vclampFloorLowSpin"));
    vclampFloorLowSpin_->setRange(0.0, 3000.0);
    vclampFloorLowSpin_->setValue(1050.0);
    vclampFloorHighSpin_ = new QDoubleSpinBox(vcBox);
    vclampFloorHighSpin_->setObjectName(QStringLiteral("vclampFloorHighSpin"));
    vclampFloorHighSpin_->setRange(0.0, 3000.0);
    vclampFloorHighSpin_->setValue(950.0);
    vclampFloorColdSpin_ = new QSpinBox(vcBox);
    vclampFloorColdSpin_->setObjectName(QStringLiteral("vclampFloorColdSpin"));
    vclampFloorColdSpin_->setRange(0, 125);
    vclampFloorColdSpin_->setValue(30);
    vclampFloorHotSpin_ = new QSpinBox(vcBox);
    vclampFloorHotSpin_->setObjectName(QStringLiteral("vclampFloorHotSpin"));
    vclampFloorHotSpin_->setRange(0, 125);
    vclampFloorHotSpin_->setValue(85);

    vclampDynamicEnableCheck_ = new QCheckBox(QStringLiteral("Enable Dynamic Clamp"), vcBox);
    vclampDynamicEnableCheck_->setObjectName(QStringLiteral("vclampDynamicEnableCheck"));
    auto *applyDynBtn = new QPushButton(QStringLiteral("Apply Dynamic Clamp"), vcBox);
    applyDynBtn->setObjectName(QStringLiteral("vclampApplyDynamicBtn"));

    vclampTempPreviewLabel_ = new QLabel(QStringLiteral("Live Temp: --"), vcBox);
    vclampTempPreviewLabel_->setObjectName(QStringLiteral("vclampTempPreviewLabel"));

    vclampCurvePlot_ = new R9SimpleCurveWidget(vcBox);
    vclampCurvePlot_->setObjectName(QStringLiteral("vclampCurvePlot"));
    vclampCurvePlot_->setTitle(QStringLiteral("Dynamic VClamp Curve Preview"));
    vclampCurvePlot_->setAxisLabels(QStringLiteral("Temp (C)"), QStringLiteral("Voltage (mV)"));

    vcGrid->addWidget(vclampArl3Check_, 0, 0, 1, 2);
    vcGrid->addWidget(vclampAmdCheck_, 0, 2);
    vcGrid->addWidget(vclampBank1BaseCombo_, 0, 3);
    vcGrid->addWidget(readVcBtn, 0, 4);
    vcGrid->addWidget(readTempBtn, 0, 5);

    vcGrid->addWidget(new QLabel(QStringLiteral("VMin (mV):"), vcBox), 1, 0);
    vcGrid->addWidget(vclampVMinEdit_, 1, 1);
    vcGrid->addWidget(new QLabel(QStringLiteral("VMax (mV):"), vcBox), 1, 2);
    vcGrid->addWidget(vclampVMaxEdit_, 1, 3);
    vcGrid->addWidget(vclampCoMitigatorLabel_, 1, 4);
    vcGrid->addWidget(vclampCoMitigatorEdit_, 1, 5);

    vcGrid->addWidget(vclampStaticEnableCheck_, 2, 0, 1, 2);
    vcGrid->addWidget(applyStaticBtn, 2, 2, 1, 2);
    vcGrid->addWidget(vclampTempPreviewLabel_, 2, 4, 1, 2);

    vcGrid->addWidget(new QLabel(QStringLiteral("Ceil Cold/Hot mV:"), vcBox), 3, 0);
    vcGrid->addWidget(vclampCeilLowSpin_, 3, 1);
    vcGrid->addWidget(vclampCeilHighSpin_, 3, 2);
    vcGrid->addWidget(new QLabel(QStringLiteral("Ceil Cold/Hot C:"), vcBox), 3, 3);
    vcGrid->addWidget(vclampCeilColdSpin_, 3, 4);
    vcGrid->addWidget(vclampCeilHotSpin_, 3, 5);

    vcGrid->addWidget(new QLabel(QStringLiteral("Floor Cold/Hot mV:"), vcBox), 4, 0);
    vcGrid->addWidget(vclampFloorLowSpin_, 4, 1);
    vcGrid->addWidget(vclampFloorHighSpin_, 4, 2);
    vcGrid->addWidget(new QLabel(QStringLiteral("Floor Cold/Hot C:"), vcBox), 4, 3);
    vcGrid->addWidget(vclampFloorColdSpin_, 4, 4);
    vcGrid->addWidget(vclampFloorHotSpin_, 4, 5);

    vcGrid->addWidget(vclampDynamicEnableCheck_, 5, 0, 1, 2);
    vcGrid->addWidget(applyDynBtn, 5, 2, 1, 2);
    vcGrid->addWidget(vclampCurvePlot_, 6, 0, 1, 6);
    layout->addWidget(vcBox);

    // VLatch group
    auto *vlBox = new QGroupBox(QStringLiteral("VLatch (EC Bank 1 0x64..0x68, 6.25 mV/LSB)"), page);
    auto *vlGrid = new QGridLayout(vlBox);

    vlatchVMinLabel_ = new QLabel(QStringLiteral("--"), vlBox);
    vlatchVMinLabel_->setObjectName(QStringLiteral("vlatchVMinLabel"));
    vlatchVMaxLabel_ = new QLabel(QStringLiteral("--"), vlBox);
    vlatchVMaxLabel_->setObjectName(QStringLiteral("vlatchVMaxLabel"));
    vlatchPkToPkLabel_ = new QLabel(QStringLiteral("--"), vlBox);
    vlatchPkToPkLabel_->setObjectName(QStringLiteral("vlatchPkToPkLabel"));

    auto *vlReadBtn = new QPushButton(QStringLiteral("Read VLatch"), vlBox);
    vlReadBtn->setObjectName(QStringLiteral("vlatchReadBtn"));
    auto *vlStartBtn = new QPushButton(QStringLiteral("Start VLatch (Write EC)"), vlBox);
    vlStartBtn->setObjectName(QStringLiteral("vlatchStartBtn"));
    auto *vlStopBtn = new QPushButton(QStringLiteral("Stop / Close VLatch"), vlBox);
    vlStopBtn->setObjectName(QStringLiteral("vlatchStopBtn"));
    vlatchPollToggleBtn_ = new QPushButton(QStringLiteral("Start Read Poll"), vlBox);
    vlatchPollToggleBtn_->setObjectName(QStringLiteral("vlatchPollToggleBtn"));

    vlatchPollTimer_ = new QTimer(this);
    vlatchPollTimer_->setObjectName(QStringLiteral("vlatchPollTimer"));
    vlatchPollTimer_->setInterval(100);

    vlGrid->addWidget(new QLabel(QStringLiteral("VMin:"), vlBox), 0, 0);
    vlGrid->addWidget(vlatchVMinLabel_, 0, 1);
    vlGrid->addWidget(new QLabel(QStringLiteral("VMax:"), vlBox), 0, 2);
    vlGrid->addWidget(vlatchVMaxLabel_, 0, 3);
    vlGrid->addWidget(new QLabel(QStringLiteral("Pk-to-Pk:"), vlBox), 0, 4);
    vlGrid->addWidget(vlatchPkToPkLabel_, 0, 5);
    vlGrid->addWidget(vlReadBtn, 1, 0, 1, 2);
    vlGrid->addWidget(vlStartBtn, 1, 2);
    vlGrid->addWidget(vlStopBtn, 1, 3);
    vlGrid->addWidget(vlatchPollToggleBtn_, 1, 4, 1, 2);
    layout->addWidget(vlBox);

    connect(vclampArl3Check_, &QCheckBox::toggled, this, &R9D04BoardVrmTuningPanel::onVClampModeToggled);
    connect(vclampAmdCheck_, &QCheckBox::toggled, this, &R9D04BoardVrmTuningPanel::onVClampModeToggled);
    connect(readVcBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::readVClamp);
    connect(readTempBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::readVClampLiveTemp);
    connect(applyStaticBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::applyVClampStaticAction);
    connect(applyDynBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::applyVClampDynamicAction);

    connect(vclampCeilLowSpin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged),
            this, &R9D04BoardVrmTuningPanel::onVClampCurveInputChanged);
    connect(vclampCeilHighSpin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged),
            this, &R9D04BoardVrmTuningPanel::onVClampCurveInputChanged);
    connect(vclampCeilColdSpin_, QOverload<int>::of(&QSpinBox::valueChanged),
            this, &R9D04BoardVrmTuningPanel::onVClampCurveInputChanged);
    connect(vclampCeilHotSpin_, QOverload<int>::of(&QSpinBox::valueChanged),
            this, &R9D04BoardVrmTuningPanel::onVClampCurveInputChanged);
    connect(vclampFloorLowSpin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged),
            this, &R9D04BoardVrmTuningPanel::onVClampCurveInputChanged);
    connect(vclampFloorHighSpin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged),
            this, &R9D04BoardVrmTuningPanel::onVClampCurveInputChanged);
    connect(vclampFloorColdSpin_, QOverload<int>::of(&QSpinBox::valueChanged),
            this, &R9D04BoardVrmTuningPanel::onVClampCurveInputChanged);
    connect(vclampFloorHotSpin_, QOverload<int>::of(&QSpinBox::valueChanged),
            this, &R9D04BoardVrmTuningPanel::onVClampCurveInputChanged);

    connect(vlReadBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::readVLatchOnce);
    connect(vlStartBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::startVLatch);
    connect(vlStopBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::stopVLatch);
    connect(vlatchPollToggleBtn_, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::toggleVLatchPolling);
    connect(vlatchPollTimer_, &QTimer::timeout, this, &R9D04BoardVrmTuningPanel::onVLatchPollTick);

    return wrapInScrollArea(page, this);
}

QWidget *R9D04BoardVrmTuningPanel::buildDosHeavyDosTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("tabDosHeavyDos"));
    auto *layout = new QVBoxLayout(page);

    auto *dosBox = new QGroupBox(QStringLiteral("Dynamic OC Switcher (dos -- EC[1, 0x80..0x83])"), page);
    auto *dosGrid = new QGridLayout(dosBox);

    dosCurrentSpin_ = new QSpinBox(dosBox);
    dosCurrentSpin_->setObjectName(QStringLiteral("dosCurrentSpin"));
    dosCurrentSpin_->setRange(0, 255);
    dosTempSpin_ = new QSpinBox(dosBox);
    dosTempSpin_->setObjectName(QStringLiteral("dosTempSpin"));
    dosTempSpin_->setRange(0, 255);
    dosHystSpin_ = new QSpinBox(dosBox);
    dosHystSpin_->setObjectName(QStringLiteral("dosHystSpin"));
    dosHystSpin_->setRange(0, 255);

    auto *dosReadBtn = new QPushButton(QStringLiteral("Read DOS"), dosBox);
    dosReadBtn->setObjectName(QStringLiteral("dosReadBtn"));
    auto *dosApplyBtn = new QPushButton(QStringLiteral("Apply DOS"), dosBox);
    dosApplyBtn->setObjectName(QStringLiteral("dosApplyBtn"));

    dosGrid->addWidget(new QLabel(QStringLiteral("Current Threshold (A):"), dosBox), 0, 0);
    dosGrid->addWidget(dosCurrentSpin_, 0, 1);
    dosGrid->addWidget(new QLabel(QStringLiteral("Temp Threshold (C):"), dosBox), 0, 2);
    dosGrid->addWidget(dosTempSpin_, 0, 3);
    dosGrid->addWidget(new QLabel(QStringLiteral("Hysteresis:"), dosBox), 0, 4);
    dosGrid->addWidget(dosHystSpin_, 0, 5);
    dosGrid->addWidget(dosReadBtn, 1, 0, 1, 3);
    dosGrid->addWidget(dosApplyBtn, 1, 3, 1, 3);
    layout->addWidget(dosBox);

    auto *hdBox = new QGroupBox(QStringLiteral("Heavy DOS (heavy-dos -- EC[1, 0x7f..0x87] + VRM OCP Warn)"), page);
    auto *hdGrid = new QGridLayout(hdBox);

    heavyDosCurrentSpin_ = new QSpinBox(hdBox);
    heavyDosCurrentSpin_->setObjectName(QStringLiteral("heavyDosCurrentSpin"));
    heavyDosCurrentSpin_->setRange(0, 65535);
    heavyDosTempSpin_ = new QSpinBox(hdBox);
    heavyDosTempSpin_->setObjectName(QStringLiteral("heavyDosTempSpin"));
    heavyDosTempSpin_->setRange(0, 255);
    heavyDosHystSpin_ = new QSpinBox(hdBox);
    heavyDosHystSpin_->setObjectName(QStringLiteral("heavyDosHystSpin"));
    heavyDosHystSpin_->setRange(0, 255);
    heavyDosDynCoCheck_ = new QCheckBox(QStringLiteral("Dynamic CO (EC[1,0x87] bit 0)"), hdBox);
    heavyDosDynCoCheck_->setObjectName(QStringLiteral("heavyDosDynCoCheck"));
    heavyDosPeakEnableCheck_ = new QCheckBox(QStringLiteral("Write VRM Peak OCP Warn"), hdBox);
    heavyDosPeakEnableCheck_->setObjectName(QStringLiteral("heavyDosPeakEnableCheck"));
    heavyDosPeakSpin_ = new QSpinBox(hdBox);
    heavyDosPeakSpin_->setObjectName(QStringLiteral("heavyDosPeakSpin"));
    heavyDosPeakSpin_->setRange(0, 65535);

    auto *hdReadBtn = new QPushButton(QStringLiteral("Read Heavy DOS"), hdBox);
    hdReadBtn->setObjectName(QStringLiteral("heavyDosReadBtn"));
    auto *hdApplyBtn = new QPushButton(QStringLiteral("Apply Heavy DOS"), hdBox);
    hdApplyBtn->setObjectName(QStringLiteral("heavyDosApplyBtn"));

    hdGrid->addWidget(new QLabel(QStringLiteral("Current (A):"), hdBox), 0, 0);
    hdGrid->addWidget(heavyDosCurrentSpin_, 0, 1);
    hdGrid->addWidget(new QLabel(QStringLiteral("Temp (C):"), hdBox), 0, 2);
    hdGrid->addWidget(heavyDosTempSpin_, 0, 3);
    hdGrid->addWidget(new QLabel(QStringLiteral("Hysteresis:"), hdBox), 0, 4);
    hdGrid->addWidget(heavyDosHystSpin_, 0, 5);
    hdGrid->addWidget(heavyDosDynCoCheck_, 1, 0, 1, 2);
    hdGrid->addWidget(heavyDosPeakEnableCheck_, 1, 2, 1, 2);
    hdGrid->addWidget(new QLabel(QStringLiteral("Peak (A):"), hdBox), 1, 4);
    hdGrid->addWidget(heavyDosPeakSpin_, 1, 5);
    hdGrid->addWidget(hdReadBtn, 2, 0, 1, 3);
    hdGrid->addWidget(hdApplyBtn, 2, 3, 1, 3);
    layout->addWidget(hdBox);
    layout->addStretch();

    connect(dosReadBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::readDosAction);
    connect(dosApplyBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::applyDosAction);
    connect(hdReadBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::readHeavyDosAction);
    connect(hdApplyBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::applyHeavyDosAction);

    return wrapInScrollArea(page, this);
}

QWidget *R9D04BoardVrmTuningPanel::buildRingDosDynEdcTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("tabRingDosDynEdc"));
    auto *layout = new QVBoxLayout(page);

    auto *rdBox = new QGroupBox(QStringLiteral("Intel Ring DOS (ring-dos -- EC[1, 0x98..0xa0], supports 'default')"), page);
    auto *rdGrid = new QGridLayout(rdBox);

    ringDosECoresSpin_ = new QSpinBox(rdBox);
    ringDosECoresSpin_->setObjectName(QStringLiteral("ringDosECoresSpin"));
    ringDosECoresSpin_->setRange(0, 128);
    ringDosECoresSpin_->setValue(16);
    ringDosPThreadsSpin_ = new QSpinBox(rdBox);
    ringDosPThreadsSpin_->setObjectName(QStringLiteral("ringDosPThreadsSpin"));
    ringDosPThreadsSpin_->setRange(0, 128);
    ringDosPThreadsSpin_->setValue(16);
    ringDosHtCheck_ = new QCheckBox(QStringLiteral("HT Enabled"), rdBox);
    ringDosHtCheck_->setObjectName(QStringLiteral("ringDosHtCheck"));
    ringDosHtCheck_->setChecked(true);

    ringDosCurrentEdit_ = new QLineEdit(QStringLiteral("default"), rdBox);
    ringDosCurrentEdit_->setObjectName(QStringLiteral("ringDosCurrentEdit"));
    ringDosLowRatioEdit_ = new QLineEdit(QStringLiteral("42"), rdBox);
    ringDosLowRatioEdit_->setObjectName(QStringLiteral("ringDosLowRatioEdit"));
    ringDosHighRatioEdit_ = new QLineEdit(QStringLiteral("47"), rdBox);
    ringDosHighRatioEdit_->setObjectName(QStringLiteral("ringDosHighRatioEdit"));
    ringDosSleepThreadsEdit_ = new QLineEdit(QStringLiteral("default"), rdBox);
    ringDosSleepThreadsEdit_->setObjectName(QStringLiteral("ringDosSleepThreadsEdit"));
    ringDosLowMvEdit_ = new QLineEdit(QStringLiteral("default"), rdBox);
    ringDosLowMvEdit_->setObjectName(QStringLiteral("ringDosLowMvEdit"));
    ringDosHighMvEdit_ = new QLineEdit(QStringLiteral("default"), rdBox);
    ringDosHighMvEdit_->setObjectName(QStringLiteral("ringDosHighMvEdit"));

    auto *rdReadBtn = new QPushButton(QStringLiteral("Read Ring DOS"), rdBox);
    rdReadBtn->setObjectName(QStringLiteral("ringDosReadBtn"));
    auto *rdApplyBtn = new QPushButton(QStringLiteral("Apply Ring DOS"), rdBox);
    rdApplyBtn->setObjectName(QStringLiteral("ringDosApplyBtn"));

    rdGrid->addWidget(new QLabel(QStringLiteral("E-Cores:"), rdBox), 0, 0);
    rdGrid->addWidget(ringDosECoresSpin_, 0, 1);
    rdGrid->addWidget(new QLabel(QStringLiteral("P-Threads:"), rdBox), 0, 2);
    rdGrid->addWidget(ringDosPThreadsSpin_, 0, 3);
    rdGrid->addWidget(ringDosHtCheck_, 0, 4, 1, 2);

    rdGrid->addWidget(new QLabel(QStringLiteral("Current (A / default):"), rdBox), 1, 0);
    rdGrid->addWidget(ringDosCurrentEdit_, 1, 1);
    rdGrid->addWidget(new QLabel(QStringLiteral("Low Ratio:"), rdBox), 1, 2);
    rdGrid->addWidget(ringDosLowRatioEdit_, 1, 3);
    rdGrid->addWidget(new QLabel(QStringLiteral("High Ratio:"), rdBox), 1, 4);
    rdGrid->addWidget(ringDosHighRatioEdit_, 1, 5);

    rdGrid->addWidget(new QLabel(QStringLiteral("Sleep Threads:"), rdBox), 2, 0);
    rdGrid->addWidget(ringDosSleepThreadsEdit_, 2, 1);
    rdGrid->addWidget(new QLabel(QStringLiteral("Low mV:"), rdBox), 2, 2);
    rdGrid->addWidget(ringDosLowMvEdit_, 2, 3);
    rdGrid->addWidget(new QLabel(QStringLiteral("High mV:"), rdBox), 2, 4);
    rdGrid->addWidget(ringDosHighMvEdit_, 2, 5);

    rdGrid->addWidget(rdReadBtn, 3, 0, 1, 3);
    rdGrid->addWidget(rdApplyBtn, 3, 3, 1, 3);
    layout->addWidget(rdBox);

    auto *edcBox = new QGroupBox(QStringLiteral("AMD Dynamic EDC (dyn-edc -- 3 Slots, EC[1, 0xc1..0xd5])"), page);
    auto *edcGrid = new QGridLayout(edcBox);

    dynEdcSlotSpin_ = new QSpinBox(edcBox);
    dynEdcSlotSpin_->setObjectName(QStringLiteral("dynEdcSlotSpin"));
    dynEdcSlotSpin_->setRange(0, 2);
    dynEdcEnableCheck_ = new QCheckBox(QStringLiteral("Enable Slot"), edcBox);
    dynEdcEnableCheck_->setObjectName(QStringLiteral("dynEdcEnableCheck"));
    dynEdcCondSpin_ = new QSpinBox(edcBox);
    dynEdcCondSpin_->setObjectName(QStringLiteral("dynEdcCondSpin"));
    dynEdcCondSpin_->setRange(0, 2);
    dynEdcActionSpin_ = new QSpinBox(edcBox);
    dynEdcActionSpin_->setObjectName(QStringLiteral("dynEdcActionSpin"));
    dynEdcActionSpin_->setRange(0, 10);
    dynEdcCurrentLevelLabel_ = new QLabel(QStringLiteral("Current Level: N/A"), edcBox);
    dynEdcCurrentLevelLabel_->setObjectName(QStringLiteral("dynEdcCurrentLevelLabel"));

    dynEdcT1Spin_ = new QSpinBox(edcBox);
    dynEdcT1Spin_->setObjectName(QStringLiteral("dynEdcT1Spin"));
    dynEdcT1Spin_->setRange(0, 65535);
    dynEdcT1Spin_->setValue(static_cast<int>(DynEdcSlotConfig::kUnusedThreshold));
    dynEdcT2Spin_ = new QSpinBox(edcBox);
    dynEdcT2Spin_->setObjectName(QStringLiteral("dynEdcT2Spin"));
    dynEdcT2Spin_->setRange(0, 65535);
    dynEdcT2Spin_->setValue(static_cast<int>(DynEdcSlotConfig::kUnusedThreshold));

    dynEdcV1Spin_ = new QSpinBox(edcBox);
    dynEdcV1Spin_->setObjectName(QStringLiteral("dynEdcV1Spin"));
    dynEdcV1Spin_->setRange(-224, 65535);
    dynEdcV2Spin_ = new QSpinBox(edcBox);
    dynEdcV2Spin_->setObjectName(QStringLiteral("dynEdcV2Spin"));
    dynEdcV2Spin_->setRange(-224, 65535);
    dynEdcV3Spin_ = new QSpinBox(edcBox);
    dynEdcV3Spin_->setObjectName(QStringLiteral("dynEdcV3Spin"));
    dynEdcV3Spin_->setRange(-224, 65535);

    auto *edcReadBtn = new QPushButton(QStringLiteral("Read Dyn EDC Slot"), edcBox);
    edcReadBtn->setObjectName(QStringLiteral("dynEdcReadBtn"));
    auto *edcApplyBtn = new QPushButton(QStringLiteral("Apply Dyn EDC Slot"), edcBox);
    edcApplyBtn->setObjectName(QStringLiteral("dynEdcApplyBtn"));

    edcGrid->addWidget(new QLabel(QStringLiteral("Algo Slot (0..2):"), edcBox), 0, 0);
    edcGrid->addWidget(dynEdcSlotSpin_, 0, 1);
    edcGrid->addWidget(dynEdcEnableCheck_, 0, 2);
    edcGrid->addWidget(new QLabel(QStringLiteral("Cond (0..2):"), edcBox), 0, 3);
    edcGrid->addWidget(dynEdcCondSpin_, 0, 4);
    edcGrid->addWidget(dynEdcCurrentLevelLabel_, 0, 5);

    edcGrid->addWidget(new QLabel(QStringLiteral("Action (0..10, 10=CCD+224):"), edcBox), 1, 0);
    edcGrid->addWidget(dynEdcActionSpin_, 1, 1);
    edcGrid->addWidget(new QLabel(QStringLiteral("T1 (65000=unused):"), edcBox), 1, 2);
    edcGrid->addWidget(dynEdcT1Spin_, 1, 3);
    edcGrid->addWidget(new QLabel(QStringLiteral("T2 (65000=unused):"), edcBox), 1, 4);
    edcGrid->addWidget(dynEdcT2Spin_, 1, 5);

    edcGrid->addWidget(new QLabel(QStringLiteral("V1:"), edcBox), 2, 0);
    edcGrid->addWidget(dynEdcV1Spin_, 2, 1);
    edcGrid->addWidget(new QLabel(QStringLiteral("V2:"), edcBox), 2, 2);
    edcGrid->addWidget(dynEdcV2Spin_, 2, 3);
    edcGrid->addWidget(new QLabel(QStringLiteral("V3:"), edcBox), 2, 4);
    edcGrid->addWidget(dynEdcV3Spin_, 2, 5);

    edcGrid->addWidget(edcReadBtn, 3, 0, 1, 3);
    edcGrid->addWidget(edcApplyBtn, 3, 3, 1, 3);
    layout->addWidget(edcBox);
    layout->addStretch();

    connect(rdReadBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::readRingDosAction);
    connect(rdApplyBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::applyRingDosAction);
    connect(edcReadBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::readDynEdcAction);
    connect(edcApplyBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::applyDynEdcAction);

    return wrapInScrollArea(page, this);
}

QWidget *R9D04BoardVrmTuningPanel::buildFanControlTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("tabFanControl"));
    auto *layout = new QVBoxLayout(page);

    auto *topBox = new QGroupBox(QStringLiteral("Nuvoton SIO & Channel Selection (fan-read / fan-apply)"), page);
    auto *topGrid = new QGridLayout(topBox);

    fanHwmPortEdit_ = new QLineEdit(QStringLiteral("0x0295"), topBox);
    fanHwmPortEdit_->setObjectName(QStringLiteral("fanHwmPortEdit"));
    auto *probeSioBtn = new QPushButton(QStringLiteral("Probe SIO (0xA3)"), topBox);
    probeSioBtn->setObjectName(QStringLiteral("fanProbeSioBtn"));
    fanSioStatusLabel_ = new QLabel(QStringLiteral("Not probed"), topBox);
    fanSioStatusLabel_->setObjectName(QStringLiteral("fanSioStatusLabel"));

    fanChannelCombo_ = new QComboBox(topBox);
    fanChannelCombo_->setObjectName(QStringLiteral("fanChannelCombo"));
    const std::array<FanChannelInfo, 7> &tbl = fanChannelTable();
    for (std::size_t i = 0; i < tbl.size(); ++i) {
        fanChannelCombo_->addItem(
            QStringLiteral("%1: %2 (%3)")
                .arg(static_cast<int>(tbl[i].index))
                .arg(QString::fromLatin1(tbl[i].displayHeader))
                .arg(QString::fromLatin1(tbl[i].internalName)),
            static_cast<int>(tbl[i].index));
    }

    auto *readFanBtn = new QPushButton(QStringLiteral("Read Channel (fan-read)"), topBox);
    readFanBtn->setObjectName(QStringLiteral("fanReadBtn"));
    auto *readAllFansBtn = new QPushButton(QStringLiteral("Read All 7 Channels"), topBox);
    readAllFansBtn->setObjectName(QStringLiteral("fanReadAllBtn"));
    auto *applyFanBtn = new QPushButton(QStringLiteral("Apply Channel (fan-apply)"), topBox);
    applyFanBtn->setObjectName(QStringLiteral("fanApplyBtn"));

    fanLiveDutyLabel_ = new QLabel(QStringLiteral("--"), topBox);
    fanLiveDutyLabel_->setObjectName(QStringLiteral("fanLiveDutyLabel"));
    fanLiveRpmLabel_ = new QLabel(QStringLiteral("--"), topBox);
    fanLiveRpmLabel_->setObjectName(QStringLiteral("fanLiveRpmLabel"));
    fanLiveTempLabel_ = new QLabel(QStringLiteral("--"), topBox);
    fanLiveTempLabel_->setObjectName(QStringLiteral("fanLiveTempLabel"));

    topGrid->addWidget(new QLabel(QStringLiteral("HWM Index Port:"), topBox), 0, 0);
    topGrid->addWidget(fanHwmPortEdit_, 0, 1);
    topGrid->addWidget(probeSioBtn, 0, 2);
    topGrid->addWidget(fanSioStatusLabel_, 0, 3, 1, 3);

    topGrid->addWidget(new QLabel(QStringLiteral("Fan Channel:"), topBox), 1, 0);
    topGrid->addWidget(fanChannelCombo_, 1, 1, 1, 2);
    topGrid->addWidget(readFanBtn, 1, 3);
    topGrid->addWidget(readAllFansBtn, 1, 4);
    topGrid->addWidget(applyFanBtn, 1, 5);

    topGrid->addWidget(new QLabel(QStringLiteral("Live Duty:"), topBox), 2, 0);
    topGrid->addWidget(fanLiveDutyLabel_, 2, 1);
    topGrid->addWidget(new QLabel(QStringLiteral("Live RPM:"), topBox), 2, 2);
    topGrid->addWidget(fanLiveRpmLabel_, 2, 3);
    topGrid->addWidget(new QLabel(QStringLiteral("Source Temp:"), topBox), 2, 4);
    topGrid->addWidget(fanLiveTempLabel_, 2, 5);
    layout->addWidget(topBox);

    auto *cfgBox = new QGroupBox(QStringLiteral("Fan Curve & SmartFan IV Settings"), page);
    auto *cfgGrid = new QGridLayout(cfgBox);

    fanModeSpin_ = new QSpinBox(cfgBox);
    fanModeSpin_->setObjectName(QStringLiteral("fanModeSpin"));
    fanModeSpin_->setRange(0, 15);
    fanManualDutySpin_ = new QSpinBox(cfgBox);
    fanManualDutySpin_->setObjectName(QStringLiteral("fanManualDutySpin"));
    fanManualDutySpin_->setRange(0, 255);
    fanManualPctLabel_ = new QLabel(QStringLiteral("50%"), cfgBox);
    fanManualPctLabel_->setObjectName(QStringLiteral("fanManualPctLabel"));

    fanTempCompCheck_ = new QCheckBox(QStringLiteral("Temp Comparator"), cfgBox);
    fanTempCompCheck_->setObjectName(QStringLiteral("fanTempCompCheck"));
    fanSmartFan4Check_ = new QCheckBox(QStringLiteral("SmartFan IV Enable"), cfgBox);
    fanSmartFan4Check_->setObjectName(QStringLiteral("fanSmartFan4Check"));

    cfgGrid->addWidget(new QLabel(QStringLiteral("Fan Mode:"), cfgBox), 0, 0);
    cfgGrid->addWidget(fanModeSpin_, 0, 1);
    cfgGrid->addWidget(new QLabel(QStringLiteral("Manual Duty (0..255):"), cfgBox), 0, 2);
    cfgGrid->addWidget(fanManualDutySpin_, 0, 3);
    cfgGrid->addWidget(fanManualPctLabel_, 0, 4);
    cfgGrid->addWidget(fanTempCompCheck_, 0, 5);
    cfgGrid->addWidget(fanSmartFan4Check_, 0, 6);

    for (std::size_t i = 0; i < 3u; ++i) {
        fanTempSrcSpins_[i] = new QSpinBox(cfgBox);
        fanTempSrcSpins_[i]->setObjectName(QStringLiteral("fanTempSrcSpin_%1").arg(static_cast<int>(i)));
        fanTempSrcSpins_[i]->setRange(0, 31);
        cfgGrid->addWidget(new QLabel(QStringLiteral("Temp Src %1:").arg(static_cast<int>(i)), cfgBox),
                           1, static_cast<int>(i * 2));
        cfgGrid->addWidget(fanTempSrcSpins_[i], 1, static_cast<int>(i * 2 + 1));
    }

    for (std::size_t i = 0; i < 4u; ++i) {
        fanTempSpins_[i] = new QSpinBox(cfgBox);
        fanTempSpins_[i]->setObjectName(QStringLiteral("fanTempSpin_%1").arg(static_cast<int>(i)));
        fanTempSpins_[i]->setRange(0, 125);
        fanTempSpins_[i]->setSuffix(QStringLiteral(" C"));

        fanPwmSpins_[i] = new QSpinBox(cfgBox);
        fanPwmSpins_[i]->setObjectName(QStringLiteral("fanPwmSpin_%1").arg(static_cast<int>(i)));
        fanPwmSpins_[i]->setRange(0, 255);

        cfgGrid->addWidget(new QLabel(QStringLiteral("Pt %1 Temp / PWM:").arg(static_cast<int>(i + 1)), cfgBox),
                           2 + static_cast<int>(i / 2), static_cast<int>((i % 2) * 3));
        cfgGrid->addWidget(fanTempSpins_[i],
                           2 + static_cast<int>(i / 2), static_cast<int>((i % 2) * 3 + 1));
        cfgGrid->addWidget(fanPwmSpins_[i],
                           2 + static_cast<int>(i / 2), static_cast<int>((i % 2) * 3 + 2));
    }

    fanCritTempSpin_ = new QSpinBox(cfgBox);
    fanCritTempSpin_->setObjectName(QStringLiteral("fanCritTempSpin"));
    fanCritTempSpin_->setRange(0, 125);
    fanCritTempSpin_->setSuffix(QStringLiteral(" C"));
    fanCritDutySpin_ = new QSpinBox(cfgBox);
    fanCritDutySpin_->setObjectName(QStringLiteral("fanCritDutySpin"));
    fanCritDutySpin_->setRange(0, 255);
    fanCritDutyEnableCheck_ = new QCheckBox(QStringLiteral("Crit Duty Enable"), cfgBox);
    fanCritDutyEnableCheck_->setObjectName(QStringLiteral("fanCritDutyEnableCheck"));

    fanTempTolSpin_ = new QSpinBox(cfgBox);
    fanTempTolSpin_->setObjectName(QStringLiteral("fanTempTolSpin"));
    fanTempTolSpin_->setRange(0, 7);
    fanCritTolSpin_ = new QSpinBox(cfgBox);
    fanCritTolSpin_->setObjectName(QStringLiteral("fanCritTolSpin"));
    fanCritTolSpin_->setRange(0, 7);

    fanStepUpTimeSpin_ = new QSpinBox(cfgBox);
    fanStepUpTimeSpin_->setObjectName(QStringLiteral("fanStepUpTimeSpin"));
    fanStepUpTimeSpin_->setRange(0, 255);
    fanStepUpTimeSpin_->setToolTip(QStringLiteral("Raw NCT67xx step-up delay (0=fastest / 100%, 255=slowest / 0%)"));
    fanStepUpSpeedPctLabel_ = new QLabel(QStringLiteral("100%"), cfgBox);
    fanStepUpSpeedPctLabel_->setObjectName(QStringLiteral("fanStepUpSpeedPctLabel"));
    fanStepUpValSpin_ = new QSpinBox(cfgBox);
    fanStepUpValSpin_->setObjectName(QStringLiteral("fanStepUpValSpin"));
    fanStepUpValSpin_->setRange(0, 15);
    fanStepDownTimeSpin_ = new QSpinBox(cfgBox);
    fanStepDownTimeSpin_->setObjectName(QStringLiteral("fanStepDownTimeSpin"));
    fanStepDownTimeSpin_->setRange(0, 255);
    fanStepDownTimeSpin_->setToolTip(QStringLiteral("Raw NCT67xx step-down delay (0=fastest / 100%, 255=slowest / 0%)"));
    fanStepDownSpeedPctLabel_ = new QLabel(QStringLiteral("100%"), cfgBox);
    fanStepDownSpeedPctLabel_->setObjectName(QStringLiteral("fanStepDownSpeedPctLabel"));
    fanStepDownValSpin_ = new QSpinBox(cfgBox);
    fanStepDownValSpin_->setObjectName(QStringLiteral("fanStepDownValSpin"));
    fanStepDownValSpin_->setRange(0, 15);

    cfgGrid->addWidget(new QLabel(QStringLiteral("Crit Temp:"), cfgBox), 4, 0);
    cfgGrid->addWidget(fanCritTempSpin_, 4, 1);
    cfgGrid->addWidget(new QLabel(QStringLiteral("Crit Duty:"), cfgBox), 4, 2);
    cfgGrid->addWidget(fanCritDutySpin_, 4, 3);
    cfgGrid->addWidget(fanCritDutyEnableCheck_, 4, 4, 1, 2);

    cfgGrid->addWidget(new QLabel(QStringLiteral("Temp Tol / Crit Tol:"), cfgBox), 5, 0);
    cfgGrid->addWidget(fanTempTolSpin_, 5, 1);
    cfgGrid->addWidget(fanCritTolSpin_, 5, 2);
    cfgGrid->addWidget(new QLabel(QStringLiteral("Step Up (Raw T / Speed / V):"), cfgBox), 5, 3);
    cfgGrid->addWidget(fanStepUpTimeSpin_, 5, 4);
    cfgGrid->addWidget(fanStepUpSpeedPctLabel_, 5, 5);
    cfgGrid->addWidget(fanStepUpValSpin_, 5, 6);

    cfgGrid->addWidget(new QLabel(QStringLiteral("Step Down (Raw T / Speed / V):"), cfgBox), 6, 0);
    cfgGrid->addWidget(fanStepDownTimeSpin_, 6, 1);
    cfgGrid->addWidget(fanStepDownSpeedPctLabel_, 6, 2);
    cfgGrid->addWidget(fanStepDownValSpin_, 6, 3);

    auto *loadCsvBtn = new QPushButton(QStringLiteral("Load .fan CSV"), cfgBox);
    loadCsvBtn->setObjectName(QStringLiteral("fanLoadCsvBtn"));
    auto *saveCsvBtn = new QPushButton(QStringLiteral("Save .fan CSV"), cfgBox);
    saveCsvBtn->setObjectName(QStringLiteral("fanSaveCsvBtn"));
    auto *applyCsvBtn = new QPushButton(QStringLiteral("Apply 7-Ch .fan CSV"), cfgBox);
    applyCsvBtn->setObjectName(QStringLiteral("fanApplyCsvBtn"));

    cfgGrid->addWidget(loadCsvBtn, 6, 4);
    cfgGrid->addWidget(saveCsvBtn, 6, 5);
    cfgGrid->addWidget(applyCsvBtn, 6, 6);

    layout->addWidget(cfgBox);

    fanCurvePlot_ = new R9SimpleCurveWidget(page);
    fanCurvePlot_->setObjectName(QStringLiteral("fanCurvePlot"));
    fanCurvePlot_->setTitle(QStringLiteral("Fan Curve (SmartFan IV)"));
    fanCurvePlot_->setAxisLabels(QStringLiteral("Temp (C)"), QStringLiteral("Duty (%)"));
    fanCurvePlot_->setFixedBounds(0.0, 125.0, 0.0, 100.0);
    layout->addWidget(fanCurvePlot_, 1);

    connect(probeSioBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::probeFanSio);
    connect(readFanBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::readFanChannelAction);
    connect(readAllFansBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::readAllFanChannelsAction);
    connect(applyFanBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::applyFanChannelAction);
    connect(fanChannelCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &R9D04BoardVrmTuningPanel::onFanChannelComboChanged);
    connect(loadCsvBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::onLoadFanCsvClicked);
    connect(saveCsvBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::onSaveFanCsvClicked);
    connect(applyCsvBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::onApplyFanCsvClicked);

    connect(fanManualDutySpin_, QOverload<int>::of(&QSpinBox::valueChanged),
            this, &R9D04BoardVrmTuningPanel::onFanCurveInputChanged);
    for (std::size_t i = 0; i < 4u; ++i) {
        connect(fanTempSpins_[i], QOverload<int>::of(&QSpinBox::valueChanged),
                this, &R9D04BoardVrmTuningPanel::onFanCurveInputChanged);
        connect(fanPwmSpins_[i], QOverload<int>::of(&QSpinBox::valueChanged),
                this, &R9D04BoardVrmTuningPanel::onFanCurveInputChanged);
    }
    connect(fanCritTempSpin_, QOverload<int>::of(&QSpinBox::valueChanged),
            this, &R9D04BoardVrmTuningPanel::onFanCurveInputChanged);
    connect(fanCritDutySpin_, QOverload<int>::of(&QSpinBox::valueChanged),
            this, &R9D04BoardVrmTuningPanel::onFanCurveInputChanged);
    connect(fanCritDutyEnableCheck_, &QCheckBox::toggled,
            this, &R9D04BoardVrmTuningPanel::onFanCurveInputChanged);
    connect(fanStepUpTimeSpin_, QOverload<int>::of(&QSpinBox::valueChanged),
            this, &R9D04BoardVrmTuningPanel::onFanCurveInputChanged);
    connect(fanStepDownTimeSpin_, QOverload<int>::of(&QSpinBox::valueChanged),
            this, &R9D04BoardVrmTuningPanel::onFanCurveInputChanged);

    return wrapInScrollArea(page, this);
}

QWidget *R9D04BoardVrmTuningPanel::buildAdlMbTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("tabAdlMb"));
    auto *layout = new QVBoxLayout(page);

    auto *bar = new QHBoxLayout();
    adlBoardKindCombo_ = new QComboBox(page);
    adlBoardKindCombo_->setObjectName(QStringLiteral("adlBoardKindCombo"));
    adlBoardKindCombo_->addItem(QStringLiteral("MAXIMUS"), static_cast<int>(AdlBoardKind::Maximus));
    adlBoardKindCombo_->addItem(QStringLiteral("STRIX"), static_cast<int>(AdlBoardKind::Strix));
    adlBoardKindCombo_->addItem(QStringLiteral("PRIME"), static_cast<int>(AdlBoardKind::Prime));
    adlBoardKindCombo_->addItem(QStringLiteral("PRO"), static_cast<int>(AdlBoardKind::Pro));
    adlBoardKindCombo_->addItem(QStringLiteral("Unknown"), static_cast<int>(AdlBoardKind::Unknown));

    auto *readBtn = new QPushButton(QStringLiteral("Read ADL MB"), page);
    readBtn->setObjectName(QStringLiteral("adlReadBtn"));
    auto *applyVBtn = new QPushButton(QStringLiteral("Apply ADL Voltages"), page);
    applyVBtn->setObjectName(QStringLiteral("adlApplyVoltagesBtn"));
    auto *applyTBtn = new QPushButton(QStringLiteral("Apply ADL Tuning"), page);
    applyTBtn->setObjectName(QStringLiteral("adlApplyTuningBtn"));

    bar->addWidget(new QLabel(QStringLiteral("Board Family:"), page));
    bar->addWidget(adlBoardKindCombo_);
    bar->addWidget(readBtn);
    bar->addWidget(applyVBtn);
    bar->addWidget(applyTBtn);
    bar->addStretch();
    layout->addLayout(bar);

    auto *vBox = new QGroupBox(QStringLiteral("ADL MB Voltage Rails (mV)"), page);
    auto *vGrid = new QGridLayout(vBox);
    static const char *const kAdlRails[10] = {
        "VCore", "VCCIN (vrm2940)", "MC VDDQ", "VCCSFR", "VCCSTG",
        "PCH 0.82V", "PCH 1.05V", "V1P8", "TX VDDQ (Maximus)", "VDD2"
    };
    for (std::size_t i = 0; i < 10u; ++i) {
        auto *nameLbl = new QLabel(QString::fromLatin1(kAdlRails[i]), vBox);
        if (i == 8u) {
            adlTxVddqNameLabel_ = nameLbl;
        }
        adlRailReadouts_[i] = new QLabel(QStringLiteral("--"), vBox);
        adlRailReadouts_[i]->setObjectName(QStringLiteral("adlRailReadout_%1").arg(static_cast<int>(i)));
        adlRailEdits_[i] = new QLineEdit(vBox);
        adlRailEdits_[i]->setObjectName(QStringLiteral("adlRailEdit_%1").arg(static_cast<int>(i)));
        adlRailEdits_[i]->setPlaceholderText(QStringLiteral("mV (leave blank to skip)"));
        const int r = static_cast<int>(i / 2);
        const int colOff = static_cast<int>((i % 2) * 3);
        vGrid->addWidget(nameLbl, r, colOff);
        vGrid->addWidget(adlRailReadouts_[i], r, colOff + 1);
        vGrid->addWidget(adlRailEdits_[i], r, colOff + 2);
    }
    layout->addWidget(vBox);

    auto *tBox = new QGroupBox(QStringLiteral("ADL MB Loadline & OCP Tuning"), page);
    auto *tGrid = new QGridLayout(tBox);
    static const char *const kAdlTuning[4] = {
        "VCore LL", "VCCIN LL", "VCore OCP", "VCCIN OCP"
    };
    for (std::size_t i = 0; i < 4u; ++i) {
        adlTuningReadouts_[i] = new QLabel(QStringLiteral("--"), tBox);
        adlTuningReadouts_[i]->setObjectName(QStringLiteral("adlTuningReadout_%1").arg(static_cast<int>(i)));
        adlTuningEdits_[i] = new QLineEdit(tBox);
        adlTuningEdits_[i]->setObjectName(QStringLiteral("adlTuningEdit_%1").arg(static_cast<int>(i)));
        const int r = static_cast<int>(i / 2);
        const int colOff = static_cast<int>((i % 2) * 3);
        tGrid->addWidget(new QLabel(QString::fromLatin1(kAdlTuning[i]), tBox), r, colOff);
        tGrid->addWidget(adlTuningReadouts_[i], r, colOff + 1);
        tGrid->addWidget(adlTuningEdits_[i], r, colOff + 2);
    }
    layout->addWidget(tBox);
    layout->addStretch();

    connect(adlBoardKindCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &R9D04BoardVrmTuningPanel::onAdlBoardKindChanged);
    connect(readBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::readAdlMbAction);
    connect(applyVBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::applyAdlMbVoltagesAction);
    connect(applyTBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::applyAdlMbTuningAction);

    return wrapInScrollArea(page, this);
}

QWidget *R9D04BoardVrmTuningPanel::buildArlMbTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("tabArlMb"));
    auto *layout = new QVBoxLayout(page);

    auto *bar = new QHBoxLayout();
    auto *readBtn = new QPushButton(QStringLiteral("Read ARL MB"), page);
    readBtn->setObjectName(QStringLiteral("arlReadBtn"));
    auto *applyVBtn = new QPushButton(QStringLiteral("Apply ARL Voltages"), page);
    applyVBtn->setObjectName(QStringLiteral("arlApplyVoltagesBtn"));
    auto *applyTBtn = new QPushButton(QStringLiteral("Apply ARL Tuning"), page);
    applyTBtn->setObjectName(QStringLiteral("arlApplyTuningBtn"));
    bar->addWidget(readBtn);
    bar->addWidget(applyVBtn);
    bar->addWidget(applyTBtn);
    bar->addStretch();
    layout->addLayout(bar);

    auto *vBox = new QGroupBox(QStringLiteral("ARL MB Voltage Rails (mV; Safe 1.8V_SOC -> 0x20:3)"), page);
    auto *vGrid = new QGridLayout(vBox);
    static const char *const kArlRails[11] = {
        "VCore (vrm78a)", "VCCSA (vrm78b)", "VCCIO", "1.8V_CPU", "1.8V_SOC",
        "1.8V_DDR", "1.8V_Quiet", "VNNAON (vrmB7d)", "MC Volt", "1.8V_A", "0.82V"
    };
    for (std::size_t i = 0; i < 11u; ++i) {
        arlRailReadouts_[i] = new QLabel(QStringLiteral("--"), vBox);
        arlRailReadouts_[i]->setObjectName(QStringLiteral("arlRailReadout_%1").arg(static_cast<int>(i)));
        arlRailEdits_[i] = new QLineEdit(vBox);
        arlRailEdits_[i]->setObjectName(QStringLiteral("arlRailEdit_%1").arg(static_cast<int>(i)));
        arlRailEdits_[i]->setPlaceholderText(QStringLiteral("mV (leave blank to skip)"));
        const int r = static_cast<int>(i / 2);
        const int colOff = static_cast<int>((i % 2) * 3);
        vGrid->addWidget(new QLabel(QString::fromLatin1(kArlRails[i]), vBox), r, colOff);
        vGrid->addWidget(arlRailReadouts_[i], r, colOff + 1);
        vGrid->addWidget(arlRailEdits_[i], r, colOff + 2);
    }
    layout->addWidget(vBox);

    auto *tBox = new QGroupBox(QStringLiteral("ARL MB Loadline & OCP Tuning"), page);
    auto *tGrid = new QGridLayout(tBox);
    static const char *const kArlTuning[4] = {
        "VCore LL", "VCCSA LL", "VCore OCP", "VCCSA OCP"
    };
    for (std::size_t i = 0; i < 4u; ++i) {
        arlTuningReadouts_[i] = new QLabel(QStringLiteral("--"), tBox);
        arlTuningReadouts_[i]->setObjectName(QStringLiteral("arlTuningReadout_%1").arg(static_cast<int>(i)));
        arlTuningEdits_[i] = new QLineEdit(tBox);
        arlTuningEdits_[i]->setObjectName(QStringLiteral("arlTuningEdit_%1").arg(static_cast<int>(i)));
        const int r = static_cast<int>(i / 2);
        const int colOff = static_cast<int>((i % 2) * 3);
        tGrid->addWidget(new QLabel(QString::fromLatin1(kArlTuning[i]), tBox), r, colOff);
        tGrid->addWidget(arlTuningReadouts_[i], r, colOff + 1);
        tGrid->addWidget(arlTuningEdits_[i], r, colOff + 2);
    }
    layout->addWidget(tBox);
    layout->addStretch();

    connect(readBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::readArlMbAction);
    connect(applyVBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::applyArlMbVoltagesAction);
    connect(applyTBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::applyArlMbTuningAction);

    return wrapInScrollArea(page, this);
}

QWidget *R9D04BoardVrmTuningPanel::buildNvlMbTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("tabNvlMb"));
    auto *layout = new QVBoxLayout(page);

    auto *probeBox = new QGroupBox(QStringLiteral("NVL MB Probe & Capabilities (0x8469 Hide-Quiet Guard)"), page);
    auto *pGrid = new QGridLayout(probeBox);

    nvlCheckVrmSpin_ = new QSpinBox(probeBox);
    nvlCheckVrmSpin_->setObjectName(QStringLiteral("nvlCheckVrmSpin"));
    nvlCheckVrmSpin_->setRange(0, 255);
    nvlCheckVrmSpin_->setValue(0x15);
    nvlMaximusCheck_ = new QCheckBox(QStringLiteral("MAXIMUS"), probeBox);
    nvlMaximusCheck_->setObjectName(QStringLiteral("nvlMaximusCheck"));
    nvlMaximusCheck_->setChecked(true);
    nvlMultiRailCheck_ = new QCheckBox(QStringLiteral("Secondary Multi-Rail"), probeBox);
    nvlMultiRailCheck_->setObjectName(QStringLiteral("nvlMultiRailCheck"));
    nvlVzedcModeCheck_ = new QCheckBox(QStringLiteral("VZEDC Mode (nvl_mb2 / MB_SMB, 11-row .vro)"), probeBox);
    nvlVzedcModeCheck_->setObjectName(QStringLiteral("nvlVzedcModeCheck"));

    auto *probeBtn = new QPushButton(QStringLiteral("Probe Capabilities"), probeBox);
    probeBtn->setObjectName(QStringLiteral("nvlProbeBtn"));
    auto *readSocBtn = new QPushButton(QStringLiteral("Read Cascaded 1.8V_SOC"), probeBox);
    readSocBtn->setObjectName(QStringLiteral("nvlReadSocBtn"));

    nvlProbeStatusLabel_ = new QLabel(QStringLiteral("Not probed"), probeBox);
    nvlProbeStatusLabel_->setObjectName(QStringLiteral("nvlProbeStatusLabel"));
    nvlCascaded1v8SocLabel_ = new QLabel(QStringLiteral("--"), probeBox);
    nvlCascaded1v8SocLabel_->setObjectName(QStringLiteral("nvlCascaded1v8SocLabel"));

    pGrid->addWidget(new QLabel(QStringLiteral("checkVrm Code:"), probeBox), 0, 0);
    pGrid->addWidget(nvlCheckVrmSpin_, 0, 1);
    pGrid->addWidget(nvlMaximusCheck_, 0, 2);
    pGrid->addWidget(nvlMultiRailCheck_, 0, 3);
    pGrid->addWidget(probeBtn, 0, 4);
    pGrid->addWidget(readSocBtn, 0, 5);
    pGrid->addWidget(nvlVzedcModeCheck_, 1, 0, 1, 6);
    pGrid->addWidget(new QLabel(QStringLiteral("Probe Status:"), probeBox), 2, 0);
    pGrid->addWidget(nvlProbeStatusLabel_, 2, 1, 1, 3);
    pGrid->addWidget(new QLabel(QStringLiteral("Cascaded 1.8V_SOC:"), probeBox), 2, 4);
    pGrid->addWidget(nvlCascaded1v8SocLabel_, 2, 5);
    layout->addWidget(probeBox);

    auto *vBox = new QGroupBox(QStringLiteral("NVL MB 14 Voltage Rails (mV)"), page);
    auto *vGrid = new QGridLayout(vBox);
    static const char *const kNvlRails[14] = {
        "VCore (SVID 0x33)", "GT", "VCCSA", "VCCIO_Quiet", "VCCIO",
        "1.8V_CPU", "1.8V_SOC (Cascaded)", "1.8V_Quiet", "VNNAON", "VNN_Quiet",
        "MC Volt", "1.8V_A", "0.85V", "1.25V"
    };
    for (std::size_t i = 0; i < 14u; ++i) {
        auto *nameLbl = new QLabel(QString::fromLatin1(kNvlRails[i]), vBox);
        auto *valLbl = new QLabel(QStringLiteral("--"), vBox);
        nvlRailEdits_[i] = new QLineEdit(vBox);
        nvlRailEdits_[i]->setObjectName(QStringLiteral("nvlRailEdit_%1").arg(static_cast<int>(i)));
        nvlRailEdits_[i]->setPlaceholderText(QStringLiteral("mV"));
        if (i == 3u) {
            nvlVccioQuietNameLabel_ = nameLbl;
            nvlVccioQuietValLabel_ = valLbl;
            nameLbl->setObjectName(QStringLiteral("label_37"));
            valLbl->setObjectName(QStringLiteral("label_38"));
            nvlRailEdits_[i]->setObjectName(QStringLiteral("lineEdit_18"));
        } else if (i == 9u) {
            nvlVnnQuietNameLabel_ = nameLbl;
            nvlVnnQuietValLabel_ = valLbl;
            nameLbl->setObjectName(QStringLiteral("label_24"));
            valLbl->setObjectName(QStringLiteral("label_25"));
            nvlRailEdits_[i]->setObjectName(QStringLiteral("lineEdit_12"));
        }
        const int r = static_cast<int>(i / 2);
        const int colOff = static_cast<int>((i % 2) * 3);
        vGrid->addWidget(nameLbl, r, colOff);
        vGrid->addWidget(valLbl, r, colOff + 1);
        vGrid->addWidget(nvlRailEdits_[i], r, colOff + 2);
    }
    auto *applyVBtn = new QPushButton(QStringLiteral("Apply NVL Voltages"), vBox);
    applyVBtn->setObjectName(QStringLiteral("nvlApplyVoltagesBtn"));
    auto *saveVroBtn = new QPushButton(QStringLiteral("Save 14-Row .vro"), vBox);
    saveVroBtn->setObjectName(QStringLiteral("nvlSaveVroBtn"));
    auto *loadVroBtn = new QPushButton(QStringLiteral("Load & Apply .vro"), vBox);
    loadVroBtn->setObjectName(QStringLiteral("nvlLoadVroBtn"));
    vGrid->addWidget(applyVBtn, 7, 0, 1, 2);
    vGrid->addWidget(saveVroBtn, 7, 2, 1, 2);
    vGrid->addWidget(loadVroBtn, 7, 4, 1, 2);
    layout->addWidget(vBox);

    auto *tBox = new QGroupBox(QStringLiteral("NVL MB Tuning & VLimits"), page);
    auto *tGrid = new QGridLayout(tBox);
    static const char *const kNvlTuning[5] = {
        "VCore Offset (mV)", "VCore LL", "VCCSA LL", "VCore OCP", "VCCSA OCP"
    };
    for (std::size_t i = 0; i < 5u; ++i) {
        nvlTuningEdits_[i] = new QLineEdit(tBox);
        nvlTuningEdits_[i]->setObjectName(QStringLiteral("nvlTuningEdit_%1").arg(static_cast<int>(i)));
        tGrid->addWidget(new QLabel(QString::fromLatin1(kNvlTuning[i]), tBox),
                         static_cast<int>(i / 3), static_cast<int>((i % 3) * 2));
        tGrid->addWidget(nvlTuningEdits_[i],
                         static_cast<int>(i / 3), static_cast<int>((i % 3) * 2 + 1));
    }
    auto *applyTBtn = new QPushButton(QStringLiteral("Apply NVL Tuning"), tBox);
    applyTBtn->setObjectName(QStringLiteral("nvlApplyTuningBtn"));
    tGrid->addWidget(applyTBtn, 1, 4, 1, 2);

    nvlVMaxEdit_ = new QLineEdit(tBox);
    nvlVMaxEdit_->setObjectName(QStringLiteral("nvlVMaxEdit"));
    nvlVMinEdit_ = new QLineEdit(tBox);
    nvlVMinEdit_->setObjectName(QStringLiteral("nvlVMinEdit"));
    auto *applyLimBtn = new QPushButton(QStringLiteral("Apply VMax / VMin"), tBox);
    applyLimBtn->setObjectName(QStringLiteral("nvlApplyVLimitsBtn"));
    tGrid->addWidget(new QLabel(QStringLiteral("VMax (mV):"), tBox), 2, 0);
    tGrid->addWidget(nvlVMaxEdit_, 2, 1);
    tGrid->addWidget(new QLabel(QStringLiteral("VMin (mV):"), tBox), 2, 2);
    tGrid->addWidget(nvlVMinEdit_, 2, 3);
    tGrid->addWidget(applyLimBtn, 2, 4, 1, 2);
    layout->addWidget(tBox);

    // Companion NVL Tuners & NVL VRM Module (vrm1356)
    auto *compBox = new QGroupBox(QStringLiteral("NVL Tuners & NVL VRM Module (vrm1356)"), page);
    auto *cGrid = new QGridLayout(compBox);

    nvlTunerCuDie1Check_ = new QCheckBox(QStringLiteral("CU Die1"), compBox);
    nvlTunerCuDie0Check_ = new QCheckBox(QStringLiteral("CU Die0"), compBox);
    nvlTunerHubDieCheck_ = new QCheckBox(QStringLiteral("Hub Die"), compBox);
    nvlTunerLn2Check_ = new QCheckBox(QStringLiteral("LN2 Ctl2"), compBox);
    nvlTunerCuDie0BoostSpin_ = new QSpinBox(compBox);
    nvlTunerCuDie0BoostSpin_->setRange(-127, 127);
    nvlTunerHubDieBoostSpin_ = new QSpinBox(compBox);
    nvlTunerHubDieBoostSpin_->setRange(-127, 127);
    nvlTunerCuDie1BoostSpin_ = new QSpinBox(compBox);
    nvlTunerCuDie1BoostSpin_->setRange(-127, 127);

    auto *rdTunerBtn = new QPushButton(QStringLiteral("Read NVL Tuners"), compBox);
    rdTunerBtn->setObjectName(QStringLiteral("nvlTunersReadBtn"));
    auto *apTunerBtn = new QPushButton(QStringLiteral("Apply NVL Tuners"), compBox);
    apTunerBtn->setObjectName(QStringLiteral("nvlTunersApplyBtn"));

    nvlModVMinSpin_ = new QSpinBox(compBox);
    nvlModVMinSpin_->setRange(0, 65535);
    nvlModVMaxSpin_ = new QSpinBox(compBox);
    nvlModVMaxSpin_->setRange(0, 65535);
    nvlModGamerLlSpin_ = new QDoubleSpinBox(compBox);
    nvlModGamerLlSpin_->setRange(0.0, 100.0);
    nvlModGamerLlSpin_->setDecimals(3);
    nvlModIoutScaleSpin_ = new QSpinBox(compBox);
    nvlModIoutScaleSpin_->setRange(0, 3);
    nvlModTempScaleSpin_ = new QSpinBox(compBox);
    nvlModTempScaleSpin_->setRange(0, 1);
    nvlModSlewUpSpin_ = new QSpinBox(compBox);
    nvlModSlewUpSpin_->setRange(0, 15);
    nvlModSlewDownSpin_ = new QSpinBox(compBox);
    nvlModSlewDownSpin_->setRange(0, 15);

    auto *rdModBtn = new QPushButton(QStringLiteral("Read VRM1356 Module"), compBox);
    rdModBtn->setObjectName(QStringLiteral("nvlVrmModuleReadBtn"));
    auto *apModBtn = new QPushButton(QStringLiteral("Apply VRM1356 Module"), compBox);
    apModBtn->setObjectName(QStringLiteral("nvlVrmModuleApplyBtn"));

    cGrid->addWidget(nvlTunerCuDie1Check_, 0, 0);
    cGrid->addWidget(nvlTunerCuDie0Check_, 0, 1);
    cGrid->addWidget(nvlTunerHubDieCheck_, 0, 2);
    cGrid->addWidget(nvlTunerLn2Check_, 0, 3);
    cGrid->addWidget(rdTunerBtn, 0, 4);
    cGrid->addWidget(apTunerBtn, 0, 5);

    cGrid->addWidget(new QLabel(QStringLiteral("Die0/Hub/Die1 VBoost:"), compBox), 1, 0);
    cGrid->addWidget(nvlTunerCuDie0BoostSpin_, 1, 1);
    cGrid->addWidget(nvlTunerHubDieBoostSpin_, 1, 2);
    cGrid->addWidget(nvlTunerCuDie1BoostSpin_, 1, 3);

    cGrid->addWidget(new QLabel(QStringLiteral("Mod VMin / VMax:"), compBox), 2, 0);
    cGrid->addWidget(nvlModVMinSpin_, 2, 1);
    cGrid->addWidget(nvlModVMaxSpin_, 2, 2);
    cGrid->addWidget(new QLabel(QStringLiteral("Gamer LL (mOhm):"), compBox), 2, 3);
    cGrid->addWidget(nvlModGamerLlSpin_, 2, 4);

    cGrid->addWidget(new QLabel(QStringLiteral("Iout/Temp Scale:"), compBox), 3, 0);
    cGrid->addWidget(nvlModIoutScaleSpin_, 3, 1);
    cGrid->addWidget(nvlModTempScaleSpin_, 3, 2);
    cGrid->addWidget(new QLabel(QStringLiteral("Slew Up / Down:"), compBox), 3, 3);
    cGrid->addWidget(nvlModSlewUpSpin_, 3, 4);
    cGrid->addWidget(nvlModSlewDownSpin_, 3, 5);
    cGrid->addWidget(rdModBtn, 4, 0, 1, 3);
    cGrid->addWidget(apModBtn, 4, 3, 1, 3);
    layout->addWidget(compBox);
    layout->addStretch();

    connect(nvlVzedcModeCheck_, &QCheckBox::toggled, this, &R9D04BoardVrmTuningPanel::onNvlVzedcModeToggled);
    connect(probeBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::probeNvlMbAction);
    connect(readSocBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::readNvlCascaded1v8SocAction);
    connect(applyVBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::applyNvlMbVoltagesAction);
    connect(applyTBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::applyNvlMbTuningAction);
    connect(applyLimBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::applyNvlMbVLimitsAction);
    connect(saveVroBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::onSaveNvlVroClicked);
    connect(loadVroBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::onLoadNvlVroClicked);
    connect(rdTunerBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::readNvlTunersAction);
    connect(apTunerBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::applyNvlTunersAction);
    connect(rdModBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::readNvlVrmModuleAction);
    connect(apModBtn, &QPushButton::clicked, this, &R9D04BoardVrmTuningPanel::applyNvlVrmModuleAction);

    return wrapInScrollArea(page, this);
}

QWidget *R9D04BoardVrmTuningPanel::buildOfflineCaptureTab() {
    auto *page = new QWidget(this);
    page->setObjectName(QStringLiteral("tabOfflineCapture"));
    auto *layout = new QVBoxLayout(page);

    captureMetaLabel_ = new QLabel(QStringLiteral("No offline capture loaded."), page);
    captureMetaLabel_->setObjectName(QStringLiteral("d04CaptureMetaLabel"));
    captureMetaLabel_->setWordWrap(true);
    layout->addWidget(captureMetaLabel_);

    captureTable_ = new QTableWidget(0, 5, page);
    captureTable_->setObjectName(QStringLiteral("d04CaptureTable"));
    QStringList headers;
    headers << QStringLiteral("Control")
            << QStringLiteral("Label")
            << QStringLiteral("Raw")
            << QStringLiteral("Display")
            << QStringLiteral("Visible");
    captureTable_->setHorizontalHeaderLabels(headers);
    captureTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    captureTable_->horizontalHeader()->setStretchLastSection(true);
    layout->addWidget(captureTable_, 1);

    return page;
}

// ---------------------------------------------------------------------------
// 1. asusvrm Actions
// ---------------------------------------------------------------------------

bool R9D04BoardVrmTuningPanel::initAndReadAsusVrm() {
    if (!asusAmdUserOverridden_ && isAmdHostFromContext()) {
        const bool prevAmdBlock = asusAmdCheck_->blockSignals(true);
        asusAmdCheck_->setChecked(true);
        asusAmdCheck_->blockSignals(prevAmdBlock);
    }

    if (!asusVrmCodeUserOverridden_ && !asusAutoProbed_ && !overrideVrms_[0] &&
        ctx_.transports.ec && ctx_.transports.ecSmbus) {
        R8VrmProbeContext pctx;
        pctx.isAmd = asusAmdCheck_->isChecked();
        pctx.isNvl = !pctx.isAmd;
        pctx.motherboardProduct = asusMoboEdit_->text().toStdString();
        const R8VrmCheckResult chk = checkVrm(
            *ctx_.transports.ec,
            *ctx_.transports.ecSmbus,
            pctx,
            ctx_.transports.ecPort.get());
        if (chk.error != 0) {
            setStatus(QStringLiteral("asusvrm auto-probe VRM failed (err=%1, resumeErr=%2).")
                          .arg(chk.error)
                          .arg(chk.resumeError),
                      true);
            return false;
        }
        if (chk.vrmCode == 0u) {
            setStatus(QStringLiteral("asusvrm auto-probe missed (checkVrm()==0, -ENODEV); enter checkVrm Code manually to override."),
                      true);
            return false;
        }
        const bool prevCodeBlock = asusVrmCodeSpin_->blockSignals(true);
        asusVrmCodeSpin_->setValue(static_cast<int>(chk.vrmCode));
        asusVrmCodeSpin_->blockSignals(prevCodeBlock);
        asusAutoProbed_ = true;
    }

    if (!overrideVrms_[0] && asusVrmCodeSpin_->value() == 0x17) {
        if (!requireIntelLiveHost(QStringLiteral("asusvrm Vrm3701"))) return false;
    }

    S02aStatus st = asusVrmCtrl_.init(asusVrmCodeSpin_->value(),
                                      asusMoboEdit_->text().toStdString(),
                                      asusAmdCheck_->isChecked(),
                                      asusAywOcCheck_->isChecked(),
                                      S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("asusvrm init failed"), st), true);
        return false;
    }

    const AsusVrmInitState &istate = asusVrmCtrl_.state();
    asusResolvedCodeLabel_->setText(QStringLiteral("0x%1").arg(QString::number(istate.vrmCode, 16)));
    if (asusZenithGroup_) {
        asusZenithGroup_->setVisible(istate.zenithControlsVisible);
    }

    std::shared_ptr<R8VrmController> vrm = resolveController(
        0,
        resolveAsusVrmFallbackType(istate.vrmCode),
        (istate.vrmCode > 0 && istate.vrmCode <= 0xff)
            ? static_cast<std::uint8_t>(istate.vrmCode)
            : 0u);

    double vcoreMv = 0.0;
    st = asusVrmCtrl_.readVcoreMv(ctx_.transports.ec.get(), vrm.get(), vcoreMv);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("asusvrm readVcore failed"), st), true);
        return false;
    }
    asusVcoreReadout_->setText(QString::fromStdString(boardQtNumber(vcoreMv)) + QStringLiteral(" mV"));

    if (istate.zenithControlsVisible && ctx_.transports.ecSmbus) {
        int abMv = 0;
        int cdMv = 0;
        const S02aStatus sAb = Vrm1103::readVoltageMv(*ctx_.transports.ecSmbus, Vrm1103::kAddrDramAb, abMv);
        const S02aStatus sCd = Vrm1103::readVoltageMv(*ctx_.transports.ecSmbus, Vrm1103::kAddrDramCd, cdMv);
        if (sAb.error == 0) asusDramAbReadout_->setText(QStringLiteral("%1 mV").arg(abMv));
        if (sCd.error == 0) asusDramCdReadout_->setText(QStringLiteral("%1 mV").arg(cdMv));
    }

    setStatus(QStringLiteral("asusvrm initialized (code=0x%1) and read VCore=%2 mV.")
                  .arg(QString::number(istate.vrmCode, 16))
                  .arg(QString::fromStdString(boardQtNumber(vcoreMv))),
              false);
    return true;
}

bool R9D04BoardVrmTuningPanel::applyAsusVrmVcore() {
    double targetMv = 0.0;
    if (!parseStrictDoubleField(asusVcoreEdit_->text(), 0.0, 5000.0, targetMv)) {
        setStatus(QStringLiteral("asusvrm apply VCore failed: enter a valid finite mV value."), true);
        return false;
    }
    if (asusVrmCtrl_.state().vrmCode == 0) {
        const S02aStatus initSt = asusVrmCtrl_.init(asusVrmCodeSpin_->value(),
                                                    asusMoboEdit_->text().toStdString(),
                                                    asusAmdCheck_->isChecked(),
                                                    asusAywOcCheck_->isChecked(),
                                                    S02aExecMode::SafeHardwareWrite);
        if (initSt.error != 0) {
            setStatus(formatS02aError(QStringLiteral("asusvrm init failed"), initSt), true);
            return false;
        }
    }
    const AsusVrmInitState &istate = asusVrmCtrl_.state();
    std::shared_ptr<R8VrmController> vrm = resolveController(
        0,
        resolveAsusVrmFallbackType(istate.vrmCode),
        (istate.vrmCode > 0 && istate.vrmCode <= 0xff)
            ? static_cast<std::uint8_t>(istate.vrmCode)
            : 0u);
    const bool needsEc = (istate.vrmCode == 1 && !istate.isMaximus) || (istate.vrmCode == 2);
    if ((needsEc && !ctx_.transports.ec) || (!needsEc && !vrm)) {
        setStatus(QStringLiteral("asusvrm apply VCore failed: missing live VRM/EC transport (-ENODEV)."), true);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm ASUS VRM VCore Write"),
                      QStringLiteral("Write VCore target %1 mV to ASUS VRM (code 0x%2)?")
                          .arg(QString::fromStdString(boardQtNumber(targetMv)))
                          .arg(QString::number(istate.vrmCode, 16)))) {
        return false;
    }
    if (!overrideVrms_[0] && istate.vrmCode == 0x17) {
        if (!requireIntelLiveHost(QStringLiteral("asusvrm Vrm3701 write"))) return false;
    }
    const S02aStatus st = asusVrmCtrl_.writeVcoreMv(ctx_.transports.ec.get(), vrm.get(), targetMv);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("asusvrm writeVcore failed"), st), true);
        return false;
    }
    asusVcoreReadout_->setText(QString::fromStdString(boardQtNumber(targetMv)) + QStringLiteral(" mV"));
    setStatus(QStringLiteral("Applied asusvrm VCore=%1 mV.").arg(QString::fromStdString(boardQtNumber(targetMv))), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::applyAsusVrmLoadline() {
    const QString text = asusLoadlineEdit_->text().trimmed();
    if (text.isEmpty()) {
        setStatus(QStringLiteral("asusvrm loadline: Nothing to set!"), true);
        return false;
    }
    int lvl = 0;
    if (!parseStrictIntField(text, 0, 65535, lvl)) {
        setStatus(QStringLiteral("asusvrm loadline: Invalid integer '%1'.").arg(text), true);
        return false;
    }
    const int activeCode = (asusVrmCtrl_.state().vrmCode != 0)
        ? asusVrmCtrl_.state().vrmCode
        : asusVrmCodeSpin_->value();
    std::shared_ptr<R8VrmController> vrm = resolveController(
        0,
        resolveAsusVrmFallbackType(activeCode),
        (activeCode > 0 && activeCode <= 0xff)
            ? static_cast<std::uint8_t>(activeCode)
            : 0u);
    if (!vrm) {
        setStatus(QStringLiteral("asusvrm loadline failed: missing live VRM controller (-ENODEV)."), true);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm ASUS VRM Loadline Write"),
                      QStringLiteral("Apply VRM Loadline level %1?").arg(lvl))) {
        return false;
    }
    if (!overrideVrms_[0] && activeCode == 0x17) {
        if (!requireIntelLiveHost(QStringLiteral("asusvrm Vrm3701 loadline"))) return false;
    }
    const S02aStatus st = asusVrmCtrl_.applyLoadline(vrm.get(), text.toStdString());
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("asusvrm applyLoadline failed"), st), true);
        return false;
    }
    setStatus(QStringLiteral("Applied asusvrm Loadline=%1.").arg(lvl), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::disableAsusVrmOcp() {
    const int activeCode = (asusVrmCtrl_.state().vrmCode != 0)
        ? asusVrmCtrl_.state().vrmCode
        : asusVrmCodeSpin_->value();
    std::shared_ptr<R8VrmController> vrm = resolveController(
        0,
        resolveAsusVrmFallbackType(activeCode),
        (activeCode > 0 && activeCode <= 0xff)
            ? static_cast<std::uint8_t>(activeCode)
            : 0u);
    if (!vrm) {
        setStatus(QStringLiteral("asusvrm disable OCP failed: missing live VRM controller (-ENODEV)."), true);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm Disable VRM OCP"),
                      QStringLiteral("Disable Over-Current Protection (OCP) on primary VRM?"))) {
        return false;
    }
    if (!overrideVrms_[0] && activeCode == 0x17) {
        if (!requireIntelLiveHost(QStringLiteral("asusvrm Vrm3701 disable OCP"))) return false;
    }
    const S02aStatus st = asusVrmCtrl_.disableOcp(vrm.get());
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("asusvrm disableOcp failed"), st), true);
        return false;
    }
    setStatus(QStringLiteral("Disabled primary VRM OCP."), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::applyAsusVrmZenithDramAb() {
    int mv = 0;
    if (!parseStrictIntField(asusDramAbEdit_->text(), 245, 2220, mv)) {
        setStatus(QStringLiteral("Zenith DRAM AB voltage must be an integer in [245, 2220] mV."), true);
        return false;
    }
    if (!ctx_.transports.ecSmbus) {
        setStatus(QStringLiteral("Zenith DRAM AB failed: missing EC-SMBus transport (-ENODEV)."), true);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm Zenith DRAM AB Write"),
                      QStringLiteral("Write %1 mV to vrm1103 DRAM AB (0x74)?").arg(mv))) {
        return false;
    }
    const S02aStatus st = asusVrmCtrl_.applyZenithDramAb(
        *ctx_.transports.ecSmbus, mv, S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("Zenith DRAM AB write failed"), st), true);
        return false;
    }
    asusDramAbReadout_->setText(QStringLiteral("%1 mV").arg(mv));
    setStatus(QStringLiteral("Applied Zenith DRAM AB=%1 mV.").arg(mv), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::applyAsusVrmZenithDramCd() {
    int mv = 0;
    if (!parseStrictIntField(asusDramCdEdit_->text(), 245, 2220, mv)) {
        setStatus(QStringLiteral("Zenith DRAM CD voltage must be an integer in [245, 2220] mV."), true);
        return false;
    }
    if (!ctx_.transports.ecSmbus) {
        setStatus(QStringLiteral("Zenith DRAM CD failed: missing EC-SMBus transport (-ENODEV)."), true);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm Zenith DRAM CD Write"),
                      QStringLiteral("Write %1 mV to vrm1103 DRAM CD (0x76)?").arg(mv))) {
        return false;
    }
    const S02aStatus st = asusVrmCtrl_.applyZenithDramCd(
        *ctx_.transports.ecSmbus, mv, S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("Zenith DRAM CD write failed"), st), true);
        return false;
    }
    asusDramCdReadout_->setText(QStringLiteral("%1 mV").arg(mv));
    setStatus(QStringLiteral("Applied Zenith DRAM CD=%1 mV.").arg(mv), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::maxAsusVrmZenithOcp() {
    if (!ctx_.transports.ecSmbus) {
        setStatus(QStringLiteral("Zenith Max ABCD OCP failed: missing EC-SMBus transport (-ENODEV)."), true);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm Zenith Max ABCD OCP"),
                      QStringLiteral("Disable OCP on vrm1103 DRAM AB (0x74) and DRAM CD (0x76)?"))) {
        return false;
    }
    const S02aStatus st = asusVrmCtrl_.maxZenithAbcdOcp(*ctx_.transports.ecSmbus);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("Zenith Max ABCD OCP failed"), st), true);
        return false;
    }
    setStatus(QStringLiteral("Disabled OCP on Zenith DRAM AB and CD."), false);
    return true;
}

// ---------------------------------------------------------------------------
// 2. vclamp Actions
// ---------------------------------------------------------------------------

void R9D04BoardVrmTuningPanel::onVClampModeToggled() {
    const bool isArl3 = vclampArl3Check_ && vclampArl3Check_->isChecked();
    const bool isAmd = vclampAmdCheck_ && vclampAmdCheck_->isChecked();
    const bool showCo = (!isArl3 && isAmd);
    if (vclampCoMitigatorLabel_) vclampCoMitigatorLabel_->setVisible(showCo);
    if (vclampCoMitigatorEdit_) vclampCoMitigatorEdit_->setVisible(showCo);
    if (vclampStaticEnableCheck_) vclampStaticEnableCheck_->setEnabled(!isArl3);
    if (vclampBank1BaseCombo_) vclampBank1BaseCombo_->setEnabled(!isArl3);
}

void R9D04BoardVrmTuningPanel::onVClampCurveInputChanged() {
    updateVClampCurvePlot();
}

void R9D04BoardVrmTuningPanel::updateVClampCurvePlot() {
    if (!vclampCurvePlot_) return;
    const double ceilLow = vclampCeilLowSpin_->value();
    const double ceilHigh = vclampCeilHighSpin_->value();
    const std::uint8_t ceilCold = static_cast<std::uint8_t>(vclampCeilColdSpin_->value());
    const std::uint8_t ceilHot = static_cast<std::uint8_t>(vclampCeilHotSpin_->value());
    const double floorLow = vclampFloorLowSpin_->value();
    const double floorHigh = vclampFloorHighSpin_->value();
    const std::uint8_t floorCold = static_cast<std::uint8_t>(vclampFloorColdSpin_->value());
    const std::uint8_t floorHot = static_cast<std::uint8_t>(vclampFloorHotSpin_->value());

    std::vector<double> temps;
    temps.push_back(0.0);
    temps.push_back(static_cast<double>(ceilCold));
    temps.push_back(static_cast<double>(ceilHot));
    temps.push_back(static_cast<double>(floorCold));
    temps.push_back(static_cast<double>(floorHot));
    temps.push_back(100.0);
    std::sort(temps.begin(), temps.end());
    temps.erase(std::unique(temps.begin(), temps.end()), temps.end());

    R9SimpleCurveWidget::Series ceilSeries(QStringLiteral("Ceiling (mV)"), QColor(0xef, 0x53, 0x50));
    R9SimpleCurveWidget::Series floorSeries(QStringLiteral("Floor (mV)"), QColor(0x4f, 0xc3, 0xf7));
    for (std::size_t i = 0; i < temps.size(); ++i) {
        const double t = temps[i];
        ceilSeries.points.push_back(QPointF(t, interpolateVClampMv(t, ceilCold, ceilHot, ceilLow, ceilHigh)));
        floorSeries.points.push_back(QPointF(t, interpolateVClampMv(t, floorCold, floorHot, floorLow, floorHigh)));
    }
    QVector<R9SimpleCurveWidget::Series> all;
    all.push_back(ceilSeries);
    all.push_back(floorSeries);
    vclampCurvePlot_->setAutoBounds(true);
    vclampCurvePlot_->setSeries(all);
}

bool R9D04BoardVrmTuningPanel::readVClamp() {
    if (!ctx_.transports.ec) {
        setStatus(QStringLiteral("vclamp read failed: no live EC transport bound (-ENODEV)."), true);
        return false;
    }
    autoDetectVClampHostIfNeeded();
    const bool isArl3 = vclampArl3Check_->isChecked();
    const bool isAmd = vclampAmdCheck_->isChecked();
    const std::uint8_t bank1Base = static_cast<std::uint8_t>(vclampBank1BaseCombo_->currentData().toInt());

    VClampStaticConfig sc;
    S02aStatus st = readVClampStatic(*ctx_.transports.ec, isAmd, isArl3, sc);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("readVClampStatic failed"), st), true);
        return false;
    }

    VClampDynamicConfig dc;
    st = readVClampDynamic(*ctx_.transports.ec, isArl3, bank1Base, dc);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("readVClampDynamic failed"), st), true);
        return false;
    }

    vclampVMinEdit_->setText(QString::fromStdString(boardQtNumber(sc.vminMv)));
    vclampVMaxEdit_->setText(QString::fromStdString(boardQtNumber(sc.vmaxMv)));
    if (sc.hasCoMitigator) {
        vclampCoMitigatorEdit_->setText(QString::fromStdString(boardQtNumber(sc.coMitigatorMv)));
    }
    vclampStaticEnableCheck_->setChecked(sc.enableStatic);

    vclampCeilLowSpin_->setValue(dc.ceilLowMv);
    vclampCeilHighSpin_->setValue(dc.ceilHighMv);
    vclampCeilColdSpin_->setValue(dc.ceilColdC);
    vclampCeilHotSpin_->setValue(dc.ceilHotC);
    vclampFloorLowSpin_->setValue(dc.floorLowMv);
    vclampFloorHighSpin_->setValue(dc.floorHighMv);
    vclampFloorColdSpin_->setValue(dc.floorColdC);
    vclampFloorHotSpin_->setValue(dc.floorHotC);
    vclampDynamicEnableCheck_->setChecked(dc.enableDynamic);
    updateVClampCurvePlot();

    setStatus(QStringLiteral("Read %1 static & dynamic clamp from EC.")
                  .arg(isArl3 ? QStringLiteral("v_clamp3") : QStringLiteral("v_clamp2")),
              false);
    return true;
}

bool R9D04BoardVrmTuningPanel::readVClampLiveTemp() {
    if (!ctx_.transports.lowLevel) {
        setStatus(QStringLiteral("Read VClamp temp failed: no live low-level bus bound (-ENODEV)."), true);
        return false;
    }
    autoDetectVClampHostIfNeeded();
    int tempC = 0;
    S02aStatus st;
    if (vclampAmdCheck_->isChecked()) {
        std::uint16_t port = 0;
        if (!parsePortU16(fanHwmPortEdit_->text(), port)) {
            setStatus(QStringLiteral("Invalid HWM index port for AMD TSI0 temp read."), true);
            return false;
        }
        st = readAmdTsi0TempC(*ctx_.transports.lowLevel, port, tempC, S02aExecMode::SafeHardwareWrite);
    } else {
        st = readIntelPkgTempC(*ctx_.transports.lowLevel, ctx_.initialCpu, tempC);
    }
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("VClamp live temp read failed"), st), true);
        return false;
    }
    const double ceilMv = interpolateVClampMv(
        static_cast<double>(tempC),
        static_cast<std::uint8_t>(vclampCeilColdSpin_->value()),
        static_cast<std::uint8_t>(vclampCeilHotSpin_->value()),
        vclampCeilLowSpin_->value(),
        vclampCeilHighSpin_->value());
    const double floorMv = interpolateVClampMv(
        static_cast<double>(tempC),
        static_cast<std::uint8_t>(vclampFloorColdSpin_->value()),
        static_cast<std::uint8_t>(vclampFloorHotSpin_->value()),
        vclampFloorLowSpin_->value(),
        vclampFloorHighSpin_->value());
    vclampTempPreviewLabel_->setText(
        QStringLiteral("Temp: %1 C | Floor: %2 mV | Ceil: %3 mV")
            .arg(tempC)
            .arg(QString::fromStdString(boardQtNumber(floorMv)))
            .arg(QString::fromStdString(boardQtNumber(ceilMv))));
    setStatus(QStringLiteral("Read live temperature %1 C for VClamp preview.").arg(tempC), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::applyVClampStaticAction() {
    if (!ctx_.transports.ec) {
        setStatus(QStringLiteral("Apply static VClamp failed: no live EC transport bound (-ENODEV)."), true);
        return false;
    }
    autoDetectVClampHostIfNeeded();
    const bool isArl3 = vclampArl3Check_->isChecked();
    const bool isAmd = vclampAmdCheck_->isChecked();

    if (isArl3) {
        const QString vminTxt = vclampVMinEdit_->text().trimmed();
        const QString vmaxTxt = vclampVMaxEdit_->text().trimmed();
        if (vminTxt.isEmpty() && vmaxTxt.isEmpty()) {
            setStatus(QStringLiteral("v_clamp3 static apply: Nothing to Write!"), true);
            return false;
        }
        double dummy = 0.0;
        if (!vminTxt.isEmpty() && !parseStrictDoubleField(vminTxt, 0.0, 16383.75, dummy)) {
            setStatus(QStringLiteral("Invalid v_clamp3 VMin value '%1'.").arg(vminTxt), true);
            return false;
        }
        if (!vmaxTxt.isEmpty() && !parseStrictDoubleField(vmaxTxt, 0.0, 16383.75, dummy)) {
            setStatus(QStringLiteral("Invalid v_clamp3 VMax value '%1'.").arg(vmaxTxt), true);
            return false;
        }
        if (!confirmWrite(QStringLiteral("Confirm ARL v_clamp3 Static Write"),
                          QStringLiteral("Write v_clamp3 static limits (VMin='%1', VMax='%2') to EC Bank 1?")
                              .arg(vminTxt, vmaxTxt))) {
            return false;
        }
        const S02aStatus st = applyVClamp3StaticEdits(
            *ctx_.transports.ec,
            vminTxt.toStdString(),
            vmaxTxt.toStdString(),
            std::string(),
            S02aExecMode::SafeHardwareWrite);
        if (st.error != 0) {
            setStatus(formatS02aError(QStringLiteral("v_clamp3 static apply failed"), st), true);
            return false;
        }
        setStatus(QStringLiteral("Applied ARL v_clamp3 static limits."), false);
        return true;
    }

    VClampStaticConfig cfg;
    cfg.isAmd = isAmd;
    cfg.isArlVClamp3 = false;
    cfg.enableStatic = vclampStaticEnableCheck_->isChecked();

    QString err;
    if (!parseOptionalDoubleEdit(vclampVMinEdit_, 0.0, 65535.0 * 6.25, cfg.hasVMin, cfg.vminMv, err, "VMin") ||
        !parseOptionalDoubleEdit(vclampVMaxEdit_, 0.0, 65535.0 * 6.25, cfg.hasVMax, cfg.vmaxMv, err, "VMax")) {
        setStatus(err, true);
        return false;
    }
    if (isAmd && !parseOptionalDoubleEdit(vclampCoMitigatorEdit_, 0.0, 65535.0 * 6.25,
                                          cfg.hasCoMitigator, cfg.coMitigatorMv, err, "CO Mitigator")) {
        setStatus(err, true);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm v_clamp2 Static Write"),
                      QStringLiteral("Apply v_clamp2 static voltage clamp (enable=%1) to EC Bank 3?")
                          .arg(cfg.enableStatic ? QStringLiteral("true") : QStringLiteral("false")))) {
        return false;
    }
    const S02aStatus st = applyVClampStatic(*ctx_.transports.ec, cfg, S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("v_clamp2 static apply failed"), st), true);
        return false;
    }
    setStatus(QStringLiteral("Applied v_clamp2 static clamp."), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::applyVClampDynamicAction() {
    if (!ctx_.transports.ec) {
        setStatus(QStringLiteral("Apply dynamic VClamp failed: no live EC transport bound (-ENODEV)."), true);
        return false;
    }
    autoDetectVClampHostIfNeeded();
    VClampDynamicConfig cfg;
    cfg.isArlVClamp3 = vclampArl3Check_->isChecked();
    cfg.bank1Base = static_cast<std::uint8_t>(vclampBank1BaseCombo_->currentData().toInt());
    cfg.ceilLowMv = vclampCeilLowSpin_->value();
    cfg.ceilHighMv = vclampCeilHighSpin_->value();
    cfg.ceilColdC = static_cast<std::uint8_t>(vclampCeilColdSpin_->value());
    cfg.ceilHotC = static_cast<std::uint8_t>(vclampCeilHotSpin_->value());
    cfg.floorLowMv = vclampFloorLowSpin_->value();
    cfg.floorHighMv = vclampFloorHighSpin_->value();
    cfg.floorColdC = static_cast<std::uint8_t>(vclampFloorColdSpin_->value());
    cfg.floorHotC = static_cast<std::uint8_t>(vclampFloorHotSpin_->value());
    cfg.enableDynamic = vclampDynamicEnableCheck_->isChecked();
    if (!cfg.isArlVClamp3 && vclampAmdCheck_->isChecked()) {
        QString err;
        if (!parseOptionalDoubleEdit(vclampCoMitigatorEdit_, 0.0, 65535.0 * 6.25,
                                     cfg.writeCoMitigator, cfg.coMitigatorMv, err, "CO Mitigator")) {
            setStatus(err, true);
            return false;
        }
    }

    const S02aStatus deltaSt = checkVClamp2VisualDelta(cfg);
    if (deltaSt.error != 0) {
        setStatus(QStringLiteral("Dynamic VClamp rejected: No Temp Delta!"), true);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm Dynamic VClamp Write"),
                      QStringLiteral("Write dynamic VClamp ceiling/floor curve to EC Bank 1 (enable=%1)?")
                          .arg(cfg.enableDynamic ? QStringLiteral("true") : QStringLiteral("false")))) {
        return false;
    }
    const S02aStatus st = applyVClampDynamic(*ctx_.transports.ec, cfg, S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("applyVClampDynamic failed"), st), true);
        return false;
    }
    updateVClampCurvePlot();
    setStatus(QStringLiteral("Applied dynamic VClamp curve."), false);
    return true;
}

// ---------------------------------------------------------------------------
// 3. vlatch Actions
// ---------------------------------------------------------------------------

bool R9D04BoardVrmTuningPanel::readVLatchOnce() {
    if (!ctx_.transports.ec) {
        setStatus(QStringLiteral("VLatch read failed: no live EC transport bound (-ENODEV)."), true);
        return false;
    }
    double vminMv = 0.0;
    double vmaxMv = 0.0;
    std::uint32_t pkToPkMv = 0u;
    const S02aStatus st = readVLatch(*ctx_.transports.ec, S02aExecMode::SafeHardwareWrite,
                                     vminMv, vmaxMv, pkToPkMv);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("readVLatch failed"), st), true);
        return false;
    }
    vlatchVMinLabel_->setText(QString::fromStdString(boardQtNumber(vminMv)) + QStringLiteral(" mv"));
    vlatchVMaxLabel_->setText(QString::fromStdString(boardQtNumber(vmaxMv)) + QStringLiteral(" mv"));
    vlatchPkToPkLabel_->setText(QStringLiteral("%1 mv").arg(static_cast<unsigned int>(pkToPkMv)));
    setStatus(QStringLiteral("Read VLatch: VMin=%1 mv, VMax=%2 mv, Pk-to-Pk=%3 mv.")
                  .arg(QString::fromStdString(boardQtNumber(vminMv)))
                  .arg(QString::fromStdString(boardQtNumber(vmaxMv)))
                  .arg(static_cast<unsigned int>(pkToPkMv)),
              false);
    return true;
}

bool R9D04BoardVrmTuningPanel::startVLatch() {
    if (!ctx_.transports.ec) {
        setStatus(QStringLiteral("Start VLatch failed: no live EC transport bound (-ENODEV)."), true);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm Start VLatch"),
                      QStringLiteral("Clear EC[1,0x65..0x68] and arm VLatch (EC[1,0x64]=1)?"))) {
        return false;
    }
    const S02aStatus st = setVLatchRunning(*ctx_.transports.ec, true);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("setVLatchRunning(true) failed"), st), true);
        return false;
    }
    setStatus(QStringLiteral("VLatch armed (EC[1,0x64]=1)."), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::stopVLatch() {
    if (vlatchPollTimer_ && vlatchPollTimer_->isActive()) {
        vlatchPollTimer_->stop();
        if (vlatchPollToggleBtn_) {
            vlatchPollToggleBtn_->setText(QStringLiteral("Start Read Poll"));
        }
    }
    if (!ctx_.transports.ec) {
        setStatus(QStringLiteral("Stop VLatch failed: no live EC transport bound (-ENODEV)."), true);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm Stop VLatch"),
                      QStringLiteral("Stop VLatch latch capture (EC[1,0x64]=0)?"))) {
        return false;
    }
    const S02aStatus st = closeVLatch(*ctx_.transports.ec, S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("closeVLatch failed"), st), true);
        return false;
    }
    setStatus(QStringLiteral("VLatch stopped (EC[1,0x64]=0)."), false);
    return true;
}

void R9D04BoardVrmTuningPanel::toggleVLatchPolling() {
    if (!vlatchPollTimer_) return;
    if (vlatchPollTimer_->isActive()) {
        vlatchPollTimer_->stop();
        vlatchPollToggleBtn_->setText(QStringLiteral("Start Read Poll"));
        setStatus(QStringLiteral("VLatch read-only poll timer stopped."), false);
    } else {
        vlatchPollTimer_->start();
        vlatchPollToggleBtn_->setText(QStringLiteral("Stop Read Poll"));
        setStatus(QStringLiteral("VLatch read-only poll timer started (100 ms)."), false);
    }
}

void R9D04BoardVrmTuningPanel::onVLatchPollTick() {
    (void)readVLatchOnce();
}

// ---------------------------------------------------------------------------
// 4. dos & 5. heavy-dos Actions
// ---------------------------------------------------------------------------

bool R9D04BoardVrmTuningPanel::readDosAction() {
    if (!ctx_.transports.ec) {
        setStatus(QStringLiteral("Read DOS failed: no live EC transport bound (-ENODEV)."), true);
        return false;
    }
    DosConfig cfg;
    const S02aStatus st = readDos(*ctx_.transports.ec, cfg);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("readDos failed"), st), true);
        return false;
    }
    dosCurrentSpin_->setValue(cfg.currentA);
    dosTempSpin_->setValue(cfg.tempC);
    dosHystSpin_->setValue(cfg.hyst);
    setStatus(QStringLiteral("Read DOS: Current=%1A, Temp=%2C, Hyst=%3.")
                  .arg(static_cast<unsigned int>(cfg.currentA))
                  .arg(static_cast<unsigned int>(cfg.tempC))
                  .arg(static_cast<unsigned int>(cfg.hyst)),
              false);
    return true;
}

bool R9D04BoardVrmTuningPanel::applyDosAction() {
    if (!ctx_.transports.ec) {
        setStatus(QStringLiteral("Apply DOS failed: no live EC transport bound (-ENODEV)."), true);
        return false;
    }
    DosConfig cfg;
    cfg.hasCurrent = true;
    cfg.currentA = static_cast<std::uint8_t>(dosCurrentSpin_->value());
    cfg.hasTemp = true;
    cfg.tempC = static_cast<std::uint8_t>(dosTempSpin_->value());
    cfg.hasHyst = true;
    cfg.hyst = static_cast<std::uint8_t>(dosHystSpin_->value());

    if (!confirmWrite(QStringLiteral("Confirm DOS Write"),
                      QStringLiteral("Write DOS settings (Current=%1A, Temp=%2C, Hyst=%3) to EC[1,0x80..0x83]?")
                          .arg(static_cast<unsigned int>(cfg.currentA))
                          .arg(static_cast<unsigned int>(cfg.tempC))
                          .arg(static_cast<unsigned int>(cfg.hyst)))) {
        return false;
    }
    const S02aStatus st = applyDos(*ctx_.transports.ec, cfg);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("applyDos failed"), st), true);
        return false;
    }
    setStatus(QStringLiteral("Applied DOS settings (commit strobe written)."), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::readHeavyDosAction() {
    if (!ctx_.transports.ec) {
        setStatus(QStringLiteral("Read Heavy DOS failed: no live EC transport bound (-ENODEV)."), true);
        return false;
    }
    std::shared_ptr<R8VrmController> vrm = resolveController(0, R8VrmFactory::TypeVrm1356, 0x15u);
    HeavyDosConfig cfg;
    const S02aStatus st = readHeavyDos(*ctx_.transports.ec, vrm.get(), cfg);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("readHeavyDos failed"), st), true);
        return false;
    }
    heavyDosCurrentSpin_->setValue(cfg.currentA);
    heavyDosTempSpin_->setValue(cfg.tempC);
    heavyDosHystSpin_->setValue(cfg.hyst);
    heavyDosDynCoCheck_->setChecked(cfg.dynCo);
    if (cfg.hasPeak) {
        heavyDosPeakEnableCheck_->setChecked(true);
        heavyDosPeakSpin_->setValue(static_cast<int>(std::min<std::uint32_t>(cfg.peakA, 65535u)));
    }
    setStatus(QStringLiteral("Read Heavy DOS: Current=%1A, Temp=%2C, Hyst=%3, DynCO=%4.")
                  .arg(static_cast<unsigned int>(cfg.currentA))
                  .arg(static_cast<unsigned int>(cfg.tempC))
                  .arg(static_cast<unsigned int>(cfg.hyst))
                  .arg(cfg.dynCo ? QStringLiteral("on") : QStringLiteral("off")),
              false);
    return true;
}

bool R9D04BoardVrmTuningPanel::applyHeavyDosAction() {
    if (!ctx_.transports.ec) {
        setStatus(QStringLiteral("Apply Heavy DOS failed: no live EC transport bound (-ENODEV)."), true);
        return false;
    }
    HeavyDosConfig cfg;
    cfg.currentA = static_cast<std::uint16_t>(heavyDosCurrentSpin_->value());
    cfg.tempC = static_cast<std::uint8_t>(heavyDosTempSpin_->value());
    cfg.hyst = static_cast<std::uint8_t>(heavyDosHystSpin_->value());
    cfg.dynCo = heavyDosDynCoCheck_->isChecked();
    cfg.hasPeak = heavyDosPeakEnableCheck_->isChecked();
    cfg.peakA = static_cast<std::uint32_t>(heavyDosPeakSpin_->value());

    std::shared_ptr<R8VrmController> vrm = resolveController(0, R8VrmFactory::TypeVrm1356, 0x15u);
    if (!confirmWrite(QStringLiteral("Confirm Heavy DOS Write"),
                      QStringLiteral("Write Heavy DOS (Current=%1A, Temp=%2C, Hyst=%3, DynCO=%4, Peak=%5)?")
                          .arg(static_cast<unsigned int>(cfg.currentA))
                          .arg(static_cast<unsigned int>(cfg.tempC))
                          .arg(static_cast<unsigned int>(cfg.hyst))
                          .arg(cfg.dynCo ? QStringLiteral("on") : QStringLiteral("off"))
                          .arg(cfg.hasPeak ? QString::number(static_cast<unsigned int>(cfg.peakA)) : QStringLiteral("skip")))) {
        return false;
    }
    const S02aStatus st = applyHeavyDos(*ctx_.transports.ec, vrm.get(), cfg);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("applyHeavyDos failed"), st), true);
        return false;
    }
    setStatus(QStringLiteral("Applied Heavy DOS settings."), false);
    return true;
}

// ---------------------------------------------------------------------------
// 6. ring-dos & 7. dyn-edc Actions
// ---------------------------------------------------------------------------

bool R9D04BoardVrmTuningPanel::readRingDosAction() {
    if (!ctx_.transports.ec) {
        setStatus(QStringLiteral("Read Ring DOS failed: no live EC transport bound (-ENODEV)."), true);
        return false;
    }
    RingDosConfig cfg;
    std::array<std::string, 6> disp;
    const S02aStatus st = readRingDos(
        *ctx_.transports.ec,
        static_cast<unsigned>(ringDosECoresSpin_->value()),
        static_cast<unsigned>(ringDosPThreadsSpin_->value()),
        ringDosHtCheck_->isChecked(),
        cfg,
        &disp);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("readRingDos failed"), st), true);
        return false;
    }
    ringDosCurrentEdit_->setText(QString::fromStdString(disp[0]));
    ringDosLowRatioEdit_->setText(QString::fromStdString(disp[1]));
    ringDosHighRatioEdit_->setText(QString::fromStdString(disp[2]));
    ringDosSleepThreadsEdit_->setText(QString::fromStdString(disp[3]));
    ringDosLowMvEdit_->setText(QString::fromStdString(disp[4]));
    ringDosHighMvEdit_->setText(QString::fromStdString(disp[5]));
    setStatus(QStringLiteral("Read Ring DOS from EC[1,0x98..0xa0]."), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::applyRingDosAction() {
    if (!ctx_.transports.ec) {
        setStatus(QStringLiteral("Apply Ring DOS failed: no live EC transport bound (-ENODEV)."), true);
        return false;
    }
    RingDosEdits edits;
    edits.currentText = ringDosCurrentEdit_->text().toStdString();
    edits.lowRatioText = ringDosLowRatioEdit_->text().toStdString();
    edits.highRatioText = ringDosHighRatioEdit_->text().toStdString();
    edits.sleepThreadsText = ringDosSleepThreadsEdit_->text().toStdString();
    edits.lowMvText = ringDosLowMvEdit_->text().toStdString();
    edits.highMvText = ringDosHighMvEdit_->text().toStdString();

    RingDosConfig cfg;
    S02aStatus st = parseRingDosEdits(
        edits,
        static_cast<unsigned>(ringDosECoresSpin_->value()),
        static_cast<unsigned>(ringDosPThreadsSpin_->value()),
        ringDosHtCheck_->isChecked(),
        cfg);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("Ring DOS input validation failed"), st), true);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm Ring DOS Write"),
                      QStringLiteral("Write Ring DOS (LowRatio=%1, HighRatio=%2, SleepThreads=%3) to EC?")
                          .arg(static_cast<unsigned int>(cfg.lowRatio))
                          .arg(static_cast<unsigned int>(cfg.highRatio))
                          .arg(static_cast<unsigned int>(cfg.sleepThreads)))) {
        return false;
    }
    st = applyRingDos(*ctx_.transports.ec, cfg);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("applyRingDos failed"), st), true);
        return false;
    }
    setStatus(QStringLiteral("Applied Ring DOS settings."), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::readDynEdcAction() {
    if (!requireAmdLiveHost(QStringLiteral("dyn-edc read"))) return false;
    if (!ctx_.transports.ec) {
        setStatus(QStringLiteral("Read Dyn EDC failed: no live EC transport bound (-ENODEV)."), true);
        return false;
    }
    const std::uint8_t slot = static_cast<std::uint8_t>(dynEdcSlotSpin_->value());
    DynEdcSlotConfig cfg;
    std::string levelLabel;
    const S02aStatus st = readDynEdcSlot(*ctx_.transports.ec, slot, cfg, &levelLabel);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("readDynEdcSlot failed"), st), true);
        return false;
    }
    dynEdcEnableCheck_->setChecked(cfg.enable);
    dynEdcCondSpin_->setValue(cfg.cond);
    dynEdcActionSpin_->setValue(cfg.action);
    dynEdcCurrentLevelLabel_->setText(QString::fromStdString(levelLabel));
    dynEdcT1Spin_->setValue(cfg.t1);
    dynEdcT2Spin_->setValue(cfg.t2);
    dynEdcV1Spin_->setValue(cfg.v1);
    dynEdcV2Spin_->setValue(cfg.v2);
    dynEdcV3Spin_->setValue(cfg.v3);
    setStatus(QStringLiteral("Read Dyn EDC slot %1 (%2).")
                  .arg(static_cast<unsigned int>(slot)).arg(QString::fromStdString(levelLabel)),
              false);
    return true;
}

bool R9D04BoardVrmTuningPanel::applyDynEdcAction() {
    if (!ctx_.transports.ec) {
        setStatus(QStringLiteral("Apply Dyn EDC failed: no live EC transport bound (-ENODEV)."), true);
        return false;
    }
    DynEdcSlotConfig cfg;
    cfg.algoIdx = static_cast<std::uint8_t>(dynEdcSlotSpin_->value());
    cfg.enable = dynEdcEnableCheck_->isChecked();
    cfg.cond = static_cast<std::uint8_t>(dynEdcCondSpin_->value());
    cfg.action = static_cast<std::uint8_t>(dynEdcActionSpin_->value());
    cfg.t1 = static_cast<std::uint16_t>(dynEdcT1Spin_->value());
    cfg.t2 = static_cast<std::uint16_t>(dynEdcT2Spin_->value());
    cfg.v1 = dynEdcV1Spin_->value();
    cfg.v2 = dynEdcV2Spin_->value();
    cfg.v3 = dynEdcV3Spin_->value();

    const std::int32_t bias = (cfg.action == DynEdcSlotConfig::kActionCcdPriority)
        ? DynEdcSlotConfig::kAction0aOffset : 0;
    if (cfg.v1 + bias < 0 || cfg.v1 + bias > 65535 ||
        cfg.v2 + bias < 0 || cfg.v2 + bias > 65535 ||
        cfg.v3 + bias < 0 || cfg.v3 + bias > 65535) {
        setStatus(QStringLiteral("Dyn EDC V1/V2/V3 value out of uint16 range for selected action."), true);
        return false;
    }

    if (!confirmWrite(QStringLiteral("Confirm Dyn EDC Write"),
                      QStringLiteral("Write Dyn EDC slot %1 (enable=%2, cond=%3, action=%4) to EC?")
                          .arg(static_cast<unsigned int>(cfg.algoIdx))
                          .arg(cfg.enable ? QStringLiteral("true") : QStringLiteral("false"))
                          .arg(static_cast<unsigned int>(cfg.cond))
                          .arg(static_cast<unsigned int>(cfg.action)))) {
        return false;
    }
    if (!requireAmdLiveHost(QStringLiteral("dyn-edc write"))) return false;
    const S02aStatus st = applyDynEdcSlot(*ctx_.transports.ec, cfg);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("applyDynEdcSlot failed"), st), true);
        return false;
    }
    setStatus(QStringLiteral("Applied Dyn EDC slot %1.").arg(static_cast<unsigned int>(cfg.algoIdx)), false);
    return true;
}

// ---------------------------------------------------------------------------
// 8. fan-read & 9. fan-apply Actions
// ---------------------------------------------------------------------------

void R9D04BoardVrmTuningPanel::loadFanChannelToUi(const FanChannelSettings &cfg) {
    const bool bMode = fanModeSpin_->blockSignals(true);
    const bool bMan = fanManualDutySpin_->blockSignals(true);
    const bool bCritT = fanCritTempSpin_->blockSignals(true);
    const bool bCritD = fanCritDutySpin_->blockSignals(true);
    const bool bCritEn = fanCritDutyEnableCheck_->blockSignals(true);

    fanModeSpin_->setValue(cfg.mode);
    fanManualDutySpin_->setValue(cfg.manualDuty);
    fanManualPctLabel_->setText(QStringLiteral("%1%").arg(fanSliderPercent(cfg.manualDuty, 255)));
    for (std::size_t i = 0; i < 3u; ++i) {
        fanTempSrcSpins_[i]->setValue(cfg.tempSrc[i]);
    }
    fanTempCompCheck_->setChecked(cfg.tempCompEnable);
    fanSmartFan4Check_->setChecked(cfg.smartFan4Enable);
    for (std::size_t i = 0; i < 4u; ++i) {
        const bool bt = fanTempSpins_[i]->blockSignals(true);
        const bool bp = fanPwmSpins_[i]->blockSignals(true);
        fanTempSpins_[i]->setValue(std::min<int>(cfg.temp[i], 125));
        fanPwmSpins_[i]->setValue(cfg.pwm[i]);
        fanTempSpins_[i]->blockSignals(bt);
        fanPwmSpins_[i]->blockSignals(bp);
    }
    fanCritTempSpin_->setValue(std::min<int>(cfg.critTemp, 125));
    fanCritDutySpin_->setValue(cfg.critDuty);
    fanCritDutyEnableCheck_->setChecked(cfg.critDutyEnable);
    fanTempTolSpin_->setValue(cfg.tempTol);
    fanCritTolSpin_->setValue(cfg.critTol);
    const bool bStepUp = fanStepUpTimeSpin_->blockSignals(true);
    const bool bStepDn = fanStepDownTimeSpin_->blockSignals(true);
    fanStepUpTimeSpin_->setValue(cfg.stepUpTime);
    fanStepUpValSpin_->setValue(cfg.stepUpVal);
    fanStepDownTimeSpin_->setValue(cfg.stepDownTime);
    fanStepDownValSpin_->setValue(cfg.stepDownVal);
    fanStepUpTimeSpin_->blockSignals(bStepUp);
    fanStepDownTimeSpin_->blockSignals(bStepDn);
    if (fanStepUpSpeedPctLabel_) {
        fanStepUpSpeedPctLabel_->setText(QStringLiteral("%1%").arg(fanStepSpeedPercent(cfg.stepUpTime)));
    }
    if (fanStepDownSpeedPctLabel_) {
        fanStepDownSpeedPctLabel_->setText(QStringLiteral("%1%").arg(fanStepSpeedPercent(cfg.stepDownTime)));
    }

    fanModeSpin_->blockSignals(bMode);
    fanManualDutySpin_->blockSignals(bMan);
    fanCritTempSpin_->blockSignals(bCritT);
    fanCritDutySpin_->blockSignals(bCritD);
    fanCritDutyEnableCheck_->blockSignals(bCritEn);

    updateFanCurvePlot();
}

FanChannelSettings R9D04BoardVrmTuningPanel::readFanChannelFromUi() const {
    FanChannelSettings cfg;
    cfg.mode = static_cast<std::uint8_t>(fanModeSpin_->value());
    cfg.manualDuty = static_cast<std::uint8_t>(fanManualDutySpin_->value());
    for (std::size_t i = 0; i < 3u; ++i) {
        cfg.tempSrc[i] = static_cast<std::uint8_t>(fanTempSrcSpins_[i]->value());
    }
    cfg.tempCompEnable = fanTempCompCheck_->isChecked();
    cfg.smartFan4Enable = fanSmartFan4Check_->isChecked();
    for (std::size_t i = 0; i < 4u; ++i) {
        cfg.temp[i] = static_cast<std::uint8_t>(fanTempSpins_[i]->value());
        cfg.pwm[i] = static_cast<std::uint8_t>(fanPwmSpins_[i]->value());
    }
    cfg.critTemp = static_cast<std::uint8_t>(fanCritTempSpin_->value());
    cfg.critDuty = static_cast<std::uint8_t>(fanCritDutySpin_->value());
    cfg.critDutyEnable = fanCritDutyEnableCheck_->isChecked();
    cfg.tempTol = static_cast<std::uint8_t>(fanTempTolSpin_->value());
    cfg.critTol = static_cast<std::uint8_t>(fanCritTolSpin_->value());
    cfg.stepUpTime = static_cast<std::uint8_t>(fanStepUpTimeSpin_->value());
    cfg.stepUpVal = static_cast<std::uint8_t>(fanStepUpValSpin_->value());
    cfg.stepDownTime = static_cast<std::uint8_t>(fanStepDownTimeSpin_->value());
    cfg.stepDownVal = static_cast<std::uint8_t>(fanStepDownValSpin_->value());
    return cfg;
}

void R9D04BoardVrmTuningPanel::updateFanCurvePlot() {
    if (!fanCurvePlot_) return;
    const FanChannelSettings cfg = readFanChannelFromUi();
    fanManualPctLabel_->setText(QStringLiteral("%1%").arg(fanSliderPercent(cfg.manualDuty, 255)));
    if (fanStepUpSpeedPctLabel_) {
        fanStepUpSpeedPctLabel_->setText(QStringLiteral("%1%").arg(fanStepSpeedPercent(cfg.stepUpTime)));
    }
    if (fanStepDownSpeedPctLabel_) {
        fanStepDownSpeedPctLabel_->setText(QStringLiteral("%1%").arg(fanStepSpeedPercent(cfg.stepDownTime)));
    }

    const std::vector<FanCurvePoint> pts = buildFanCurvePoints(cfg);
    R9SimpleCurveWidget::Series curve(
        fanChannelCombo_->currentText(),
        QColor(0x81, 0xc7, 0x84));
    for (std::size_t i = 0; i < pts.size(); ++i) {
        curve.points.push_back(QPointF(static_cast<double>(pts[i].tempC),
                                       static_cast<double>(pts[i].dutyPercent)));
    }
    QVector<R9SimpleCurveWidget::Series> all;
    all.push_back(curve);
    fanCurvePlot_->setFixedBounds(0.0, 125.0, 0.0, 100.0);
    fanCurvePlot_->setSeries(all);
}

void R9D04BoardVrmTuningPanel::onFanChannelComboChanged(int index) {
    if (index < 0 || index >= 7) return;
    fanSession_.setActiveChannel(static_cast<std::uint8_t>(index));
    loadFanChannelToUi(fanChannels_[index]);
}

void R9D04BoardVrmTuningPanel::onFanCurveInputChanged() {
    const int idx = fanChannelCombo_->currentIndex();
    if (idx >= 0 && idx < 7) {
        fanChannels_[idx] = readFanChannelFromUi();
    }
    updateFanCurvePlot();
}

bool R9D04BoardVrmTuningPanel::probeFanSio() {
    if (!ctx_.transports.lowLevel) {
        setStatus(QStringLiteral("Probe SIO failed: no live low-level bus bound (-ENODEV)."), true);
        return false;
    }
    std::uint16_t port = 0u;
    bool supported = false;
    const S02aStatus st = probeNuvotonSioVendor(
        *ctx_.transports.lowLevel, port, supported, S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("probeNuvotonSioVendor failed"), st), true);
        return false;
    }
    fanHwmPortEdit_->setText(QStringLiteral("0x%1").arg(QString::number(static_cast<unsigned int>(port), 16)));
    fanSioStatusLabel_->setText(
        supported
            ? QStringLiteral("Nuvoton SIO 0xA3 detected @ 0x%1").arg(QString::number(static_cast<unsigned int>(port), 16))
            : QStringLiteral("Unsupported SIO vendor @ 0x%1").arg(QString::number(static_cast<unsigned int>(port), 16)));
    setStatus(fanSioStatusLabel_->text(), !supported);
    return supported;
}

bool R9D04BoardVrmTuningPanel::readFanChannelAction() {
    if (!ctx_.transports.lowLevel) {
        setStatus(QStringLiteral("fan-read failed: no live low-level bus bound (-ENODEV)."), true);
        return false;
    }
    std::uint16_t port = 0u;
    if (!parsePortU16(fanHwmPortEdit_->text(), port)) {
        setStatus(QStringLiteral("fan-read failed: invalid HWM index port '%1'.").arg(fanHwmPortEdit_->text()), true);
        return false;
    }
    const std::uint8_t ch = static_cast<std::uint8_t>(fanChannelCombo_->currentIndex());
    FanChannelSettings cfg;
    S02aStatus st = readFanChannel(*ctx_.transports.lowLevel, port, ch, cfg, S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("readFanChannel failed"), st), true);
        return false;
    }
    fanChannels_[ch] = cfg;
    loadFanChannelToUi(cfg);

    fanSession_.setActiveChannel(ch);
    st = fanSession_.pollStep(*ctx_.transports.lowLevel, port, S02aExecMode::SafeHardwareWrite);
    if (st.error == 0) {
        const FanLiveTelemetry &t = fanSession_.telemetry();
        fanLiveDutyLabel_->setText(QString::fromStdString(boardQtNumber(t.dutyPercent)) + QStringLiteral("%"));
        fanLiveRpmLabel_->setText(QStringLiteral("%1 RPM").arg(static_cast<unsigned int>(t.rpm)));
        fanLiveTempLabel_->setText(QStringLiteral("%1 C").arg(t.sourceTempC));
    }

    setStatus(QStringLiteral("Read fan channel %1 (%2) from Nuvoton SIO 0x%3.")
                  .arg(static_cast<unsigned int>(ch))
                  .arg(QString::fromLatin1(fanChannelTable()[ch].displayHeader))
                  .arg(QString::number(static_cast<unsigned int>(port), 16)),
              false);
    return true;
}

bool R9D04BoardVrmTuningPanel::readAllFanChannelsAction() {
    if (!ctx_.transports.lowLevel) {
        setStatus(QStringLiteral("fan-read --all failed: no live low-level bus bound (-ENODEV)."), true);
        return false;
    }
    std::uint16_t port = 0u;
    const QString portTxt = fanHwmPortEdit_ ? fanHwmPortEdit_->text().trimmed() : QString();
    if (portTxt.isEmpty()) {
        const S02aStatus ist = initNuvotonSio(
            *ctx_.transports.lowLevel, port, S02aExecMode::SafeHardwareWrite);
        if (ist.error != 0) {
            setStatus(formatS02aError(QStringLiteral("initNuvotonSio failed"), ist), true);
            return false;
        }
        if (fanHwmPortEdit_) {
            fanHwmPortEdit_->setText(
                QStringLiteral("0x%1").arg(QString::number(static_cast<unsigned int>(port), 16)));
        }
    } else if (!parsePortU16(portTxt, port)) {
        setStatus(QStringLiteral("fan-read --all failed: invalid HWM index port '%1'.").arg(portTxt), true);
        return false;
    }

    FanChannelSettings allCfg[7];
    FanLiveTelemetry allTel[7];
    for (std::uint8_t ch = 0u; ch < 7u; ++ch) {
        S02aStatus st = readFanChannel(
            *ctx_.transports.lowLevel, port, ch, allCfg[ch], S02aExecMode::SafeHardwareWrite);
        if (st.error != 0) {
            setStatus(formatS02aError(
                          QStringLiteral("readFanChannel (ch %1) failed").arg(static_cast<unsigned int>(ch)),
                          st),
                      true);
            return false;
        }
        st = readFanTelemetry(
            *ctx_.transports.lowLevel, port, ch, allTel[ch], S02aExecMode::SafeHardwareWrite);
        if (st.error != 0) {
            setStatus(formatS02aError(
                          QStringLiteral("readFanTelemetry (ch %1) failed").arg(static_cast<unsigned int>(ch)),
                          st),
                      true);
            return false;
        }
    }

    for (std::size_t ch = 0u; ch < 7u; ++ch) {
        fanChannels_[ch] = allCfg[ch];
    }
    const int curIdx = fanChannelCombo_->currentIndex();
    const std::size_t cur = (curIdx >= 0 && curIdx < 7) ? static_cast<std::size_t>(curIdx) : 0u;
    loadFanChannelToUi(fanChannels_[cur]);
    const FanLiveTelemetry &t = allTel[cur];
    fanLiveDutyLabel_->setText(QString::fromStdString(boardQtNumber(t.dutyPercent)) + QStringLiteral("%"));
    fanLiveRpmLabel_->setText(QStringLiteral("%1 RPM").arg(static_cast<unsigned int>(t.rpm)));
    fanLiveTempLabel_->setText(QStringLiteral("%1 C").arg(t.sourceTempC));

    setStatus(QStringLiteral("Read all 7 fan channels from Nuvoton SIO 0x%1 (active %2: %3 RPM, %4 C).")
                  .arg(QString::number(static_cast<unsigned int>(port), 16))
                  .arg(QString::fromLatin1(fanChannelTable()[cur].displayHeader))
                  .arg(static_cast<unsigned int>(t.rpm))
                  .arg(t.sourceTempC),
              false);
    return true;
}

bool R9D04BoardVrmTuningPanel::applyFanChannelAction() {
    if (!ctx_.transports.lowLevel) {
        setStatus(QStringLiteral("fan-apply failed: no live low-level bus bound (-ENODEV)."), true);
        return false;
    }
    std::uint16_t port = 0u;
    if (!parsePortU16(fanHwmPortEdit_->text(), port)) {
        setStatus(QStringLiteral("fan-apply failed: invalid HWM index port '%1'.").arg(fanHwmPortEdit_->text()), true);
        return false;
    }
    const std::uint8_t ch = static_cast<std::uint8_t>(fanChannelCombo_->currentIndex());
    const FanChannelSettings cfg = readFanChannelFromUi();

    if (!confirmWrite(QStringLiteral("Confirm Fan Channel Apply"),
                      QStringLiteral("Write fan settings for channel %1 (%2) to Nuvoton SIO 0x%3?")
                          .arg(static_cast<unsigned int>(ch))
                          .arg(QString::fromLatin1(fanChannelTable()[ch].displayHeader))
                          .arg(QString::number(static_cast<unsigned int>(port), 16)))) {
        return false;
    }
    const S02aStatus st = applyFanChannel(*ctx_.transports.lowLevel, port, ch, cfg, S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("applyFanChannel failed"), st), true);
        return false;
    }
    fanChannels_[ch] = cfg;
    updateFanCurvePlot();
    setStatus(QStringLiteral("Applied fan channel %1 (%2).")
                  .arg(static_cast<unsigned int>(ch))
                  .arg(QString::fromLatin1(fanChannelTable()[ch].displayHeader)),
              false);
    return true;
}

bool R9D04BoardVrmTuningPanel::importFanProfileCsv(const QString &csvText) {
    FanChannelSettings parsed[7];
    const S02aStatus st = parseFanProfileCsv(csvText.toStdString(), parsed);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("Invalid 7x24 .fan CSV"), st), true);
        return false;
    }
    for (int i = 0; i < 7; ++i) {
        fanChannels_[i] = parsed[i];
    }
    const int cur = fanChannelCombo_->currentIndex();
    loadFanChannelToUi(fanChannels_[cur >= 0 && cur < 7 ? cur : 0]);
    setStatus(QStringLiteral("Imported 7x24 .fan CSV into UI preview (no hardware writes yet)."), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::applyFanProfileCsvAction(const QString &csvText) {
    if (!ctx_.transports.lowLevel) {
        setStatus(QStringLiteral("Apply .fan CSV failed: no live low-level bus bound (-ENODEV)."), true);
        return false;
    }
    std::uint16_t port = 0u;
    if (!parsePortU16(fanHwmPortEdit_->text(), port)) {
        setStatus(QStringLiteral("Apply .fan CSV failed: invalid HWM index port."), true);
        return false;
    }
    const QString effectiveCsv = csvText.isEmpty() ? exportFanProfileCsvText() : csvText;
    FanChannelSettings checkParsed[7];
    const S02aStatus parseSt = parseFanProfileCsv(effectiveCsv.toStdString(), checkParsed);
    if (parseSt.error != 0) {
        setStatus(formatS02aError(QStringLiteral("Invalid 7x24 .fan CSV"), parseSt), true);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm Apply 7-Channel .fan Profile"),
                      QStringLiteral("Write all 7 fan channels from .fan CSV profile to Nuvoton SIO 0x%1?")
                          .arg(QString::number(static_cast<unsigned int>(port), 16)))) {
        return false;
    }
    FanChannelSettings applied[7];
    const S02aStatus st = applyFanProfileCsv(
        *ctx_.transports.lowLevel, port, effectiveCsv.toStdString(), applied, S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("applyFanProfileCsv failed"), st), true);
        return false;
    }
    for (int i = 0; i < 7; ++i) {
        fanChannels_[i] = applied[i];
    }
    const int cur = fanChannelCombo_->currentIndex();
    loadFanChannelToUi(fanChannels_[cur >= 0 && cur < 7 ? cur : 0]);
    setStatus(QStringLiteral("Applied 7-channel .fan profile to Nuvoton SIO."), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::saveFanProfileCsvFile(const QString &directPath) {
    QString err;
    if (!r9SaveTextFileOrPrompt(this,
                                QStringLiteral("Save .fan CSV Profile"),
                                QStringLiteral("Fan Profiles (*.fan *.csv);;All Files (*)"),
                                exportFanProfileCsvText(),
                                directPath,
                                suppressDialogs_,
                                &err)) {
        if (!err.isEmpty()) setStatus(QStringLiteral("Save .fan CSV failed: %1").arg(err), true);
        return false;
    }
    setStatus(QStringLiteral("Saved 7x24 .fan CSV profile."), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::loadFanProfileCsvFile(const QString &directPath) {
    QString path = directPath;
    if (path.isEmpty()) {
        if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) {
            setStatus(QStringLiteral("No .fan file path provided while dialogs are suppressed."), true);
            return false;
        }
        path = QFileDialog::getOpenFileName(
            this,
            QStringLiteral("Load .fan CSV Profile"),
            QString(),
            QStringLiteral("Fan Profiles (*.fan *.csv);;All Files (*)"));
        if (path.isEmpty()) return false;
    }
    QString content;
    QString err;
    if (!r9ReadBoundedUtf8File(path, content, 4u * 1024u * 1024u, &err)) {
        setStatus(QStringLiteral("Read .fan file failed: %1").arg(err), true);
        return false;
    }
    return importFanProfileCsv(content);
}

void R9D04BoardVrmTuningPanel::onLoadFanCsvClicked() { (void)loadFanProfileCsvFile(QString()); }
void R9D04BoardVrmTuningPanel::onSaveFanCsvClicked() { (void)saveFanProfileCsvFile(QString()); }
void R9D04BoardVrmTuningPanel::onApplyFanCsvClicked() { (void)applyFanProfileCsvAction(QString()); }

// ---------------------------------------------------------------------------
// 10. adl-mb Actions
// ---------------------------------------------------------------------------

void R9D04BoardVrmTuningPanel::onAdlBoardKindChanged(int) {
    const AdlBoardKind kind = static_cast<AdlBoardKind>(adlBoardKindCombo_->currentData().toInt());
    const bool showTx = adlMbTxVddqVisible(kind);
    if (adlTxVddqNameLabel_) adlTxVddqNameLabel_->setVisible(showTx);
    if (adlRailReadouts_[8]) adlRailReadouts_[8]->setVisible(showTx);
    if (adlRailEdits_[8]) adlRailEdits_[8]->setVisible(showTx);
}

bool R9D04BoardVrmTuningPanel::readAdlMbAction() {
    if (!requireIntelLiveGen(kIntelGenAdlRpl, QStringLiteral("adl-mb read"))) return false;
    std::shared_ptr<R8VrmController> vrm = resolveController(0, R8VrmFactory::TypeVrm2308, 0u);
    if (!ctx_.transports.ec || !ctx_.transports.ecSmbus || !vrm) {
        setStatus(QStringLiteral("adl-mb read failed: missing EC, EC-SMBus, or VRM controller (-ENODEV)."), true);
        return false;
    }
    const AdlBoardKind kind = static_cast<AdlBoardKind>(adlBoardKindCombo_->currentData().toInt());
    AdlMbSnapshot snap;
    const S02aStatus st = readAdlMb(kind, *ctx_.transports.ec, *ctx_.transports.ecSmbus, *vrm, snap);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("readAdlMb failed"), st), true);
        return false;
    }
    adlRailReadouts_[0]->setText(QString::number(snap.vcoreMv));
    adlRailReadouts_[1]->setText(QString::number(snap.vccinMv));
    adlRailReadouts_[2]->setText(QString::fromStdString(boardQtNumber(snap.mcVddqMv)));
    adlRailReadouts_[3]->setText(QString::number(snap.vccsfrMv));
    adlRailReadouts_[4]->setText(QString::number(snap.vccstgMv));
    adlRailReadouts_[5]->setText(QString::number(snap.pch082Mv));
    adlRailReadouts_[6]->setText(QString::number(snap.pch105Mv));
    adlRailReadouts_[7]->setText(QString::number(snap.v1p8Mv));
    adlRailReadouts_[8]->setText(QString::fromStdString(boardQtNumber(snap.txVddqMv)));
    adlRailReadouts_[9]->setText(QString::number(snap.vdd2Mv));
    adlTuningReadouts_[0]->setText(QString::number(snap.vcoreLl));
    adlTuningReadouts_[1]->setText(QString::number(snap.vccinLl));
    adlTuningReadouts_[2]->setText(QString::number(snap.vcoreOcp));
    adlTuningReadouts_[3]->setText(QString::number(snap.vccinOcp));
    setStatus(QStringLiteral("Read ADL MB snapshot (%1).").arg(adlBoardKindCombo_->currentText()), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::applyAdlMbVoltagesAction() {
    std::shared_ptr<R8VrmController> vrm = resolveController(0, R8VrmFactory::TypeVrm2308, 0u);
    if (!ctx_.transports.ec || !ctx_.transports.ecSmbus || !vrm) {
        setStatus(QStringLiteral("adl-mb apply voltages failed: missing EC, EC-SMBus, or VRM (-ENODEV)."), true);
        return false;
    }
    AdlMbVoltageEdits edits;
    QString err;
    if (!parseOptionalIntEdit(adlRailEdits_[0], 0, 5000, edits.hasVcore, edits.vcoreMv, err, "VCore") ||
        !parseOptionalIntEdit(adlRailEdits_[1], 0, 5000, edits.hasVccin, edits.vccinMv, err, "VCCIN") ||
        !parseOptionalDoubleEdit(adlRailEdits_[2], 0.0, 5000.0, edits.hasMcVddq, edits.mcVddqMv, err, "MC VDDQ") ||
        !parseOptionalIntEdit(adlRailEdits_[3], 0, 5000, edits.hasVccsfr, edits.vccsfrMv, err, "VCCSFR") ||
        !parseOptionalIntEdit(adlRailEdits_[4], 0, 5000, edits.hasVccstg, edits.vccstgMv, err, "VCCSTG") ||
        !parseOptionalIntEdit(adlRailEdits_[5], 0, 5000, edits.hasPch082, edits.pch082Mv, err, "PCH 0.82V") ||
        !parseOptionalIntEdit(adlRailEdits_[6], 0, 5000, edits.hasPch105, edits.pch105Mv, err, "PCH 1.05V") ||
        !parseOptionalIntEdit(adlRailEdits_[7], 0, 5000, edits.hasV1p8, edits.v1p8Mv, err, "V1P8") ||
        !parseOptionalDoubleEdit(adlRailEdits_[8], 0.0, 5000.0, edits.hasTxVddq, edits.txVddqMv, err, "TX VDDQ") ||
        !parseOptionalIntEdit(adlRailEdits_[9], 0, 5000, edits.hasVdd2, edits.vdd2Mv, err, "VDD2")) {
        setStatus(err, true);
        return false;
    }
    if (!edits.hasVcore && !edits.hasVccin && !edits.hasMcVddq && !edits.hasVccsfr &&
        !edits.hasVccstg && !edits.hasPch082 && !edits.hasPch105 && !edits.hasV1p8 &&
        !edits.hasTxVddq && !edits.hasVdd2) {
        setStatus(QStringLiteral("adl-mb apply voltages: nothing entered to apply."), true);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm ADL MB Voltage Write"),
                      QStringLiteral("Apply edited voltage rails to ADL MB (%1)?")
                          .arg(adlBoardKindCombo_->currentText()))) {
        return false;
    }
    if (!requireIntelLiveGen(kIntelGenAdlRpl, QStringLiteral("adl-mb voltage write"))) return false;
    const AdlBoardKind kind = static_cast<AdlBoardKind>(adlBoardKindCombo_->currentData().toInt());
    const S02aStatus st = applyAdlMbVoltages(
        kind, *ctx_.transports.ec, *ctx_.transports.ecSmbus, *vrm, edits, S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("applyAdlMbVoltages failed"), st), true);
        return false;
    }
    setStatus(QStringLiteral("Applied ADL MB voltages."), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::applyAdlMbTuningAction() {
    std::shared_ptr<R8VrmController> vrm = resolveController(0, R8VrmFactory::TypeVrm2308, 0u);
    if (!ctx_.transports.ecSmbus || !vrm) {
        setStatus(QStringLiteral("adl-mb apply tuning failed: missing EC-SMBus or VRM (-ENODEV)."), true);
        return false;
    }
    AdlMbTuningEdits edits;
    QString err;
    if (!parseOptionalIntEdit(adlTuningEdits_[0], 1, 16, edits.hasVcoreLl, edits.vcoreLl, err, "VCore LL") ||
        !parseOptionalIntEdit(adlTuningEdits_[1], 1, 8, edits.hasVccinLl, edits.vccinLl, err, "VCCIN LL") ||
        !parseOptionalIntEdit(adlTuningEdits_[2], 0, 65535, edits.hasVcoreOcp, edits.vcoreOcp, err, "VCore OCP") ||
        !parseOptionalIntEdit(adlTuningEdits_[3], 0, 127, edits.hasVccinOcp, edits.vccinOcp, err, "VCCIN OCP")) {
        setStatus(err, true);
        return false;
    }
    if (!edits.hasVcoreLl && !edits.hasVccinLl && !edits.hasVcoreOcp && !edits.hasVccinOcp) {
        setStatus(QStringLiteral("adl-mb apply tuning: nothing entered to apply."), true);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm ADL MB Tuning Write"),
                      QStringLiteral("Apply edited Loadline/OCP tuning to ADL MB?"))) {
        return false;
    }
    if (!requireIntelLiveGen(kIntelGenAdlRpl, QStringLiteral("adl-mb tuning write"))) return false;
    const S02aStatus st = applyAdlMbTuning(*ctx_.transports.ecSmbus, *vrm, edits);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("applyAdlMbTuning failed"), st), true);
        return false;
    }
    setStatus(QStringLiteral("Applied ADL MB tuning."), false);
    return true;
}

// ---------------------------------------------------------------------------
// 11. arl-mb Actions
// ---------------------------------------------------------------------------

bool R9D04BoardVrmTuningPanel::readArlMbAction() {
    if (!requireIntelLiveGen(kIntelGenArl, QStringLiteral("arl-mb read"))) return false;
    std::shared_ptr<R8VrmController> vrm78a = resolveController(0, R8VrmFactory::TypeVrm2308, 0u);
    std::shared_ptr<R8VrmController> vrm78b = resolveController(1, R8VrmFactory::TypeVrm2308, 0u);
    std::shared_ptr<R8VrmController> vrmB7d = resolveController(2, R8VrmFactory::TypeVrm2901, 0u);
    if (!ctx_.transports.ecSmbus || !vrm78a || !vrm78b || !vrmB7d) {
        setStatus(QStringLiteral("arl-mb read failed: missing EC-SMBus or VRM controllers (-ENODEV)."), true);
        return false;
    }
    ArlMbSnapshot snap;
    const S02aStatus st = readArlMb(*ctx_.transports.ecSmbus, *vrm78a, *vrm78b, *vrmB7d, snap);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("readArlMb failed"), st), true);
        return false;
    }
    arlRailReadouts_[0]->setText(QString::number(snap.vcoreMv));
    arlRailReadouts_[1]->setText(QString::number(snap.vccsaMv));
    arlRailReadouts_[2]->setText(QString::number(snap.vccioMv));
    arlRailReadouts_[3]->setText(QString::number(snap.rail1v8CpuMv));
    arlRailReadouts_[4]->setText(QString::number(snap.rail1v8SocMv));
    arlRailReadouts_[5]->setText(QString::number(snap.rail1v8DdrMv));
    arlRailReadouts_[6]->setText(QString::number(snap.rail1v8QuietMv));
    arlRailReadouts_[7]->setText(QString::number(snap.vnnaonMv));
    arlRailReadouts_[8]->setText(QString::number(snap.mcVoltMv));
    arlRailReadouts_[9]->setText(QString::number(snap.rail1v8AMv));
    arlRailReadouts_[10]->setText(QString::number(snap.rail0v82Mv));
    arlTuningReadouts_[0]->setText(QString::number(snap.vcoreLl));
    arlTuningReadouts_[1]->setText(QString::number(snap.vccsaLl));
    arlTuningReadouts_[2]->setText(QString::number(snap.vcoreOcp));
    arlTuningReadouts_[3]->setText(QString::number(snap.vccsaOcp));
    setStatus(QStringLiteral("Read ARL MB snapshot (11 rails + 4 tuning fields)."), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::applyArlMbVoltagesAction() {
    std::shared_ptr<R8VrmController> vrm78a = resolveController(0, R8VrmFactory::TypeVrm2308, 0u);
    std::shared_ptr<R8VrmController> vrm78b = resolveController(1, R8VrmFactory::TypeVrm2308, 0u);
    std::shared_ptr<R8VrmController> vrmB7d = resolveController(2, R8VrmFactory::TypeVrm2901, 0u);
    if (!ctx_.transports.ecSmbus || !vrm78a || !vrm78b || !vrmB7d) {
        setStatus(QStringLiteral("arl-mb apply voltages failed: missing EC-SMBus or VRM controllers (-ENODEV)."), true);
        return false;
    }
    ArlMbVoltageEdits edits;
    QString err;
    if (!parseOptionalIntEdit(arlRailEdits_[0], 0, 5000, edits.hasVcore, edits.vcoreMv, err, "VCore") ||
        !parseOptionalIntEdit(arlRailEdits_[1], 0, 5000, edits.hasVccsa, edits.vccsaMv, err, "VCCSA") ||
        !parseOptionalIntEdit(arlRailEdits_[2], 0, 5000, edits.hasVccio, edits.vccioMv, err, "VCCIO") ||
        !parseOptionalIntEdit(arlRailEdits_[3], 0, 5000, edits.has1v8Cpu, edits.rail1v8CpuMv, err, "1.8V_CPU") ||
        !parseOptionalIntEdit(arlRailEdits_[4], 0, 5000, edits.has1v8Soc, edits.rail1v8SocMv, err, "1.8V_SOC") ||
        !parseOptionalIntEdit(arlRailEdits_[5], 0, 5000, edits.has1v8Ddr, edits.rail1v8DdrMv, err, "1.8V_DDR") ||
        !parseOptionalIntEdit(arlRailEdits_[6], 0, 5000, edits.has1v8Quiet, edits.rail1v8QuietMv, err, "1.8V_Quiet") ||
        !parseOptionalIntEdit(arlRailEdits_[7], 0, 5000, edits.hasVnnaon, edits.vnnaonMv, err, "VNNAON") ||
        !parseOptionalIntEdit(arlRailEdits_[8], 0, 5000, edits.hasMcVolt, edits.mcVoltMv, err, "MC Volt") ||
        !parseOptionalIntEdit(arlRailEdits_[9], 0, 5000, edits.has1v8A, edits.rail1v8AMv, err, "1.8V_A") ||
        !parseOptionalIntEdit(arlRailEdits_[10], 0, 5000, edits.has0v82, edits.rail0v82Mv, err, "0.82V")) {
        setStatus(err, true);
        return false;
    }
    if (!edits.hasVcore && !edits.hasVccsa && !edits.hasVccio && !edits.has1v8Cpu &&
        !edits.has1v8Soc && !edits.has1v8Ddr && !edits.has1v8Quiet && !edits.hasVnnaon &&
        !edits.hasMcVolt && !edits.has1v8A && !edits.has0v82) {
        setStatus(QStringLiteral("arl-mb apply voltages: nothing entered to apply."), true);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm ARL MB Voltage Write"),
                      QStringLiteral("Apply edited ARL MB voltage rails (Safe mode: 1.8V_SOC writes 0x20:3)?"))) {
        return false;
    }
    if (!requireIntelLiveGen(kIntelGenArl, QStringLiteral("arl-mb voltage write"))) return false;
    const S02aStatus st = applyArlMbVoltages(
        *ctx_.transports.ecSmbus, *vrm78a, *vrm78b, *vrmB7d, edits, S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("applyArlMbVoltages failed"), st), true);
        return false;
    }
    setStatus(QStringLiteral("Applied ARL MB voltages."), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::applyArlMbTuningAction() {
    std::shared_ptr<R8VrmController> vrm78a = resolveController(0, R8VrmFactory::TypeVrm2308, 0u);
    std::shared_ptr<R8VrmController> vrm78b = resolveController(1, R8VrmFactory::TypeVrm2308, 0u);
    if (!vrm78a || !vrm78b) {
        setStatus(QStringLiteral("arl-mb apply tuning failed: missing VRM controllers (-ENODEV)."), true);
        return false;
    }
    ArlMbTuningEdits edits;
    QString err;
    if (!parseOptionalIntEdit(arlTuningEdits_[0], 1, 16, edits.hasVcoreLl, edits.vcoreLl, err, "VCore LL") ||
        !parseOptionalIntEdit(arlTuningEdits_[1], 1, 16, edits.hasVccsaLl, edits.vccsaLl, err, "VCCSA LL") ||
        !parseOptionalIntEdit(arlTuningEdits_[2], 0, 65535, edits.hasVcoreOcp, edits.vcoreOcp, err, "VCore OCP") ||
        !parseOptionalIntEdit(arlTuningEdits_[3], 0, 65535, edits.hasVccsaOcp, edits.vccsaOcp, err, "VCCSA OCP")) {
        setStatus(err, true);
        return false;
    }
    if (!edits.hasVcoreLl && !edits.hasVccsaLl && !edits.hasVcoreOcp && !edits.hasVccsaOcp) {
        setStatus(QStringLiteral("arl-mb apply tuning: nothing entered to apply."), true);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm ARL MB Tuning Write"),
                      QStringLiteral("Apply edited Loadline/OCP tuning to ARL MB?"))) {
        return false;
    }
    if (!requireIntelLiveGen(kIntelGenArl, QStringLiteral("arl-mb tuning write"))) return false;
    const S02aStatus st = applyArlMbTuning(*vrm78a, *vrm78b, edits);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("applyArlMbTuning failed"), st), true);
        return false;
    }
    setStatus(QStringLiteral("Applied ARL MB tuning."), false);
    return true;
}

// ---------------------------------------------------------------------------
// 12. nvl-mb Actions (+ nvl-tuners & nvl-vrm-module)
// ---------------------------------------------------------------------------

void R9D04BoardVrmTuningPanel::applyNvlQuietVisibility(bool hideQuiet) {
    const bool show = !hideQuiet;
    if (nvlVccioQuietNameLabel_) nvlVccioQuietNameLabel_->setVisible(show);
    if (nvlVccioQuietValLabel_) nvlVccioQuietValLabel_->setVisible(show);
    if (nvlRailEdits_[3]) nvlRailEdits_[3]->setVisible(show);
    if (nvlVnnQuietNameLabel_) nvlVnnQuietNameLabel_->setVisible(show);
    if (nvlVnnQuietValLabel_) nvlVnnQuietValLabel_->setVisible(show);
    if (nvlRailEdits_[9]) nvlRailEdits_[9]->setVisible(show);
}

bool R9D04BoardVrmTuningPanel::probeNvlMbAction() {
    if (!requireIntelLiveGen(kIntelGenNvl, QStringLiteral("nvl-mb probe"))) return false;
    if (!ctx_.transports.ec || !ctx_.transports.ecSmbus) {
        setStatus(QStringLiteral("nvl-mb probe failed: missing EC or EC-SMBus transport (-ENODEV)."), true);
        return false;
    }
    NvlMbProbeResult probe;
    const S02aStatus st = probeNvlMbCapabilities(
        *ctx_.transports.ec,
        *ctx_.transports.ecSmbus,
        nvlCheckVrmSpin_->value(),
        nvlMaximusCheck_->isChecked(),
        probe,
        S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("probeNvlMbCapabilities failed"), st), true);
        return false;
    }
    lastNvlProbe_ = probe;
    applyNvlQuietVisibility(probe.hideQuietRails);
    nvlProbeStatusLabel_->setText(
        QStringLiteral("0xb56=%1 | word0x39=0x%2 | hideQuiet=%3 | vrmModule=%4")
            .arg(probe.isVrm0xb56 ? QStringLiteral("yes") : QStringLiteral("no"))
            .arg(QString::number(static_cast<unsigned int>(probe.probeWord0x39), 16))
            .arg(probe.hideQuietRails ? QStringLiteral("hidden") : QStringLiteral("visible"))
            .arg(probe.spawnVrmModule ? QStringLiteral("yes") : QStringLiteral("no")));
    setStatus(QStringLiteral("Probed NVL MB capabilities: %1").arg(nvlProbeStatusLabel_->text()), false);
    return true;
}

void R9D04BoardVrmTuningPanel::onNvlVzedcModeToggled() {
    const bool vzedc = nvlVzedcModeCheck_ && nvlVzedcModeCheck_->isChecked();
    // Rails not present on nvl_mb2 (VZEDC): VCCIO_Quiet(3), VCCIO(4), VNNAON(8), VNN_Quiet(9), 0.85V(12), 1.25V(13)
    static const std::size_t kNvlMb1OnlyRails[6] = {3u, 4u, 8u, 9u, 12u, 13u};
    for (std::size_t i = 0; i < 6u; ++i) {
        if (nvlRailEdits_[kNvlMb1OnlyRails[i]]) {
            nvlRailEdits_[kNvlMb1OnlyRails[i]]->setEnabled(!vzedc);
        }
    }
    if (nvlTuningEdits_[0]) nvlTuningEdits_[0]->setEnabled(!vzedc);
    if (nvlVMaxEdit_) nvlVMaxEdit_->setEnabled(!vzedc);
    if (nvlVMinEdit_) nvlVMinEdit_->setEnabled(!vzedc);
    if (nvlMultiRailCheck_) nvlMultiRailCheck_->setEnabled(!vzedc);
}

bool R9D04BoardVrmTuningPanel::readNvlCascaded1v8SocAction() {
    if (!requireIntelLiveGen(kIntelGenNvl, QStringLiteral("nvl-mb 1.8V_SOC read"))) return false;
    const bool vzedc = nvlVzedcModeCheck_ && nvlVzedcModeCheck_->isChecked();
    if (vzedc && ctx_.transports.mbSmbConcrete) {
        (void)ensureMbSmb(ctx_.transports);
    }
    R8SmbusI2cTransport *bus = vzedc ? ctx_.transports.mbSmb.get() : ctx_.transports.ecSmbus.get();
    if (!bus) {
        setStatus(vzedc
                      ? QStringLiteral("Read VZEDC (nvl_mb2) 1.8V_SOC failed: missing MB_SMB (-ENODEV).")
                      : QStringLiteral("Read cascaded 1.8V_SOC failed: missing EC-SMBus (-ENODEV)."),
                  true);
        return false;
    }
    int mv = 0;
    const S02aStatus st = readNvlMbCascaded1v8Soc(*bus, mv);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("readNvlMbCascaded1v8Soc failed"), st), true);
        return false;
    }
    nvlCascaded1v8SocLabel_->setText(QStringLiteral("%1 mV").arg(mv));
    setStatus(QStringLiteral("Read %1 cascaded 1.8V_SOC = %2 mV.")
                  .arg(vzedc ? QStringLiteral("NVL MB2 (VZEDC)") : QStringLiteral("NVL MB"))
                  .arg(mv),
              false);
    return true;
}

bool R9D04BoardVrmTuningPanel::applyNvlMbVoltagesAction() {
    if (nvlVzedcModeCheck_ && nvlVzedcModeCheck_->isChecked()) {
        return applyNvlMb2VoltagesAction();
    }
    const std::uint8_t vrmCode = static_cast<std::uint8_t>(nvlCheckVrmSpin_->value() & 0xff);
    std::shared_ptr<R8VrmController> primaryVrm = resolveController(0, R8VrmFactory::TypeVrm1356, vrmCode);
    std::shared_ptr<R8VrmController> secondaryVrm = resolveController(1, R8VrmFactory::TypeVrm2901, 0u);
    if (!ctx_.transports.ecSmbus || !primaryVrm || !secondaryVrm) {
        setStatus(QStringLiteral("nvl-mb apply voltages failed: missing EC-SMBus or VRM controllers (-ENODEV)."), true);
        return false;
    }
    NvlMbVoltageEdits edits;
    QString err;
    if (!parseOptionalIntEdit(nvlRailEdits_[0], -600, 5000, edits.hasVcore, edits.vcoreMv, err, "VCore") ||
        !parseOptionalIntEdit(nvlRailEdits_[1], -600, 5000, edits.hasGt, edits.gtMv, err, "GT") ||
        !parseOptionalIntEdit(nvlRailEdits_[2], -600, 5000, edits.hasVccsa, edits.vccsaMv, err, "VCCSA") ||
        !parseOptionalIntEdit(nvlRailEdits_[3], 0, 5000, edits.hasVccioQuiet, edits.vccioQuietMv, err, "VCCIO_Quiet") ||
        !parseOptionalIntEdit(nvlRailEdits_[4], 0, 5000, edits.hasVccio, edits.vccioMv, err, "VCCIO") ||
        !parseOptionalIntEdit(nvlRailEdits_[5], 0, 5000, edits.has1v8Cpu, edits.rail1v8CpuMv, err, "1.8V_CPU") ||
        !parseOptionalIntEdit(nvlRailEdits_[6], 0, 5000, edits.has1v8Soc, edits.rail1v8SocMv, err, "1.8V_SOC") ||
        !parseOptionalIntEdit(nvlRailEdits_[7], 0, 5000, edits.has1v8Quiet, edits.rail1v8QuietMv, err, "1.8V_Quiet") ||
        !parseOptionalIntEdit(nvlRailEdits_[8], 0, 5000, edits.hasVnnaon, edits.vnnaonMv, err, "VNNAON") ||
        !parseOptionalIntEdit(nvlRailEdits_[9], 0, 5000, edits.hasVnnQuiet, edits.vnnQuietMv, err, "VNN_Quiet") ||
        !parseOptionalIntEdit(nvlRailEdits_[10], 0, 5000, edits.hasMcVolt, edits.mcVoltMv, err, "MC Volt") ||
        !parseOptionalIntEdit(nvlRailEdits_[11], 0, 5000, edits.has1v8A, edits.rail1v8AMv, err, "1.8V_A") ||
        !parseOptionalIntEdit(nvlRailEdits_[12], 0, 5000, edits.has0v85, edits.rail0v85Mv, err, "0.85V") ||
        !parseOptionalIntEdit(nvlRailEdits_[13], 0, 5000, edits.has1v25, edits.rail1v25Mv, err, "1.25V")) {
        setStatus(err, true);
        return false;
    }
    if (!edits.hasVcore && !edits.hasGt && !edits.hasVccsa && !edits.hasVccioQuiet &&
        !edits.hasVccio && !edits.has1v8Cpu && !edits.has1v8Soc && !edits.has1v8Quiet &&
        !edits.hasVnnaon && !edits.hasVnnQuiet && !edits.hasMcVolt && !edits.has1v8A &&
        !edits.has0v85 && !edits.has1v25) {
        setStatus(QStringLiteral("nvl-mb apply voltages: nothing entered to apply."), true);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm NVL MB Voltage Write"),
                      QStringLiteral("Apply edited NVL MB voltage rails to VRM & EC-SMBus?"))) {
        return false;
    }
    if (!requireIntelLiveGen(kIntelGenNvl, QStringLiteral("nvl-mb voltage write"))) return false;
    const bool is0xb56 = lastNvlProbe_.isVrm0xb56 || (nvlCheckVrmSpin_->value() == 0x16);
    const S02aStatus st = applyNvlMbVoltages(
        *ctx_.transports.ecSmbus,
        *primaryVrm,
        *secondaryVrm,
        is0xb56,
        nvlMultiRailCheck_->isChecked(),
        edits,
        S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("applyNvlMbVoltages failed"), st), true);
        return false;
    }
    setStatus(QStringLiteral("Applied NVL MB voltages."), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::applyNvlMbTuningAction() {
    if (nvlVzedcModeCheck_ && nvlVzedcModeCheck_->isChecked()) {
        return applyNvlMb2TuningAction();
    }
    const std::uint8_t vrmCode = static_cast<std::uint8_t>(nvlCheckVrmSpin_->value() & 0xff);
    std::shared_ptr<R8VrmController> primaryVrm = resolveController(0, R8VrmFactory::TypeVrm1356, vrmCode);
    if (!primaryVrm) {
        setStatus(QStringLiteral("nvl-mb apply tuning failed: missing primary VRM controller (-ENODEV)."), true);
        return false;
    }
    NvlMbTuningEdits edits;
    QString err;
    if (!parseOptionalIntEdit(nvlTuningEdits_[0], -600, 600, edits.hasVcoreOffset, edits.vcoreOffsetMv, err, "VCore Offset") ||
        !parseOptionalIntEdit(nvlTuningEdits_[1], 1, 16, edits.hasVcoreLl, edits.vcoreLl, err, "VCore LL") ||
        !parseOptionalIntEdit(nvlTuningEdits_[2], 1, 16, edits.hasVccsaLl, edits.vccsaLl, err, "VCCSA LL") ||
        !parseOptionalIntEdit(nvlTuningEdits_[3], 0, 65535, edits.hasVcoreOcp, edits.vcoreOcp, err, "VCore OCP") ||
        !parseOptionalIntEdit(nvlTuningEdits_[4], 0, 65535, edits.hasVccsaOcp, edits.vccsaOcp, err, "VCCSA OCP")) {
        setStatus(err, true);
        return false;
    }
    if (!edits.hasVcoreOffset && !edits.hasVcoreLl && !edits.hasVccsaLl &&
        !edits.hasVcoreOcp && !edits.hasVccsaOcp) {
        setStatus(QStringLiteral("nvl-mb apply tuning: nothing entered to apply."), true);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm NVL MB Tuning Write"),
                      QStringLiteral("Apply edited NVL MB Offset/Loadline/OCP tuning?"))) {
        return false;
    }
    if (!requireIntelLiveGen(kIntelGenNvl, QStringLiteral("nvl-mb tuning write"))) return false;
    const S02aStatus st = applyNvlMbTuning(*primaryVrm, edits);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("applyNvlMbTuning failed"), st), true);
        return false;
    }
    setStatus(QStringLiteral("Applied NVL MB tuning."), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::applyNvlMbVLimitsAction() {
    const std::uint8_t vrmCode = static_cast<std::uint8_t>(nvlCheckVrmSpin_->value() & 0xff);
    std::shared_ptr<R8VrmController> primaryVrm = resolveController(0, R8VrmFactory::TypeVrm1356, vrmCode);
    if (!primaryVrm) {
        setStatus(QStringLiteral("nvl-mb apply VLimits failed: missing primary VRM controller (-ENODEV)."), true);
        return false;
    }
    NvlMbVLimitEdits edits;
    QString err;
    if (!parseOptionalIntEdit(nvlVMaxEdit_, 0, 65535, edits.hasVMax, edits.vmaxMv, err, "VMax") ||
        !parseOptionalIntEdit(nvlVMinEdit_, 0, 2000, edits.hasVMin, edits.vminMv, err, "VMin")) {
        setStatus(err, true);
        return false;
    }
    if (!edits.hasVMax && !edits.hasVMin) {
        setStatus(QStringLiteral("nvl-mb apply VLimits: enter VMax and/or VMin."), true);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm NVL MB VLimits Write"),
                      QStringLiteral("Apply VMax/VMin limits to primary NVL VRM?"))) {
        return false;
    }
    if (!requireIntelLiveGen(kIntelGenNvl, QStringLiteral("nvl-mb VLimits write"))) return false;
    const S02aStatus st = applyNvlMbVLimits(*primaryVrm, edits);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("applyNvlMbVLimits failed"), st), true);
        return false;
    }
    setStatus(QStringLiteral("Applied NVL MB VLimits."), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::loadAndApplyNvlVroCsv(const QString &csvText) {
    if (nvlVzedcModeCheck_ && nvlVzedcModeCheck_->isChecked()) {
        return loadAndApplyNvlMb2VroCsv(csvText);
    }
    NvlMbVroProfile profile;
    S02aStatus st = parseNvlMbVroCsv(csvText.toStdString(), profile);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("Invalid 14-row NVL .vro profile"), st), true);
        return false;
    }
    const std::uint8_t vrmCode = static_cast<std::uint8_t>(nvlCheckVrmSpin_->value() & 0xff);
    std::shared_ptr<R8VrmController> primaryVrm = resolveController(0, R8VrmFactory::TypeVrm1356, vrmCode);
    std::shared_ptr<R8VrmController> secondaryVrm = resolveController(1, R8VrmFactory::TypeVrm2901, 0u);
    if (!ctx_.transports.ecSmbus || !primaryVrm || !secondaryVrm) {
        setStatus(QStringLiteral("Apply NVL .vro failed: missing EC-SMBus or VRM controllers (-ENODEV)."), true);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm Apply NVL .vro Profile"),
                      QStringLiteral("Apply 14-row NVL .vro profile (VCore=%1 mV, VCCSA=%2 mV, 1.8V_SOC=%3 mV)?")
                          .arg(QString::fromStdString(boardQtNumber(profile.vcoreMv)))
                          .arg(QString::fromStdString(boardQtNumber(profile.vccsaMv)))
                          .arg(QString::fromStdString(boardQtNumber(profile.rail1v8SocMv))))) {
        return false;
    }
    if (!requireIntelLiveGen(kIntelGenNvl, QStringLiteral("nvl-mb .vro apply"))) return false;
    const bool is0xb56 = lastNvlProbe_.isVrm0xb56 || (nvlCheckVrmSpin_->value() == 0x16);
    st = applyNvlMbVroProfile(
        *ctx_.transports.ecSmbus,
        *primaryVrm,
        *secondaryVrm,
        is0xb56,
        nvlMultiRailCheck_->isChecked(),
        profile,
        S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("applyNvlMbVroProfile failed"), st), true);
        return false;
    }
    setStatus(QStringLiteral("Applied 14-row NVL .vro profile."), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::applyNvlMb2VoltagesAction() {
    const bool useMbSmbVrm = !ctx_.transports.ecSmbus && static_cast<bool>(ctx_.transports.mbSmb);
    std::shared_ptr<R8VrmController> vrmE74 = resolveController(
        0, R8VrmFactory::TypeVrm3701Ec, 0x17u, false, 0u, useMbSmbVrm);
    if (!ctx_.transports.mbSmb || !vrmE74) {
        setStatus(QStringLiteral("nvl-mb2 (VZEDC) apply voltages failed: missing MB_SMB or VRM controller (-ENODEV)."), true);
        return false;
    }
    NvlMb2VoltageEdits edits;
    QString err;
    if (!parseOptionalIntEdit(nvlRailEdits_[0], 0, 2400, edits.hasVcore, edits.vcoreMv, err, "VCore") ||
        !parseOptionalIntEdit(nvlRailEdits_[1], 0, 2000, edits.hasGt, edits.gtMv, err, "GT") ||
        !parseOptionalIntEdit(nvlRailEdits_[2], 0, 2000, edits.hasVccsa, edits.vccsaMv, err, "VCCSA") ||
        !parseOptionalIntEdit(nvlRailEdits_[5], 530, 3070, edits.has1v8Cpu, edits.rail1v8CpuMv, err, "1.8V_CPU") ||
        !parseOptionalIntEdit(nvlRailEdits_[6], 530, 3070, edits.has1v8Soc, edits.rail1v8SocMv, err, "1.8V_SOC") ||
        !parseOptionalIntEdit(nvlRailEdits_[7], 530, 3070, edits.has1v8Quiet, edits.rail1v8QuietMv, err, "1.8V_Quiet") ||
        !parseOptionalIntEdit(nvlRailEdits_[10], 0, 2370, edits.hasMcVolt, edits.mcVoltMv, err, "MC Volt") ||
        !parseOptionalIntEdit(nvlRailEdits_[11], 530, 3070, edits.has1v8A, edits.rail1v8AMv, err, "1.8V_A")) {
        setStatus(err, true);
        return false;
    }
    if (!edits.hasVcore && !edits.hasGt && !edits.hasVccsa && !edits.has1v8Cpu &&
        !edits.has1v8Soc && !edits.has1v8Quiet && !edits.hasMcVolt && !edits.has1v8A) {
        setStatus(QStringLiteral("nvl-mb2 (VZEDC) apply voltages: nothing entered to apply."), true);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm NVL MB2 (VZEDC) Voltage Write"),
                      QStringLiteral("Apply edited VZEDC (nvl_mb2) voltage rails to VRM & MB_SMB?"))) {
        return false;
    }
    if (!requireIntelLiveGen(kIntelGenNvl, QStringLiteral("nvl-mb2 voltage write"))) return false;
    if (ctx_.transports.mbSmbConcrete) {
        (void)ensureMbSmb(ctx_.transports);
        if (useMbSmbVrm) {
            vrmE74 = resolveController(
                0, R8VrmFactory::TypeVrm3701Ec, 0x17u, false, 0u, true);
        }
    }
    const S02aStatus st = applyNvlMb2Voltages(
        *ctx_.transports.mbSmb, *vrmE74, edits, S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("applyNvlMb2Voltages failed"), st), true);
        return false;
    }
    setStatus(QStringLiteral("Applied NVL MB2 (VZEDC) voltages over MB_SMB."), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::applyNvlMb2TuningAction() {
    const bool useMbSmbVrm = !ctx_.transports.ecSmbus && static_cast<bool>(ctx_.transports.mbSmb);
    std::shared_ptr<R8VrmController> vrmE74 = resolveController(
        0, R8VrmFactory::TypeVrm3701Ec, 0x17u, false, 0u, useMbSmbVrm);
    if (!vrmE74) {
        setStatus(QStringLiteral("nvl-mb2 (VZEDC) apply tuning failed: missing VRM controller (-ENODEV)."), true);
        return false;
    }
    NvlMbTuningEdits edits;
    QString err;
    if (!parseOptionalIntEdit(nvlTuningEdits_[1], 1, 16, edits.hasVcoreLl, edits.vcoreLl, err, "VCore LL") ||
        !parseOptionalIntEdit(nvlTuningEdits_[2], 1, 16, edits.hasVccsaLl, edits.vccsaLl, err, "VCCSA LL") ||
        !parseOptionalIntEdit(nvlTuningEdits_[3], 0, 65535, edits.hasVcoreOcp, edits.vcoreOcp, err, "VCore OCP") ||
        !parseOptionalIntEdit(nvlTuningEdits_[4], 0, 65535, edits.hasVccsaOcp, edits.vccsaOcp, err, "VCCSA OCP")) {
        setStatus(err, true);
        return false;
    }
    if (!edits.hasVcoreLl && !edits.hasVccsaLl && !edits.hasVcoreOcp && !edits.hasVccsaOcp) {
        setStatus(QStringLiteral("nvl-mb2 (VZEDC) apply tuning: nothing entered to apply."), true);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm NVL MB2 (VZEDC) Tuning Write"),
                      QStringLiteral("Apply edited VZEDC (nvl_mb2) Loadline/OCP tuning?"))) {
        return false;
    }
    if (!requireIntelLiveGen(kIntelGenNvl, QStringLiteral("nvl-mb2 tuning write"))) return false;
    if (ctx_.transports.mbSmbConcrete) {
        (void)ensureMbSmb(ctx_.transports);
        if (useMbSmbVrm) {
            vrmE74 = resolveController(
                0, R8VrmFactory::TypeVrm3701Ec, 0x17u, false, 0u, true);
        }
    }
    const S02aStatus st = applyNvlMb2Tuning(*vrmE74, edits);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("applyNvlMb2Tuning failed"), st), true);
        return false;
    }
    setStatus(QStringLiteral("Applied NVL MB2 (VZEDC) tuning."), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::loadAndApplyNvlMb2VroCsv(const QString &csvText) {
    NvlMb2VroProfile profile;
    S02aStatus st = parseNvlMb2VroCsv(csvText.toStdString(), profile);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("Invalid 11-row NVL MB2 .vro profile"), st), true);
        return false;
    }
    const bool useMbSmbVrm = !ctx_.transports.ecSmbus && static_cast<bool>(ctx_.transports.mbSmb);
    std::shared_ptr<R8VrmController> vrmE74 = resolveController(
        0, R8VrmFactory::TypeVrm3701Ec, 0x17u, false, 0u, useMbSmbVrm);
    if (!ctx_.transports.mbSmb || !vrmE74) {
        setStatus(QStringLiteral("Apply NVL MB2 .vro failed: missing MB_SMB or VRM controller (-ENODEV)."), true);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm Apply NVL MB2 (VZEDC) .vro Profile"),
                      QStringLiteral("Apply 11-row VZEDC .vro profile (VCore=%1 mV, VCCSA=%2 mV, 1.8V_SOC=%3 mV) over MB_SMB?")
                          .arg(QString::fromStdString(boardQtNumber(profile.vcoreMv)))
                          .arg(QString::fromStdString(boardQtNumber(profile.vccsaMv)))
                          .arg(QString::fromStdString(boardQtNumber(profile.rail1v8SocMv))))) {
        return false;
    }
    if (!requireIntelLiveGen(kIntelGenNvl, QStringLiteral("nvl-mb2 .vro apply"))) return false;
    if (ctx_.transports.mbSmbConcrete) {
        (void)ensureMbSmb(ctx_.transports);
        if (useMbSmbVrm) {
            vrmE74 = resolveController(
                0, R8VrmFactory::TypeVrm3701Ec, 0x17u, false, 0u, true);
        }
    }
    st = applyNvlMb2VroProfile(
        *ctx_.transports.mbSmb, *vrmE74, profile, S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("applyNvlMb2VroProfile failed"), st), true);
        return false;
    }
    setStatus(QStringLiteral("Applied 11-row NVL MB2 (VZEDC) .vro profile over MB_SMB."), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::saveNvlVroFile(const QString &directPath) {
    const bool vzedc = nvlVzedcModeCheck_ && nvlVzedcModeCheck_->isChecked();
    QString err;
    if (!r9SaveTextFileOrPrompt(this,
                                vzedc ? QStringLiteral("Save NVL MB2 (VZEDC) .vro Profile")
                                      : QStringLiteral("Save NVL .vro Profile"),
                                QStringLiteral("VRO Profiles (*.vro *.csv);;All Files (*)"),
                                vzedc ? exportNvlMb2VroCsvText() : exportNvlVroCsvText(),
                                directPath,
                                suppressDialogs_,
                                &err)) {
        if (!err.isEmpty()) setStatus(QStringLiteral("Save .vro failed: %1").arg(err), true);
        return false;
    }
    setStatus(vzedc ? QStringLiteral("Saved 11-row NVL MB2 (VZEDC) .vro profile.")
                    : QStringLiteral("Saved 14-row NVL .vro profile."),
              false);
    return true;
}

bool R9D04BoardVrmTuningPanel::loadNvlVroFile(const QString &directPath) {
    QString path = directPath;
    if (path.isEmpty()) {
        if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) {
            setStatus(QStringLiteral("No .vro file path provided while dialogs are suppressed."), true);
            return false;
        }
        path = QFileDialog::getOpenFileName(
            this,
            QStringLiteral("Load NVL .vro Profile"),
            QString(),
            QStringLiteral("VRO Profiles (*.vro *.csv);;All Files (*)"));
        if (path.isEmpty()) return false;
    }
    QString content;
    QString err;
    if (!r9ReadBoundedUtf8File(path, content, 4u * 1024u * 1024u, &err)) {
        setStatus(QStringLiteral("Read .vro failed: %1").arg(err), true);
        return false;
    }
    return (nvlVzedcModeCheck_ && nvlVzedcModeCheck_->isChecked())
        ? loadAndApplyNvlMb2VroCsv(content)
        : loadAndApplyNvlVroCsv(content);
}

void R9D04BoardVrmTuningPanel::onLoadNvlVroClicked() { (void)loadNvlVroFile(QString()); }
void R9D04BoardVrmTuningPanel::onSaveNvlVroClicked() { (void)saveNvlVroFile(QString()); }

bool R9D04BoardVrmTuningPanel::readNvlTunersAction() {
    if (!requireIntelLiveGen(kIntelGenNvl, QStringLiteral("nvl-tuners read"))) return false;
    if (!ctx_.transports.ec || !ctx_.transports.ecSmbus) {
        setStatus(QStringLiteral("Read NVL Tuners failed: missing EC or EC-SMBus (-ENODEV)."), true);
        return false;
    }
    NvlTunersState stVal;
    const S02aStatus st = readNvlTuners(*ctx_.transports.ec, *ctx_.transports.ecSmbus, stVal);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("readNvlTuners failed"), st), true);
        return false;
    }
    nvlTunerCuDie1Check_->setChecked(stVal.cuDie1Enable);
    nvlTunerCuDie0Check_->setChecked(stVal.cuDie0Enable);
    nvlTunerHubDieCheck_->setChecked(stVal.hubDieEnable);
    nvlTunerLn2Check_->setChecked(stVal.ln2Ctl2Enable);
    nvlTunerCuDie0BoostSpin_->setValue(stVal.cuDie0VBoost);
    nvlTunerHubDieBoostSpin_->setValue(stVal.hubDieVBoost);
    nvlTunerCuDie1BoostSpin_->setValue(stVal.cuDie1VBoost);
    setStatus(QStringLiteral("Read NVL Tuners state."), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::applyNvlTunersAction() {
    if (!ctx_.transports.ec || !ctx_.transports.ecSmbus) {
        setStatus(QStringLiteral("Apply NVL Tuners failed: missing EC or EC-SMBus (-ENODEV)."), true);
        return false;
    }
    NvlTunersState cfg;
    cfg.cuDie1Enable = nvlTunerCuDie1Check_->isChecked();
    cfg.cuDie0Enable = nvlTunerCuDie0Check_->isChecked();
    cfg.hubDieEnable = nvlTunerHubDieCheck_->isChecked();
    cfg.ln2Ctl2Enable = nvlTunerLn2Check_->isChecked();
    cfg.cuDie0VBoost = nvlTunerCuDie0BoostSpin_->value();
    cfg.hubDieVBoost = nvlTunerHubDieBoostSpin_->value();
    cfg.cuDie1VBoost = nvlTunerCuDie1BoostSpin_->value();

    if (!confirmWrite(QStringLiteral("Confirm NVL Tuners Write"),
                      QStringLiteral("Write NVL Tuners enable bits and VBoost DAC values?"))) {
        return false;
    }
    if (!requireIntelLiveGen(kIntelGenNvl, QStringLiteral("nvl-tuners write"))) return false;
    const S02aStatus st = applyNvlTuners(
        *ctx_.transports.ec, *ctx_.transports.ecSmbus, cfg, S02aExecMode::SafeHardwareWrite);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("applyNvlTuners failed"), st), true);
        return false;
    }
    setStatus(QStringLiteral("Applied NVL Tuners."), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::readNvlVrmModuleAction() {
    if (!requireIntelLiveGen(kIntelGenNvl, QStringLiteral("nvl-vrm-module read"))) return false;
    std::shared_ptr<R8VrmController> vrm = resolveController(0, R8VrmFactory::TypeVrm1356, 0x15u);
    if (!vrm) {
        setStatus(QStringLiteral("Read NVL VRM Module failed: missing VRM1356 controller (-ENODEV)."), true);
        return false;
    }
    NvlVrmModuleState state;
    const S02aStatus st = readNvlVrmModule(*vrm, state);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("readNvlVrmModule failed"), st), true);
        return false;
    }
    nvlModVMinSpin_->setValue(state.vminMv);
    nvlModVMaxSpin_->setValue(state.vmaxMv);
    nvlModGamerLlSpin_->setValue(state.gamerLlMOhm);
    nvlModIoutScaleSpin_->setValue(state.ioutScaleIdx);
    nvlModTempScaleSpin_->setValue(state.tempScaleIdx);
    nvlModSlewUpSpin_->setValue(state.slewUpIdx);
    nvlModSlewDownSpin_->setValue(state.slewDownIdx);
    setStatus(QStringLiteral("Read NVL VRM1356 Module state."), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::applyNvlVrmModuleAction() {
    std::shared_ptr<R8VrmController> vrm = resolveController(0, R8VrmFactory::TypeVrm1356, 0x15u);
    if (!vrm) {
        setStatus(QStringLiteral("Apply NVL VRM Module failed: missing VRM1356 controller (-ENODEV)."), true);
        return false;
    }
    NvlVrmModuleState cfg;
    cfg.vminMv = nvlModVMinSpin_->value();
    cfg.vmaxMv = nvlModVMaxSpin_->value();
    cfg.gamerLlMOhm = nvlModGamerLlSpin_->value();
    cfg.ioutScaleIdx = static_cast<std::uint8_t>(nvlModIoutScaleSpin_->value());
    cfg.tempScaleIdx = static_cast<std::uint8_t>(nvlModTempScaleSpin_->value());
    cfg.slewUpIdx = static_cast<std::uint8_t>(nvlModSlewUpSpin_->value());
    cfg.slewDownIdx = static_cast<std::uint8_t>(nvlModSlewDownSpin_->value());

    if (!confirmWrite(QStringLiteral("Confirm NVL VRM1356 Module Write"),
                      QStringLiteral("Write VMin/VMax/GamerLL/Scale/Slew to NVL VRM1356?"))) {
        return false;
    }
    if (!requireIntelLiveGen(kIntelGenNvl, QStringLiteral("nvl-vrm-module write"))) return false;
    const S02aStatus st = applyNvlVrmModule(*vrm, cfg);
    if (st.error != 0) {
        setStatus(formatS02aError(QStringLiteral("applyNvlVrmModule failed"), st), true);
        return false;
    }
    setStatus(QStringLiteral("Applied NVL VRM1356 Module settings."), false);
    return true;
}

// ---------------------------------------------------------------------------
// Offline Capture JSON Load & Export
// ---------------------------------------------------------------------------

bool R9D04BoardVrmTuningPanel::loadOfflineCaptureJson(const QString &jsonText) {
    if (jsonText.trimmed().isEmpty()) {
        setStatus(QStringLiteral("Offline capture JSON is empty."), true);
        return false;
    }
    const BoardPanelResult res = decodeBoardPanelCapture(jsonText.toStdString());
    if (res.error != 0) {
        setStatus(QStringLiteral("Offline capture decode failed (%1): %2")
                      .arg(res.error)
                      .arg(QString::fromStdString(res.detail)),
                  true);
        return false;
    }

    captureMetaLabel_->setText(
        QStringLiteral("Board: %1 | Panel: %2 | Action: %3 | %4")
            .arg(QString::fromStdString(res.board),
                 QString::fromStdString(res.panel),
                 QString::fromStdString(res.action),
                 QString::fromStdString(res.detail)));

    captureTable_->setRowCount(static_cast<int>(res.fields.size()));
    for (std::size_t i = 0; i < res.fields.size(); ++i) {
        const BoardPanelField &f = res.fields[i];
        const int row = static_cast<int>(i);
        captureTable_->setItem(row, 0, new QTableWidgetItem(QString::fromStdString(f.control)));
        captureTable_->setItem(row, 1, new QTableWidgetItem(QString::fromStdString(f.label)));
        captureTable_->setItem(row, 2, new QTableWidgetItem(QString::fromStdString(f.raw)));
        captureTable_->setItem(row, 3, new QTableWidgetItem(QString::fromStdString(f.display)));
        captureTable_->setItem(row, 4, new QTableWidgetItem(f.visible ? QStringLiteral("true") : QStringLiteral("false")));
    }

    // Hydrate matching live tabs in read-only offline preview mode (zero hardware writes!).
    if (res.action == "vlatch-read") {
        for (std::size_t i = 0; i < res.fields.size(); ++i) {
            if (res.fields[i].control == "label_4") {
                vlatchVMinLabel_->setText(QString::fromStdString(res.fields[i].display));
            } else if (res.fields[i].control == "label_5") {
                vlatchVMaxLabel_->setText(QString::fromStdString(res.fields[i].display));
            } else if (res.fields[i].control == "label_6") {
                vlatchPkToPkLabel_->setText(QString::fromStdString(res.fields[i].display));
            }
        }
    } else if (res.action == "nvl-mb") {
        for (std::size_t i = 0; i < res.fields.size(); ++i) {
            if (res.fields[i].control == "hide_quiet_rails") {
                const bool hide = (res.fields[i].raw == "1");
                lastNvlProbe_.hideQuietRails = hide;
                applyNvlQuietVisibility(hide);
                nvlProbeStatusLabel_->setText(
                    hide ? QStringLiteral("Offline capture: 0x8469 quiet rails hidden")
                         : QStringLiteral("Offline capture: quiet rails visible"));
            }
        }
    } else if (res.action == "fan-control") {
        QJsonParseError perr;
        const QJsonDocument doc = QJsonDocument::fromJson(jsonText.toUtf8(), &perr);
        if (perr.error == QJsonParseError::NoError && doc.isObject()) {
            const QJsonObject inputs = doc.object().value(QStringLiteral("inputs")).toObject();
            if (inputs.contains(QStringLiteral("csv")) && inputs.value(QStringLiteral("csv")).isString()) {
                (void)importFanProfileCsv(inputs.value(QStringLiteral("csv")).toString());
            }
        }
    }

    setStatus(QStringLiteral("Loaded offline capture '%1/%2' (%3 field(s)).")
                  .arg(QString::fromStdString(res.board),
                       QString::fromStdString(res.action))
                  .arg(static_cast<int>(res.fields.size())),
              false);
    return true;
}

bool R9D04BoardVrmTuningPanel::loadOfflineCaptureFile(const QString &directPath) {
    QString path = directPath;
    if (path.isEmpty()) {
        if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) {
            setStatus(QStringLiteral("No capture file path provided while dialogs are suppressed."), true);
            return false;
        }
        path = QFileDialog::getOpenFileName(
            this,
            QStringLiteral("Load Offline Board/VRM Capture JSON"),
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
    return loadOfflineCaptureJson(content);
}

bool R9D04BoardVrmTuningPanel::exportCaptureJson(const QString &directPath) {
    QString err;
    if (!r9SaveTextFileOrPrompt(this,
                                QStringLiteral("Export Capture Table JSON"),
                                QStringLiteral("JSON Files (*.json);;All Files (*)"),
                                r9ExportTableToJson(captureTable_),
                                directPath,
                                suppressDialogs_,
                                &err)) {
        if (!err.isEmpty()) setStatus(QStringLiteral("Export JSON failed: %1").arg(err), true);
        return false;
    }
    setStatus(QStringLiteral("Exported capture table JSON."), false);
    return true;
}

bool R9D04BoardVrmTuningPanel::exportCaptureCsv(const QString &directPath) {
    QString err;
    if (!r9SaveTextFileOrPrompt(this,
                                QStringLiteral("Export Capture Table CSV"),
                                QStringLiteral("CSV Files (*.csv);;All Files (*)"),
                                r9ExportTableToCsv(captureTable_),
                                directPath,
                                suppressDialogs_,
                                &err)) {
        if (!err.isEmpty()) setStatus(QStringLiteral("Export CSV failed: %1").arg(err), true);
        return false;
    }
    setStatus(QStringLiteral("Exported capture table CSV."), false);
    return true;
}

void R9D04BoardVrmTuningPanel::onLoadCaptureClicked() { (void)loadOfflineCaptureFile(QString()); }
void R9D04BoardVrmTuningPanel::onExportCaptureJsonClicked() { (void)exportCaptureJson(QString()); }
void R9D04BoardVrmTuningPanel::onExportCaptureCsvClicked() { (void)exportCaptureCsv(QString()); }

// ---------------------------------------------------------------------------
// Convenience Mount Helper
// ---------------------------------------------------------------------------

void addR9D04Tabs(QTabWidget *tabs, const R9PanelLiveContext &ctx) {
    if (!tabs) return;
    tabs->addTab(new R9D04VrmMonitorPanel(ctx, tabs), QStringLiteral("VRM Monitor (RO)"));
    tabs->addTab(new R9D04BoardVrmTuningPanel(ctx, tabs), QStringLiteral("Board & VRM Tuning"));
}

} } // namespace octool::gui
