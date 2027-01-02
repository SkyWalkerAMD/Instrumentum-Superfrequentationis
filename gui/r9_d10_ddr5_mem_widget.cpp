// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d10_ddr5_mem_widget.h"

#include "core/amd_umc.h"
#include "core/board_panel_registry.h"
#include "core/bounded_json.h"

#include <QAbstractItemView>
#include <QByteArray>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFileDialog>
#include <QFont>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QProgressBar>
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
#include <cctype>
#include <cerrno>
#include <cstring>
#ifdef __linux__
#include <dirent.h>
#include <fstream>
#endif
#include <exception>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace octool { namespace gui {
namespace {

QString fmtHexByte(std::uint8_t val) {
    return QStringLiteral("0x") +
           QStringLiteral("%1").arg(static_cast<unsigned>(val), 2, 16, QLatin1Char('0')).toUpper();
}

QString fmtHexU32(std::uint32_t val) {
    return QStringLiteral("0x") +
           QStringLiteral("%1").arg(static_cast<qulonglong>(val), 8, 16, QLatin1Char('0')).toUpper();
}

QString fmtHexU64(std::uint64_t val) {
    return QStringLiteral("0x") +
           QStringLiteral("%1").arg(static_cast<qulonglong>(val), 0, 16).toUpper();
}

QString fmtBinaryByte(std::uint8_t val) {
    return QStringLiteral("%1").arg(static_cast<unsigned>(val), 8, 2, QLatin1Char('0'));
}

QString errnoHint(int rc) {
    const int absErr = rc < 0 ? -rc : rc;
    switch (absErr) {
    case 0: return QStringLiteral("OK");
    case EINVAL: return QStringLiteral("EINVAL (-22)");
    case ENOENT: return QStringLiteral("ENOENT (-2)");
    case EIO: return QStringLiteral("EIO (-5)");
    case ENXIO: return QStringLiteral("ENXIO (-6)");
    case EACCES: return QStringLiteral("EACCES (-13)");
    case ENODEV: return QStringLiteral("ENODEV (-19)");
    case ENODATA: return QStringLiteral("ENODATA (-61)");
    case ERANGE: return QStringLiteral("ERANGE (-34)");
    case EPERM: return QStringLiteral("EPERM (-1)");
    case ETIMEDOUT: return QStringLiteral("ETIMEDOUT (-110)");
    case ECANCELED: return QStringLiteral("ECANCELED (-125)");
    case ENOTSUP: return QStringLiteral("ENOTSUP");
    default: return QStringLiteral("err=%1").arg(rc);
    }
}

bool parseHexStrictU64(const QString &raw, std::uint64_t maxVal, std::uint64_t &out) {
    out = 0u;
    QString s = raw.trimmed();
    if (s.startsWith(QStringLiteral("0x")) || s.startsWith(QStringLiteral("0X"))) {
        s = s.mid(2);
    }
    if (s.isEmpty() || s.size() > 16) {
        return false;
    }
    for (int i = 0; i < s.size(); ++i) {
        const QChar c = s.at(i);
        const bool isHex = (c >= QLatin1Char('0') && c <= QLatin1Char('9')) ||
                           (c >= QLatin1Char('a') && c <= QLatin1Char('f')) ||
                           (c >= QLatin1Char('A') && c <= QLatin1Char('F'));
        if (!isHex) return false;
    }
    bool ok = false;
    const qulonglong v = s.toULongLong(&ok, 16);
    if (!ok || static_cast<std::uint64_t>(v) > maxVal) {
        return false;
    }
    out = static_cast<std::uint64_t>(v);
    return true;
}

bool parseHexByte(const QString &raw, std::uint8_t &out) {
    std::uint64_t v = 0u;
    if (!parseHexStrictU64(raw, 0xFFu, v)) return false;
    out = static_cast<std::uint8_t>(v);
    return true;
}

bool parseHexByteStream(const QString &text,
                        std::vector<std::uint8_t> &out,
                        QString &errorOut) {
    out.clear();
    errorOut.clear();

    // Strip line comments (# or //) and collect non-empty tokens portably for Qt 5.12+.
    const QStringList lines = text.split(QLatin1Char('\n'));
    QString cleaned;
    cleaned.reserve(text.size());
    for (int li = 0; li < lines.size(); ++li) {
        QString line = lines.at(li);
        const int hashIdx = line.indexOf(QLatin1Char('#'));
        if (hashIdx >= 0) line = line.left(hashIdx);
        const int slashIdx = line.indexOf(QStringLiteral("//"));
        if (slashIdx >= 0) line = line.left(slashIdx);
        cleaned.append(line);
        cleaned.append(QLatin1Char(' '));
    }

    QStringList tokens;
    QString current;
    for (int i = 0; i < cleaned.size(); ++i) {
        const QChar c = cleaned.at(i);
        const bool sep = c.isSpace() || c == QLatin1Char(',') ||
                         c == QLatin1Char(';') || c == QLatin1Char(':');
        if (sep) {
            if (!current.isEmpty()) {
                tokens.push_back(current);
                current.clear();
            }
        } else {
            current.append(c);
        }
    }
    if (!current.isEmpty()) {
        tokens.push_back(current);
    }

    if (tokens.isEmpty()) {
        errorOut = QStringLiteral("No hex bytes provided");
        return false;
    }

    for (int ti = 0; ti < tokens.size(); ++ti) {
        QString tok = tokens.at(ti);
        if (tok.startsWith(QStringLiteral("0x")) || tok.startsWith(QStringLiteral("0X"))) {
            tok = tok.mid(2);
        }
        if (tok.isEmpty()) {
            errorOut = QStringLiteral("Empty hex token");
            return false;
        }
        if (tok.size() <= 2) {
            std::uint8_t b = 0u;
            if (!parseHexByte(tok, b)) {
                errorOut = QStringLiteral("Invalid hex byte: %1").arg(tokens.at(ti));
                return false;
            }
            out.push_back(b);
        } else {
            if ((tok.size() % 2) != 0) {
                errorOut = QStringLiteral("Odd-length hex string: %1").arg(tokens.at(ti));
                return false;
            }
            for (int p = 0; p < tok.size(); p += 2) {
                std::uint8_t b = 0u;
                if (!parseHexByte(tok.mid(p, 2), b)) {
                    errorOut = QStringLiteral("Invalid hex pair in token: %1").arg(tokens.at(ti));
                    return false;
                }
                out.push_back(b);
            }
        }
    }
    return true;
}

static const unsigned kAutoAddrSentinel = 0x100u;

bool isComboAutoAddr(const QComboBox *combo) {
    if (!combo) return false;
    const QVariant v = combo->currentData();
    return v.isValid() && v.toUInt() == kAutoAddrSentinel;
}

std::uint8_t comboAddrByte(const QComboBox *combo, std::uint8_t fallback) {
    if (!combo) return fallback;
    const QVariant v = combo->currentData();
    if (v.isValid()) {
        const unsigned raw = v.toUInt();
        if (raw == kAutoAddrSentinel) return fallback;
        return static_cast<std::uint8_t>(raw & 0xFFu);
    }
    std::uint8_t parsed = fallback;
    if (parseHexByte(combo->currentText(), parsed)) {
        return parsed;
    }
    return fallback;
}

void populateEvenAddressCombo(QComboBox *combo, std::uint8_t firstAddr, std::uint8_t lastAddr) {
    combo->clear();
    for (unsigned a = firstAddr; a <= lastAddr; a += 2u) {
        const std::uint8_t byteVal = static_cast<std::uint8_t>(a);
        combo->addItem(fmtHexByte(byteVal), QVariant(static_cast<unsigned>(byteVal)));
    }
}

void populateEvenAddressComboWithAuto(QComboBox *combo, std::uint8_t firstAddr, std::uint8_t lastAddr) {
    populateEvenAddressCombo(combo, firstAddr, lastAddr);
    combo->addItem(QStringLiteral("Auto (%1..%2)").arg(fmtHexByte(firstAddr), fmtHexByte(lastAddr)),
                   QVariant(kAutoAddrSentinel));
}

std::vector<std::uint8_t> probeEvenAddressRange(core::R8SmbusI2cTransport &bus,
                                                std::uint8_t firstAddr,
                                                std::uint8_t lastAddr) {
    std::vector<std::uint8_t> found;
    for (unsigned a = firstAddr; a <= lastAddr; a += 2u) {
        const std::uint8_t byteVal = static_cast<std::uint8_t>(a);
        if (bus.probeAddress(byteVal) == core::R8BusProbeStatus::Hit) {
            found.push_back(byteVal);
        }
    }
    return found;
}

QString joinHexAddrs(const std::vector<std::uint8_t> &addrs) {
    QStringList names;
    for (std::size_t i = 0; i < addrs.size(); ++i) {
        names.push_back(fmtHexByte(addrs[i]));
    }
    return names.join(QStringLiteral(", "));
}

void configureReadOnlyTable(QTableWidget *table, const QStringList &headers) {
    table->setColumnCount(headers.size());
    table->setHorizontalHeaderLabels(headers);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setAlternatingRowColors(true);
    table->verticalHeader()->hide();
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    table->horizontalHeader()->setStretchLastSection(true);
}

void appendKvRow(QTableWidget *table, const QString &k, const QString &v, const QString &note = QString()) {
    const int row = table->rowCount();
    table->insertRow(row);
    table->setItem(row, 0, new QTableWidgetItem(k));
    table->setItem(row, 1, new QTableWidgetItem(v));
    if (table->columnCount() > 2) {
        table->setItem(row, 2, new QTableWidgetItem(note));
    }
}

void setReadOnlyItem(QTableWidget *table, int row, int col, const QString &text) {
    auto *item = new QTableWidgetItem(text);
    item->setFlags(item->flags() & ~Qt::ItemIsEditable);
    table->setItem(row, col, item);
}

QFont makeMonoFont() {
    QFont f(QStringLiteral("Monospace"));
    f.setStyleHint(QFont::TypeWriter);
    f.setPointSize(9);
    return f;
}

const char *ckdOffsetDescription(std::uint8_t off) {
    switch (off) {
    case 0x00u: return "RW00 Host Interface / Output Enable";
    case 0x01u: return "RW01 QCK0_A / QCK1_A Output Drive";
    case 0x02u: return "RW02 QCK0_B / QCK1_B Output Drive";
    case 0x03u: return "RW03 QCK0_A / QCK1_A Slew Rate";
    case 0x04u: return "RW04 QCK0_B / QCK1_B Slew Rate";
    case 0x05u: return "RW05 PLL Operating Mode";
    case 0x06u: return "RW06 Input Clock / Termination";
    case 0x07u: return "RW07 Clock Phase Control";
    case 0x28u: return "RW28 Vendor Control 0";
    case 0x29u: return "RW29 Vendor Control 1";
    default: return "CKD Configuration Register";
    }
}

class OwnedAmdFchSpd5118Transport final : public core::R8Spd5118Transport {
public:
    OwnedAmdFchSpd5118Transport(std::shared_ptr<core::R8LowLevelBus> lowLevel,
                                const core::R8AmdFchSmbConfig &cfg,
                                core::R8Clock &clk,
                                core::R8EcTransport *ecMux,
                                bool releaseEcMux)
        : lowLevel_(std::move(lowLevel)),
          fchSmb_(*lowLevel_, cfg),
          spdBus_(fchSmb_, clk, ecMux, releaseEcMux) {}

    int readHubReg(std::uint8_t addr, std::uint8_t mr, std::uint8_t &out) override {
        return spdBus_.readHubReg(addr, mr, out);
    }
    int writeHubReg(std::uint8_t addr, std::uint8_t mr, std::uint8_t val) override {
        return spdBus_.writeHubReg(addr, mr, val);
    }
    int readNvmByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t &out) override {
        return spdBus_.readNvmByte(addr, reg, out);
    }
    int writeNvmByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t val) override {
        return spdBus_.writeNvmByte(addr, reg, val);
    }
    core::R8Clock &clock() override { return spdBus_.clock(); }

private:
    std::shared_ptr<core::R8LowLevelBus> lowLevel_;
    core::R8AmdFchSmbTransport fchSmb_;
    core::AmdSpd5118Transport spdBus_;
};

int readHostPciVendorGui(const core::R9LiveTransportBundle &bundle,
                         std::uint32_t &pciIdOut,
                         std::uint16_t &vendorOut) {
    pciIdOut = 0u;
    vendorOut = 0xFFFFu;
    if (!bundle.lowLevel) return -ENODEV;
    const int rc = bundle.lowLevel->pciRead(0u, 0u, 0u, 0x00u, 4, pciIdOut);
    if (rc != 0) return rc;
    vendorOut = static_cast<std::uint16_t>(pciIdOut & 0xFFFFu);
    return 0;
}

bool isAmdHostPlatform(const core::R9LiveTransportBundle &bundle) {
    std::uint32_t idReg = 0u;
    std::uint16_t vendor = 0xFFFFu;
    if (readHostPciVendorGui(bundle, idReg, vendor) != 0) {
        return false;
    }
    return (idReg != 0xFFFFFFFFu && (vendor == 0x1022u || vendor == 0x1002u));
}

bool isIntelHostPlatform(const core::R9LiveTransportBundle &bundle,
                         std::uint32_t *pciIdOut = nullptr,
                         std::uint16_t *vendorOut = nullptr) {
    std::uint32_t idReg = 0u;
    std::uint16_t vendor = 0xFFFFu;
    if (readHostPciVendorGui(bundle, idReg, vendor) != 0) {
        return false;
    }
    if (pciIdOut) *pciIdOut = idReg;
    if (vendorOut) *vendorOut = vendor;
    return (idReg != 0xFFFFFFFFu && vendor == 0x8086u);
}

const char kRcdEcSmbusRefusal[] =
    "DDR5 RCD is not wired to ASUS EC SMBus Port 1 (0xBC/0xBE are motherboard VRMs)";
const char kSprServerI3cLockedDiagnostic[] =
    "No DDR5 SPD/PMIC/RCD devices on PCH SMBus; on Xeon SPR-WS/EMR/GNR "
    "(W790/Eagle Stream), RDIMM SPD/PMIC/RCD sit on CPU-internal I3C "
    "controllers which are BIOS SAI-locked to the host OS after POST.";

bool isIntelServerHedtPciGui(std::uint32_t pciId) {
    if (pciId == 0xFFFFFFFFu) return false;
    const std::uint16_t vid = static_cast<std::uint16_t>(pciId & 0xFFFFu);
    const std::uint16_t did = static_cast<std::uint16_t>((pciId >> 16u) & 0xFFFFu);
    return (vid == 0x8086u && did >= 0x09A0u && did <= 0x09B0u);
}

bool hasLiveCpuidLeaf1Gui(const core::R9LiveTransportBundle &bundle) {
    if (!bundle.lowLevel) return false;
    const core::CpuIdReply r1 = bundle.lowLevel->cpuid(0u, 0x00000001u, 0u);
    return (r1.error == 0 && r1.words[0] != 0u);
}

bool isIntelSprEmrHostGui(const core::R9LiveTransportBundle &bundle,
                          std::string *genDetailOut = nullptr) {
    if (genDetailOut) genDetailOut->clear();
    if (!hasLiveCpuidLeaf1Gui(bundle)) return false;
    return core::r9RequireIntelLiveGen(
               bundle, core::kIntelGenSpr | core::kIntelGenEmr, genDetailOut) == 0;
}

bool isIntelSprEmrGnrServerHostGui(const core::R9LiveTransportBundle &bundle) {
    if (!bundle.lowLevel) return false;
    if (core::r9RequireIntelLiveHost(bundle) != 0) return false;
    if (hasLiveCpuidLeaf1Gui(bundle) &&
        core::r9RequireIntelLiveGen(
            bundle,
            core::kIntelGenSpr | core::kIntelGenEmr | core::kIntelGenGnr) == 0) {
        return true;
    }
    std::uint32_t pciId = 0u;
    std::uint16_t vendor = 0xFFFFu;
    if (readHostPciVendorGui(bundle, pciId, vendor) == 0 && isIntelServerHedtPciGui(pciId)) {
        return true;
    }
    return false;
}

int guardDimmFlexLiveHostGui(const core::R9LiveTransportBundle &bundle,
                             bool isWrite,
                             QString &detailOut) {
    detailOut.clear();
    const QString op = isWrite ? QStringLiteral("write") : QStringLiteral("read");
    std::string cpuVendor;
    const int intelRc = core::r9RequireIntelLiveHost(bundle, &cpuVendor);
    if (intelRc != 0) {
        detailOut = cpuVendor.empty()
            ? QStringLiteral("DIMM Flex %1 refused: Intel-only feature on non-Intel host (-ENODEV).").arg(op)
            : QStringLiteral("DIMM Flex %1 refused: Intel-only feature on non-Intel host (%2, -ENODEV).")
                  .arg(op, QString::fromStdString(cpuVendor));
        return intelRc;
    }

    static const std::uint32_t kAllowedGens =
        core::kIntelGenAdlRpl | core::kIntelGenArl | core::kIntelGenNvl;
    std::string genDetail;
    const int genRc = core::r9RequireIntelLiveGen(bundle, kAllowedGens, &genDetail);
    if (genRc != 0) {
        detailOut = genDetail.empty()
            ? QStringLiteral("DIMM Flex %1 refused: only supported on Intel ADL/RPL, ARL, and NVL client platforms (-ENODEV).").arg(op)
            : QStringLiteral("DIMM Flex %1 refused: only supported on Intel ADL/RPL, ARL, and NVL client platforms (detected %2, -ENODEV).")
                  .arg(op, QString::fromStdString(genDetail));
        return genRc;
    }

    if (bundle.lowLevel) {
        std::uint32_t pciId = 0u;
        std::uint16_t vendor = 0xFFFFu;
        if (readHostPciVendorGui(bundle, pciId, vendor) == 0 && isIntelServerHedtPciGui(pciId)) {
            detailOut = QStringLiteral("DIMM Flex %1 refused: unsupported Intel Xeon/HEDT server platform (PCI 00:00.0 %2, -ENODEV).")
                            .arg(op, fmtHexU32(pciId));
            return -ENODEV;
        }
    }
    return 0;
}

void populateSprImcTopologyTable(QTableWidget *table, const core::SprImcTopology &topo) {
    if (!table) return;
    table->setRowCount(0);
    appendKvRow(table, QStringLiteral("Platform"),
                QStringLiteral("Intel Xeon SPR-WS / EMR (IMC Topology, Read-Only)"),
                QStringLiteral("UBOX %1:00.1 PCI %2")
                    .arg(fmtHexByte(topo.uboxBus), fmtHexU32(topo.uboxPciId)));
    appendKvRow(table, QStringLiteral("Primary Timings Supported"),
                QStringLiteral("false (not exposed)"),
                QStringLiteral("SPR primary timing CSRs are NDA-gated; showing public IMC BARs & DIMMMTR/MCMTR"));
    appendKvRow(table, QStringLiteral("UBOX MMIO_BASE (0xD0)"),
                fmtHexU64(topo.mmioBase),
                QStringLiteral("raw=%1").arg(fmtHexU32(topo.mmioBaseReg)));
    appendKvRow(table, QStringLiteral("ECC Enabled"),
                topo.eccEnabled ? QStringLiteral("Enabled") : QStringLiteral("Disabled"),
                QStringLiteral("MCMTR (+0x20EF8) bit 2"));
    appendKvRow(table, QStringLiteral("Populated DIMMs"),
                QString::number(static_cast<qulonglong>(topo.populatedDimms.size())),
                QStringLiteral("DIMMMTR (+0x2080C/+0x20810, Ch1 +0x8000)"));
    for (std::size_t i = 0; i < 4u; ++i) {
        const core::SprImcController &c = topo.mcs[i];
        QString valStr;
        QString noteStr;
        if (!c.enabled) {
            valStr = QStringLiteral("Disabled");
            noteStr = QStringLiteral("bar_reg=%1").arg(fmtHexU32(c.barRegRaw));
        } else if (c.clockGated) {
            valStr = QStringLiteral("%1 (clock-gated)").arg(fmtHexU64(c.memBar));
            noteStr = QStringLiteral("MCMTR=0xFFFFFFFF (empty/gated MC)");
        } else {
            valStr = fmtHexU64(c.memBar);
            noteStr = QStringLiteral("MCMTR=%1 (close_pg=%2, ecc=%3, normal=%4)")
                          .arg(fmtHexU32(c.mcmtrRaw))
                          .arg(c.closePage ? 1 : 0)
                          .arg(c.eccEnabled ? 1 : 0)
                          .arg(c.normalMode ? 1 : 0);
        }
        appendKvRow(table, QStringLiteral("MEM%1_BAR").arg(static_cast<unsigned>(c.index)), valStr, noteStr);
    }
    for (std::size_t i = 0; i < topo.populatedDimms.size(); ++i) {
        const core::SprImcDimmSlot &d = topo.populatedDimms[i];
        appendKvRow(table,
                    QStringLiteral("DIMM MC%1 Ch%2 Slot%3")
                        .arg(static_cast<unsigned>(d.mc))
                        .arg(static_cast<unsigned>(d.channel))
                        .arg(static_cast<unsigned>(d.slot)),
                    QStringLiteral("%1R (Populated)").arg(static_cast<unsigned>(d.ranks)),
                    QStringLiteral("DIMMMTR=%1").arg(fmtHexU32(d.dimmmtrRaw)));
    }
}

void populateAmdUmcMemtimeTable(QTableWidget *table, const core::AmdUmcMemtimeSnapshot &umc) {
    if (!table) return;
    table->setRowCount(0);
    QStringList bankList;
    for (std::size_t i = 0; i < umc.banks.size(); ++i) {
        bankList.push_back(QString::number(umc.banks[i].bank));
    }
    appendKvRow(table, QStringLiteral("Platform"),
                QStringLiteral("AMD UMC (AM5 / TR5)"),
                QStringLiteral("PCI %1").arg(fmtHexU32(umc.pciIdentity)));
    appendKvRow(table, QStringLiteral("Active UMC Banks"),
                bankList.join(QStringLiteral(", ")),
                QStringLiteral("primary=bank %1, refresh_slot=%2 (%3)")
                    .arg(umc.primaryBank)
                    .arg(umc.refreshSlot)
                    .arg(umc.refreshSlotAutoDetected ? QStringLiteral("auto") : QStringLiteral("fallback/explicit")));
    appendKvRow(table, QStringLiteral("MCLK / Data Rate"),
                QStringLiteral("%1 MHz / %2 MT/s").arg(umc.mclkMhz).arg(umc.mtS),
                QStringLiteral("SMN 0x50200[15:0]"));
    appendKvRow(table, QStringLiteral("tCL / tRCDRD / tRCDWR"),
                QStringLiteral("%1 / %2 / %3").arg(umc.tcl).arg(umc.trcdrd).arg(umc.trcdwr),
                QStringLiteral("SMN 0x50204"));
    appendKvRow(table, QStringLiteral("tRP / tRAS / tRC"),
                QStringLiteral("%1 / %2 / %3").arg(umc.trp).arg(umc.tras).arg(umc.trc),
                QStringLiteral("SMN 0x50204 / 0x50208"));
    appendKvRow(table, QStringLiteral("tFAW / tCWL"),
                QStringLiteral("%1 / %2").arg(umc.tfaw).arg(umc.tcwl),
                QStringLiteral("SMN 0x50210 / 0x50214"));
    appendKvRow(table, QStringLiteral("tRFC / tRFC2 / tRFCsb"),
                umc.trfcValid
                    ? QStringLiteral("%1 / %2 / %3").arg(umc.trfc).arg(umc.trfc2).arg(umc.trfcsb)
                    : QStringLiteral("N/A (unmapped)"),
                QStringLiteral("refresh_slot=%1").arg(umc.refreshSlot));
    appendKvRow(table, QStringLiteral("tREFI"),
                QString::number(umc.trefi),
                QStringLiteral("SMN 0x50230[15:0]"));
    appendKvRow(table, QStringLiteral("tWR / tRTP"),
                QStringLiteral("%1 / %2").arg(umc.twr).arg(umc.trtp),
                QStringLiteral("SMN 0x50218 / 0x5020C"));
    appendKvRow(table, QStringLiteral("tRRD_L / tRRD_S"),
                QStringLiteral("%1 / %2").arg(umc.trrdL).arg(umc.trrdS),
                QStringLiteral("SMN 0x5020C"));
    appendKvRow(table, QStringLiteral("tWTR_L / tWTR_S"),
                QStringLiteral("%1 / %2").arg(umc.twtrL).arg(umc.twtrS),
                QStringLiteral("SMN 0x50214"));
    appendKvRow(table, QStringLiteral("GearDownEn / Cmd2T"),
                QStringLiteral("%1 / %2")
                    .arg(umc.gearDownEn ? QStringLiteral("Enabled") : QStringLiteral("Disabled"),
                         umc.cmd2t ? QStringLiteral("2T") : QStringLiteral("1T")),
                QStringLiteral("SMN 0x50200[18:17]"));
    appendKvRow(table, QStringLiteral("Unmapped Regs Skipped"),
                QString::number(umc.unmappedRegistersSkipped),
                QStringLiteral("0xFFFFFFFF unmapped SMN guard"));
    for (std::size_t i = 0; i < umc.banks.size(); ++i) {
        const core::AmdUmcBankTimings &b = umc.banks[i];
        appendKvRow(table,
                    QStringLiteral("UMC Bank %1 (slot %2)").arg(b.bank).arg(b.refreshSlot),
                    QStringLiteral("%1 MT/s CL%2-%3-%4-%5 tRFC=%6")
                        .arg(b.mtS).arg(b.tcl).arg(b.trcdrd).arg(b.trp).arg(b.tras).arg(b.trfc),
                    QStringLiteral("tREFI=%1, tRC=%2, GDM=%3, Cmd2T=%4")
                        .arg(b.trefi).arg(b.trc)
                        .arg(b.gearDownEn ? QStringLiteral("1") : QStringLiteral("0"),
                             b.cmd2t ? QStringLiteral("1") : QStringLiteral("0")));
    }
}

#ifdef __linux__
bool hasLinuxPiix4I2cAdapter() {
    DIR *dir = ::opendir("/sys/bus/i2c/devices");
    if (!dir) return false;
    bool found = false;
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(dir)) != nullptr) {
        const std::string name(ent->d_name);
        if (name.size() <= 4u || name.compare(0u, 4u, "i2c-") != 0) continue;
        std::ifstream f(("/sys/bus/i2c/devices/" + name + "/name").c_str());
        std::string line;
        if (f && std::getline(f, line)) {
            for (std::size_t i = 0; i < line.size(); ++i) {
                line[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(line[i])));
            }
            if (line.find("piix4") != std::string::npos) {
                found = true;
                break;
            }
        }
    }
    ::closedir(dir);
    return found;
}
#endif

core::R8SmbusI2cTransport *resolveAmdSmbusTransport(core::R9LiveTransportBundle &bundle,
                                                    bool allowI2cDev,
                                                    std::uint8_t probeAddr) {
    if (allowI2cDev && bundle.i2cDev) {
#ifdef __linux__
        const bool i2cCandidate = hasLinuxPiix4I2cAdapter();
#else
        const bool i2cCandidate = true;
#endif
        if (i2cCandidate) {
            core::R8BusStatus diag;
            const core::R8BusProbeStatus st = bundle.i2cDev->probeAddress(probeAddr, &diag);
            if (st == core::R8BusProbeStatus::Hit || st == core::R8BusProbeStatus::Miss) {
                return bundle.i2cDev.get();
            }
        }
    }
    if (bundle.amdFchSmb) return bundle.amdFchSmb.get();
    if (core::ensureAmdFchSmb(bundle) && bundle.amdFchSmb) {
        return bundle.amdFchSmb.get();
    }
    return nullptr;
}

int probeSpdAddressesGui(core::R9LiveTransportBundle &bundle,
                         int spdBusMode,
                         const QString &spdBaseText,
                         bool releaseEcMux,
                         std::vector<std::uint8_t> &foundOut,
                         QString &errorOut) {
    foundOut.clear();
    errorOut.clear();
    const bool autoUseAmd = (spdBusMode == 0) && isAmdHostPlatform(bundle);
    const bool useIntelPch = (spdBusMode == 0 && !autoUseAmd) || spdBusMode == 1 || spdBusMode == 6;

    if (!useIntelPch && releaseEcMux) {
        if (!bundle.ec) {
            errorOut = QStringLiteral("EC transport unavailable for EC mux release");
            return -ENODEV;
        }
        const int mrc = bundle.ec->writeEcRamByte(0u, 0x40u, 0x00u);
        if (mrc != 0) {
            errorOut = QStringLiteral("EC mux release failed: %1").arg(errnoHint(mrc));
            return mrc;
        }
    }

    if (useIntelPch) {
        const bool canRebindMbSmb = (!bundle.mbSmb || bundle.mbSmbConcrete != nullptr);
        const QString txt = spdBaseText.trimmed();
        bool useCustomBase = false;
        std::uint64_t customBaseVal = 0u;
        if (spdBusMode == 1) {
            if (!parseHexStrictU64(txt, 0xFFFFFFFFFFFFFFFFULL, customBaseVal) || customBaseVal == 0u) {
                errorOut = QStringLiteral("Invalid PCH SMBus MMIO base address: %1").arg(txt);
                return -EINVAL;
            }
            useCustomBase = true;
        } else if (!txt.isEmpty()) {
            if (!parseHexStrictU64(txt, 0xFFFFULL, customBaseVal)) {
                errorOut = QStringLiteral("Invalid PCH SMBus I/O base address: %1").arg(txt);
                return -EINVAL;
            }
            if (customBaseVal != static_cast<std::uint64_t>(core::R8MbSmbConfig::DefaultIoBase)) {
                if (customBaseVal == 0u) {
                    errorOut = QStringLiteral("PCH SMBus I/O base address must be non-zero");
                    return -EINVAL;
                }
                useCustomBase = true;
            }
        }

        if (useCustomBase && canRebindMbSmb && bundle.lowLevel) {
            core::R8MbSmbConfig smbCfg;
            if (spdBusMode == 1) {
                smbCfg.accessMode = core::R8MbSmbAccessMode::Mmio;
                smbCfg.mmioBase = customBaseVal;
            } else {
                smbCfg.accessMode = core::R8MbSmbAccessMode::PortIo;
                smbCfg.ioBase = static_cast<std::uint16_t>(customBaseVal);
            }
            core::R8MbSmbTransport customSmb(*bundle.lowLevel, smbCfg);
            foundOut = probeEvenAddressRange(customSmb, 0xA0u, 0xAEu);
            return 0;
        }

        if (!useCustomBase && canRebindMbSmb && bundle.lowLevel) {
            (void)core::ensureMbSmb(bundle);
        }
        if (!bundle.mbSmb) {
            errorOut = QStringLiteral("MB_SMB transport unavailable for SPD discovery");
            return -ENODEV;
        }
        foundOut = probeEvenAddressRange(*bundle.mbSmb, 0xA0u, 0xAEu);
        return 0;
    }

    if (autoUseAmd || spdBusMode == 2 || spdBusMode == 5) {
        const QString txt = spdBaseText.trimmed();
        if (!txt.isEmpty()) {
            std::uint64_t val = 0u;
            if (!parseHexStrictU64(txt, 0xFFFFULL, val)) {
                errorOut = QStringLiteral("Invalid AMD FCH SMBus I/O base address: %1").arg(txt);
                return -EINVAL;
            }
            if (val != static_cast<std::uint64_t>(core::R8MbSmbConfig::DefaultIoBase)) {
                if (val == 0u) {
                    errorOut = QStringLiteral("AMD FCH SMBus I/O base address must be non-zero");
                    return -EINVAL;
                }
                if (!bundle.lowLevel) {
                    errorOut = QStringLiteral("AMD FCH SMBus transport requires live LowLevel bus");
                    return -ENODEV;
                }
                core::R8AmdFchSmbConfig fchCfg;
                fchCfg.ioBase = static_cast<std::uint16_t>(val);
                core::R8AmdFchSmbTransport customFch(*bundle.lowLevel, fchCfg);
                foundOut = probeEvenAddressRange(customFch, 0xA0u, 0xAEu);
                return 0;
            }
        }
        core::R8SmbusI2cTransport *smb =
            resolveAmdSmbusTransport(bundle, spdBusMode != 5, 0xA0u);
        if (!smb && spdBusMode == 2 && !isAmdHostPlatform(bundle)) {
            smb = bundle.mbSmb.get();
        }
        if (!smb) {
            errorOut = QStringLiteral("Selected SMBus/I2C transport for SPD5118 is unavailable");
            return -ENODEV;
        }
        foundOut = probeEvenAddressRange(*smb, 0xA0u, 0xAEu);
        return 0;
    }

    core::R8SmbusI2cTransport *smb = (spdBusMode == 3) ? bundle.ecSmbus.get() : bundle.i2cDev.get();
    if (!smb) {
        errorOut = QStringLiteral("Selected SMBus/I2C transport for SPD5118 is unavailable");
        return -ENODEV;
    }
    foundOut = probeEvenAddressRange(*smb, 0xA0u, 0xAEu);
    return 0;
}

} // namespace

// ============================================================================
// R9D10Ddr5MemPanel Construction / Destruction
// ============================================================================

R9D10Ddr5MemPanel::R9D10Ddr5MemPanel(const R9PanelLiveContext &ctx, QWidget *parent)
    : QWidget(parent),
      ctx_(ctx),
      confirmHook_(),
      suppressDialogs_(ctx.suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")),
      defaultConfirmWhenSuppressed_(true),
      lastError_(0),
      fallbackClock_(),
      spdTransportOverride_(),
      spdSession_(core::S06ExecutionPolicy::SafeHardwareWrite),
      lastPmicSettings_(),
      lastPmicTelemetry_(),
      lastPmicReadings_(),
      pmicRawCtrl_(core::S06ExecutionPolicy::SafeHardwareWrite),
      lastCkdRegs_(),
      lastRcdSnap_(),
      rcdCoord_(),
      lastFlexStatus_(),
      lastGnrTraining_(),
      lastSprImcTopology_(),
      lastMrcDefines_(),
      lastCaptureResult_(),
      transportCombo_(nullptr),
      loadCaptureBtn_(nullptr),
      exportJsonBtn_(nullptr),
      exportCsvBtn_(nullptr),
      statusBanner_(nullptr),
      subTabs_(nullptr),
      pmicPollTimer_(new QTimer(this)),
      rcdErrPollTimer_(new QTimer(this)),
      spdAddrCombo_(nullptr),
      spdBusCombo_(nullptr),
      spdBaseEdit_(nullptr),
      spdEcMuxCheck_(nullptr),
      spdWpCriticalCheck_(nullptr),
      spdLeaveWpOffCheck_(nullptr),
      spdAsusJumperCheck_(nullptr),
      spdTwrSpin_(nullptr),
      spdReadBtn_(nullptr),
      spdWriteBtn_(nullptr),
      spdDecodeBtn_(nullptr),
      spdLoadFileBtn_(nullptr),
      spdExportBtn_(nullptr),
      spdProgress_(nullptr),
      spdHexEdit_(nullptr),
      spdTable_(nullptr),
      spdLog_(nullptr),
      pmicAddrCombo_(nullptr),
      pmicRenHackCheck_(nullptr),
      pmicAnpecHighVCheck_(nullptr),
      pmicAutoPollCheck_(nullptr),
      pmicSwaSpin_(nullptr),
      pmicSwbSpin_(nullptr),
      pmicSwcSpin_(nullptr),
      pmicV18Combo_(nullptr),
      pmicV10Combo_(nullptr),
      pmicFswACombo_(nullptr),
      pmicFswBCombo_(nullptr),
      pmicFswCCombo_(nullptr),
      pmicReadBtn_(nullptr),
      pmicWriteBtn_(nullptr),
      pmicSyncSwaBtn_(nullptr),
      pmicSyncSwbBtn_(nullptr),
      pmicMaxoutConfirmCheck_(nullptr),
      pmicMaxoutBtn_(nullptr),
      pmicTable_(nullptr),
      ecSlotSpin_(nullptr),
      ecEnableMaskEdit_(nullptr),
      ecOcpSpin_(nullptr),
      ecHighVCheck_(nullptr),
      ecRenHackCheck_(nullptr),
      ecRenVdroopCheck_(nullptr),
      ecPwrgdCheck_(nullptr),
      ecPlRstCheck_(nullptr),
      allowColdResetCheck_(nullptr),
      requestColdResetCheck_(nullptr),
      ecPmic2ApplyBtn_(nullptr),
      ecClearVbootBtn_(nullptr),
      ecDetectRenHackBtn_(nullptr),
      pmicRawAddrCombo_(nullptr),
      pmicRawCountSpin_(nullptr),
      pmicRawReadBtn_(nullptr),
      pmicRawRegEdit_(nullptr),
      pmicRawValEdit_(nullptr),
      pmicRawWriteBtn_(nullptr),
      pmicRawTable_(nullptr),
      ckdAddrCombo_(nullptr),
      ckdDiscoverBtn_(nullptr),
      ckdReadBtn_(nullptr),
      ckdWriteBtn_(nullptr),
      ckdTable_(nullptr),
      rcdAddrCombo_(nullptr),
      rcdDiscoverBtn_(nullptr),
      rcdReadBtn_(nullptr),
      rcdWriteBtn_(nullptr),
      rcdChCombo_(nullptr),
      rcdPageSpin_(nullptr),
      rcdRegEdit_(nullptr),
      rcdDwordEdit_(nullptr),
      rcdDwordReadBtn_(nullptr),
      rcdDwordWriteBtn_(nullptr),
      rcdCmdEdit_(nullptr),
      rcdExecCmdBtn_(nullptr),
      rcdErrorsBtn_(nullptr),
      rcdAutoPollCheck_(nullptr),
      rcdDumpView_(nullptr),
      rcdErrorsTable_(nullptr),
      flexGenCombo_(nullptr),
      flexBoardEdit_(nullptr),
      flexReadBtn_(nullptr),
      flexEnableCheck_(nullptr),
      flexL1Spin_(nullptr),
      flexL2Spin_(nullptr),
      flexApplyBtn_(nullptr),
      flexCsvEdit_(nullptr),
      flexCsvDecodeBtn_(nullptr),
      flexCsvEncodeBtn_(nullptr),
      flexTable_(nullptr),
      memtimeGenCombo_(nullptr),
      umcBankCombo_(nullptr),
      umcRefreshSlotCombo_(nullptr),
      memtimeBarEdit_(nullptr),
      memtimeResolveBarBtn_(nullptr),
      memtimeReadFreqBtn_(nullptr),
      sagvReadBtn_(nullptr),
      sagvPointSpin_(nullptr),
      sagvWriteBtn_(nullptr),
      timingUiIdxSpin_(nullptr),
      timingRegEdit_(nullptr),
      timingTargetEdit_(nullptr),
      timingShiftSpin_(nullptr),
      timingMaskEdit_(nullptr),
      timingValSpin_(nullptr),
      timingGeardownCheck_(nullptr),
      timingReadBtn_(nullptr),
      timingWriteBtn_(nullptr),
      trdpdenWriteBtn_(nullptr),
      gnrFieldCombo_(nullptr),
      gnrRawSpin_(nullptr),
      gnrCrSpin_(nullptr),
      gnrCalcBtn_(nullptr),
      gnrTrainReadBtn_(nullptr),
      memtimeTable_(nullptr),
      tunerPathEdit_(nullptr),
      tunerNormalizeBtn_(nullptr),
      tunerPathResult_(nullptr),
      tunerDefinesEdit_(nullptr),
      tunerParseBtn_(nullptr),
      tunerLoadFileBtn_(nullptr),
      tunerTable_(nullptr),
      tunerMetaTable_(nullptr),
      captureJsonEdit_(nullptr),
      captureDecodeBtn_(nullptr),
      captureTable_(nullptr) {
    lastCkdRegs_.fill(0u);

    setObjectName(QStringLiteral("r9D10Ddr5MemPanel"));
    setWindowTitle(QStringLiteral("D10 — DDR5 Memory Subsystem (r9-ddr5-mem)"));

    // Configure user-started timers ONLY (strictly OFF during construction)
    pmicPollTimer_->setObjectName(QStringLiteral("d10PmicPollTimer"));
    pmicPollTimer_->setInterval(static_cast<int>(core::AmdPmicDualBankController::kPollIntervalMs));
    connect(pmicPollTimer_, &QTimer::timeout, this, &R9D10Ddr5MemPanel::onPmicPollTimeout);

    rcdErrPollTimer_->setObjectName(QStringLiteral("d10RcdErrPollTimer"));
    rcdErrPollTimer_->setInterval(static_cast<int>(core::RcdPanelCoordinator::kPollIntervalMs));
    connect(rcdErrPollTimer_, &QTimer::timeout, this, &R9D10Ddr5MemPanel::onRcdPollTimeout);

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(8, 8, 8, 8);
    root->setSpacing(6);

    // Top control bar
    auto *topBar = new QHBoxLayout();
    auto *titleLbl = new QLabel(
        QStringLiteral("<b>DDR5 Memory Subsystem</b> — SPD / PMIC / CKD / RCD / DIMM Flex / Timings / Tuners"),
        this);
    titleLbl->setObjectName(QStringLiteral("d10TitleLabel"));
    topBar->addWidget(titleLbl, 1);

    topBar->addWidget(new QLabel(QStringLiteral("SMBus:"), this));
    transportCombo_ = new QComboBox(this);
    transportCombo_->setObjectName(QStringLiteral("d10TransportCombo"));
    transportCombo_->addItem(QStringLiteral("Auto (AMD FCH/I2C or MB_SMB)"), QVariant(0));
    transportCombo_->addItem(QStringLiteral("MB_SMB (Intel PCH)"), QVariant(1));
    transportCombo_->addItem(QStringLiteral("EC_SMBUS"), QVariant(2));
    transportCombo_->addItem(QStringLiteral("NVL_I2C"), QVariant(3));
    transportCombo_->addItem(QStringLiteral("I2C_DEV (/dev/i2c)"), QVariant(4));
    transportCombo_->addItem(QStringLiteral("AMD_FCH_SMB (PIIX4 I/O)"), QVariant(5));
    topBar->addWidget(transportCombo_);

    loadCaptureBtn_ = new QPushButton(QStringLiteral("Load Capture JSON..."), this);
    loadCaptureBtn_->setObjectName(QStringLiteral("d10LoadCaptureBtn"));
    connect(loadCaptureBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onLoadCaptureFileClicked);
    topBar->addWidget(loadCaptureBtn_);

    exportJsonBtn_ = new QPushButton(QStringLiteral("Export JSON"), this);
    exportJsonBtn_->setObjectName(QStringLiteral("d10ExportJsonBtn"));
    connect(exportJsonBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onExportJsonClicked);
    topBar->addWidget(exportJsonBtn_);

    exportCsvBtn_ = new QPushButton(QStringLiteral("Export CSV"), this);
    exportCsvBtn_->setObjectName(QStringLiteral("d10ExportCsvBtn"));
    connect(exportCsvBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onExportCsvClicked);
    topBar->addWidget(exportCsvBtn_);
    root->addLayout(topBar);

    statusBanner_ = r9MakeStatusBanner(this, QStringLiteral("d10StatusBanner"));
    root->addWidget(statusBanner_);

    subTabs_ = new QTabWidget(this);
    subTabs_->setObjectName(QStringLiteral("d10SubTabs"));
    subTabs_->addTab(buildSpdTab(), QStringLiteral("SPD5118"));
    subTabs_->addTab(buildPmicTab(), QStringLiteral("PMIC & EC_PMIC2"));
    subTabs_->addTab(buildPmicRawTab(), QStringLiteral("PMIC Raw"));
    subTabs_->addTab(buildCkdTab(), QStringLiteral("DDR5 CKD"));
    subTabs_->addTab(buildRcdTab(), QStringLiteral("DDR5 RCD & Errors"));
    subTabs_->addTab(buildDimmFlexTab(), QStringLiteral("DIMM Flex"));
    subTabs_->addTab(buildMemtimeTab(), QStringLiteral("Mem Timings"));
    subTabs_->addTab(buildDramTunersTab(), QStringLiteral("DRAM Tuners & Capture"));
    root->addWidget(subTabs_, 1);

    // Populate purely static in-memory metadata (zero hardware I/O)
    populateTunerStaticMeta();

    QStringList avail;
    if (ctx_.transports.hasLowLevel()) avail.push_back(QStringLiteral("LowLevel"));
    if (ctx_.hasMbSmb()) avail.push_back(QStringLiteral("MB_SMB"));
    if (ctx_.transports.hasAmdFchSmb && ctx_.transports.amdFchSmb) {
        avail.push_back(QStringLiteral("AMD_FCH_SMB"));
    }
    if (ctx_.hasEcSmbus()) avail.push_back(QStringLiteral("EC_SMBUS"));
    if (ctx_.hasEc()) avail.push_back(QStringLiteral("EC"));
    if (ctx_.hasNvlI2c()) avail.push_back(QStringLiteral("NVL_I2C"));
    if (ctx_.hasI2cDev()) avail.push_back(QStringLiteral("I2C_DEV"));

    if (avail.isEmpty()) {
        setStatus(QStringLiteral("Ready (Offline Mode — no live transports bound; offline SPD/GNR/Tuner/Capture tools active)."),
                  false, 0);
    } else {
        setStatus(QStringLiteral("Ready (Live transports: %1; zero hardware I/O until invoked; all writes gated).")
                      .arg(avail.join(QStringLiteral(", "))),
                  false, 0);
    }
}

R9D10Ddr5MemPanel::~R9D10Ddr5MemPanel() {
    stopAllTimers();
}

void R9D10Ddr5MemPanel::closeEvent(QCloseEvent *event) {
    stopAllTimers();
    QWidget::closeEvent(event);
}

void R9D10Ddr5MemPanel::stopAllTimers() {
    if (pmicPollTimer_ && pmicPollTimer_->isActive()) {
        pmicPollTimer_->stop();
    }
    if (rcdErrPollTimer_ && rcdErrPollTimer_->isActive()) {
        rcdErrPollTimer_->stop();
    }
}

void R9D10Ddr5MemPanel::setConfirmHook(R9ConfirmHook hook) {
    confirmHook_ = std::move(hook);
}

void R9D10Ddr5MemPanel::setSuppressDialogs(bool suppress) {
    suppressDialogs_ = suppress;
}

void R9D10Ddr5MemPanel::setDefaultConfirmWhenSuppressed(bool allow) {
    defaultConfirmWhenSuppressed_ = allow;
}

void R9D10Ddr5MemPanel::setSpdTransportOverride(std::shared_ptr<core::R8Spd5118Transport> transport) {
    spdTransportOverride_ = std::move(transport);
}

QString R9D10Ddr5MemPanel::statusText() const {
    return statusBanner_ ? statusBanner_->text() : QString();
}

void R9D10Ddr5MemPanel::setStatus(const QString &text, bool isError, int errCode) {
    lastError_ = errCode;
    r9SetStatusBanner(statusBanner_, text, isError);
}

bool R9D10Ddr5MemPanel::confirmWrite(const QString &title, const QString &details) {
    return r9ConfirmHardwareWrite(this, title, details,
                                  suppressDialogs_, defaultConfirmWhenSuppressed_,
                                  confirmHook_);
}

bool R9D10Ddr5MemPanel::confirmColdResetDouble(const QString &details) {
    // Defense-in-depth: BOTH prompts default to false when dialogs are suppressed
    // unless an explicit confirmHook_ approves both steps.
    const bool step1 = r9ConfirmHardwareWrite(
        this,
        QStringLiteral("Confirm EC_PMIC2 Cold Reset (Step 1 of 2)"),
        details + QStringLiteral("\n\nWARNING: Proceeding will arm an immediate platform cold reset via I/O port 0xCF9 (0x0E)."),
        suppressDialogs_,
        false,
        confirmHook_);
    if (!step1) return false;

    const bool step2 = r9ConfirmHardwareWrite(
        this,
        QStringLiteral("FINAL CONFIRMATION: Cold Reset outb(0xCF9, 0x0E) (Step 2 of 2)"),
        QStringLiteral("Final confirmation required to execute outb(0xCF9, 0x0E) cold reset immediately after writing EC_PMIC2 Bank 1 registers.\n"
                       "Unsaved system state will be lost. Execute cold reset now?"),
        suppressDialogs_,
        false,
        confirmHook_);
    return step2;
}

core::R8SmbusI2cTransport *R9D10Ddr5MemPanel::activeSmbusTransport() const {
    const int sel = transportCombo_ ? transportCombo_->currentData().toInt() : 0;
    core::R9LiveTransportBundle &mutableBundle =
        const_cast<core::R9LiveTransportBundle &>(ctx_.transports);
    const bool canRebindMbSmb = (!ctx_.transports.mbSmb || ctx_.transports.mbSmbConcrete != nullptr);

    if (sel == 1) {
        if (canRebindMbSmb && ctx_.transports.lowLevel) {
            (void)core::ensureMbSmb(mutableBundle);
        }
        return ctx_.transports.mbSmb.get();
    }
    if (sel == 2) return ctx_.transports.ecSmbus.get();
    if (sel == 3) return ctx_.transports.nvlI2c.get();
    if (sel == 4) return ctx_.transports.i2cDev.get();

    if (sel == 5) {
        return resolveAmdSmbusTransport(mutableBundle, false, 0x90u);
    }

    // Auto mode: detect AMD host via PCI 0:0:0 before touching Intel MB_SMB.
    if (isAmdHostPlatform(ctx_.transports)) {
        std::uint8_t probeAddr = 0x90u;
        if (subTabs_) {
            switch (subTabs_->currentIndex()) {
            case 0: probeAddr = comboAddrByte(spdAddrCombo_, 0xA0u); break;
            case 1: probeAddr = comboAddrByte(pmicAddrCombo_, 0x90u); break;
            case 2: probeAddr = comboAddrByte(pmicRawAddrCombo_, 0x90u); break;
            case 3: probeAddr = comboAddrByte(ckdAddrCombo_, 0xB0u); break;
            case 4: probeAddr = comboAddrByte(rcdAddrCombo_, 0xB0u); break;
            default: break;
            }
        }
        return resolveAmdSmbusTransport(mutableBundle, true, probeAddr);
    }

    if (canRebindMbSmb && ctx_.transports.lowLevel) {
        (void)core::ensureMbSmb(mutableBundle);
    }
    if (ctx_.transports.mbSmb) return ctx_.transports.mbSmb.get();
    if (ctx_.transports.amdFchSmb) return ctx_.transports.amdFchSmb.get();
    if (ctx_.transports.ecSmbus) return ctx_.transports.ecSmbus.get();
    if (ctx_.transports.nvlI2c) return ctx_.transports.nvlI2c.get();
    return ctx_.transports.i2cDev.get();
}

core::R8SmbusI2cTransport *R9D10Ddr5MemPanel::activeRcdSmbusTransport(QString &refusalOut) const {
    refusalOut.clear();
    const int sel = transportCombo_ ? transportCombo_->currentData().toInt() : 0;
    if (sel == 2) {
        refusalOut = QString::fromLatin1(kRcdEcSmbusRefusal);
        return nullptr;
    }
    if (sel == 0 && !isAmdHostPlatform(ctx_.transports)) {
        core::R9LiveTransportBundle &mutableBundle =
            const_cast<core::R9LiveTransportBundle &>(ctx_.transports);
        const bool canRebindMbSmb = (!ctx_.transports.mbSmb || ctx_.transports.mbSmbConcrete != nullptr);
        if (canRebindMbSmb && ctx_.transports.lowLevel) {
            (void)core::ensureMbSmb(mutableBundle);
        }
        if (ctx_.transports.mbSmb) return ctx_.transports.mbSmb.get();
        if (ctx_.transports.amdFchSmb) return ctx_.transports.amdFchSmb.get();
        if (ctx_.transports.nvlI2c) return ctx_.transports.nvlI2c.get();
        if (ctx_.transports.i2cDev) return ctx_.transports.i2cDev.get();
        if (ctx_.transports.ecSmbus) {
            refusalOut = QString::fromLatin1(kRcdEcSmbusRefusal);
        }
        return nullptr;
    }
    return activeSmbusTransport();
}

core::R8Clock &R9D10Ddr5MemPanel::activeClock() {
    if (ctx_.transports.clock) return *ctx_.transports.clock;
    if (ctx_.transports.lowLevel) return ctx_.transports.lowLevel->clock();
    return fallbackClock_;
}

std::unique_ptr<core::R8Spd5118Transport> R9D10Ddr5MemPanel::createSpdTransport(QString &errorOut) {
    errorOut.clear();
    const int mode = spdBusCombo_ ? spdBusCombo_->currentData().toInt() : 0;
    const std::uint8_t spdAddr = comboAddrByte(spdAddrCombo_, 0xA0u);
    const bool releaseMux = spdEcMuxCheck_ && spdEcMuxCheck_->isChecked();

    auto parseOptionalCustomAmdBase = [&](bool &hasCustomOut, std::uint16_t &baseOut) -> bool {
        hasCustomOut = false;
        baseOut = 0u;
        if (!spdBaseEdit_) return true;
        const QString txt = spdBaseEdit_->text().trimmed();
        if (txt.isEmpty()) return true;
        std::uint64_t val = 0u;
        if (!parseHexStrictU64(txt, 0xFFFFULL, val)) {
            errorOut = QStringLiteral("Invalid AMD FCH SMBus I/O base address: %1").arg(txt);
            return false;
        }
        if (val != static_cast<std::uint64_t>(core::R8MbSmbConfig::DefaultIoBase)) {
            if (val == 0u) {
                errorOut = QStringLiteral("AMD FCH SMBus I/O base address must be non-zero");
                return false;
            }
            hasCustomOut = true;
            baseOut = static_cast<std::uint16_t>(val);
        }
        return true;
    };

    // Mode 0: Auto (AMD host -> I2C_DEV / AMD_FCH_SMB; Intel/non-AMD -> Intel PCH Process-Call).
    // Mode 1: Intel PCH Process-Call (MMIO).
    // Mode 6: Intel PCH Process-Call (I/O, forced).
    const bool autoUseAmd = (mode == 0) && isAmdHostPlatform(ctx_.transports);
    if ((mode == 0 && !autoUseAmd) || mode == 1 || mode == 6) {
        if (!ctx_.transports.lowLevel) {
            errorOut = QStringLiteral("Intel PCH SPD5118 transport requires live LowLevel bus");
            return std::unique_ptr<core::R8Spd5118Transport>();
        }
        const QString baseTxt = spdBaseEdit_ ? spdBaseEdit_->text().trimmed() : QString();
        std::uint64_t baseAddr = core::R8MbSmbConfig::DefaultIoBase;
        bool useDiscoveredBase = false;
        if (mode == 1) {
            if (!parseHexStrictU64(baseTxt, 0xFFFFFFFFFFFFFFFFULL, baseAddr) || baseAddr == 0u) {
                errorOut = QStringLiteral("Invalid PCH SMBus base address: %1").arg(baseTxt);
                return std::unique_ptr<core::R8Spd5118Transport>();
            }
        } else if (baseTxt.isEmpty()) {
            useDiscoveredBase = true;
        } else {
            if (!parseHexStrictU64(baseTxt, 0xFFFFULL, baseAddr)) {
                errorOut = QStringLiteral("Invalid PCH SMBus base address: %1").arg(baseTxt);
                return std::unique_ptr<core::R8Spd5118Transport>();
            }
            if (baseAddr == static_cast<std::uint64_t>(core::R8MbSmbConfig::DefaultIoBase)) {
                useDiscoveredBase = true;
            }
        }
        core::IntelPchSmbusConfig cfg;
        cfg.isMmio = (mode == 1);
        cfg.baseAddress = baseAddr;
        if (useDiscoveredBase) {
            const bool canRebindMbSmb = (!ctx_.transports.mbSmb || ctx_.transports.mbSmbConcrete != nullptr);
            if (canRebindMbSmb && core::ensureMbSmb(ctx_.transports) && ctx_.transports.mbSmbConcrete) {
                const core::R8MbSmbConfig &smbCfg = ctx_.transports.mbSmbConcrete->config();
                cfg.isMmio = (smbCfg.accessMode == core::R8MbSmbAccessMode::Mmio);
                cfg.baseAddress = cfg.isMmio ? smbCfg.mmioBase
                                             : static_cast<std::uint64_t>(smbCfg.ioBase);
            } else {
                core::R8MbSmbConfig discCfg;
                if (core::R8MbSmbTransport::discover(*ctx_.transports.lowLevel, false, false, discCfg) == 0) {
                    cfg.isMmio = (discCfg.accessMode == core::R8MbSmbAccessMode::Mmio);
                    cfg.baseAddress = cfg.isMmio ? discCfg.mmioBase
                                                 : static_cast<std::uint64_t>(discCfg.ioBase);
                }
            }
        }
        return std::unique_ptr<core::R8Spd5118Transport>(
            new core::IntelPchSpd5118Transport(*ctx_.transports.lowLevel, cfg));
    }

    core::R8SmbusI2cTransport *smb = nullptr;
    if (autoUseAmd || mode == 2 || mode == 5) {
        bool hasCustomBase = false;
        std::uint16_t customBase = 0u;
        if (!parseOptionalCustomAmdBase(hasCustomBase, customBase)) {
            return std::unique_ptr<core::R8Spd5118Transport>();
        }
        if (hasCustomBase) {
            if (!ctx_.transports.lowLevel) {
                errorOut = QStringLiteral("AMD FCH SMBus transport requires live LowLevel bus");
                return std::unique_ptr<core::R8Spd5118Transport>();
            }
            core::R8AmdFchSmbConfig fchCfg;
            fchCfg.ioBase = customBase;
            return std::unique_ptr<core::R8Spd5118Transport>(
                new OwnedAmdFchSpd5118Transport(
                    ctx_.transports.lowLevel, fchCfg, activeClock(),
                    ctx_.transports.ec.get(), releaseMux));
        } else {
            const bool allowI2cDev = (mode != 5);
            smb = resolveAmdSmbusTransport(ctx_.transports, allowI2cDev, spdAddr);
            if (!smb && mode == 2 && !isAmdHostPlatform(ctx_.transports)) {
                const bool canRebindMbSmb = (!ctx_.transports.mbSmb || ctx_.transports.mbSmbConcrete != nullptr);
                if (canRebindMbSmb && ctx_.transports.lowLevel) {
                    (void)core::ensureMbSmb(ctx_.transports);
                }
                // Preserve non-AMD mock/MB_SMB fallback for the combined AMD/MB_SMB entry.
                smb = ctx_.transports.mbSmb ? ctx_.transports.mbSmb.get() : activeSmbusTransport();
            }
        }
    } else if (mode == 3) {
        smb = ctx_.transports.ecSmbus.get();
    } else {
        smb = ctx_.transports.i2cDev.get();
    }
    if (!smb) {
        errorOut = QStringLiteral("Selected SMBus/I2C transport for SPD5118 is unavailable");
        return std::unique_ptr<core::R8Spd5118Transport>();
    }
    return std::unique_ptr<core::R8Spd5118Transport>(
        new core::AmdSpd5118Transport(*smb, activeClock(), ctx_.transports.ec.get(), releaseMux));
}

QTableWidget *R9D10Ddr5MemPanel::activeExportTable() const {
    if (!subTabs_) return spdTable_;
    switch (subTabs_->currentIndex()) {
    case 0: return spdTable_;
    case 1: return pmicTable_;
    case 2: return pmicRawTable_;
    case 3: return ckdTable_;
    case 4: return rcdErrorsTable_;
    case 5: return flexTable_;
    case 6: return memtimeTable_;
    case 7: return (captureTable_ && captureTable_->rowCount() > 0) ? captureTable_ : tunerTable_;
    default: return spdTable_;
    }
}

// ============================================================================
// Tab Builders
// ============================================================================

QWidget *R9D10Ddr5MemPanel::buildSpdTab() {
    auto *tab = new QWidget(this);
    auto *lay = new QVBoxLayout(tab);
    lay->setSpacing(6);

    auto *ctrlRow1 = new QHBoxLayout();
    ctrlRow1->addWidget(new QLabel(QStringLiteral("SPD Addr:"), tab));
    spdAddrCombo_ = new QComboBox(tab);
    spdAddrCombo_->setObjectName(QStringLiteral("d10SpdAddrCombo"));
    populateEvenAddressComboWithAuto(spdAddrCombo_, 0xA0u, 0xAEu);
    ctrlRow1->addWidget(spdAddrCombo_);

    auto *spdDiscoverBtn = new QPushButton(QStringLiteral("Discover SPDs"), tab);
    spdDiscoverBtn->setObjectName(QStringLiteral("d10SpdDiscoverBtn"));
    connect(spdDiscoverBtn, &QPushButton::clicked, this, [this]() {
        const int mode = spdBusCombo_ ? spdBusCombo_->currentData().toInt() : 0;
        const bool releaseMux = spdEcMuxCheck_ && spdEcMuxCheck_->isChecked();
        std::vector<std::uint8_t> found;
        QString err;
        const int rc = probeSpdAddressesGui(
            ctx_.transports, mode, spdBaseEdit_ ? spdBaseEdit_->text() : QString(),
            releaseMux, found, err);
        if (rc != 0) {
            setStatus(QStringLiteral("SPD discovery failed: %1").arg(err), true, rc);
            return;
        }
        if (found.empty()) {
            const QString msg = isIntelSprEmrGnrServerHostGui(ctx_.transports)
                ? (QStringLiteral("No DDR5 SPD devices responded on 0xA0..0xAE. ") +
                   QString::fromLatin1(kSprServerI3cLockedDiagnostic))
                : QStringLiteral("No DDR5 SPD devices responded on 0xA0..0xAE.");
            setStatus(msg, false, 0);
            return;
        }
        spdAddrCombo_->clear();
        for (std::size_t i = 0; i < found.size(); ++i) {
            spdAddrCombo_->addItem(fmtHexByte(found[i]), QVariant(static_cast<unsigned>(found[i])));
        }
        spdAddrCombo_->addItem(QStringLiteral("Auto (0xA0..0xAE)"), QVariant(kAutoAddrSentinel));
        spdAddrCombo_->setCurrentIndex(0);
        setStatus(QStringLiteral("Discovered %1 SPD device(s): %2.")
                      .arg(static_cast<qulonglong>(found.size()))
                      .arg(joinHexAddrs(found)),
                  false, 0);
    });
    ctrlRow1->addWidget(spdDiscoverBtn);

    ctrlRow1->addWidget(new QLabel(QStringLiteral("SPD Bus:"), tab));
    spdBusCombo_ = new QComboBox(tab);
    spdBusCombo_->setObjectName(QStringLiteral("d10SpdBusCombo"));
    spdBusCombo_->addItem(QStringLiteral("Auto (Intel PCH I/O / AMD FCH)"), QVariant(0));
    spdBusCombo_->addItem(QStringLiteral("Intel PCH Process-Call (MMIO)"), QVariant(1));
    spdBusCombo_->addItem(QStringLiteral("AMD SMBus (I2C_DEV / FCH-SMB)"), QVariant(2));
    spdBusCombo_->addItem(QStringLiteral("EC SMBus"), QVariant(3));
    spdBusCombo_->addItem(QStringLiteral("Linux /dev/i2c"), QVariant(4));
    spdBusCombo_->addItem(QStringLiteral("AMD FCH SMBus (PIIX4 I/O)"), QVariant(5));
    spdBusCombo_->addItem(QStringLiteral("Intel PCH Process-Call (I/O)"), QVariant(6));
    ctrlRow1->addWidget(spdBusCombo_);

    ctrlRow1->addWidget(new QLabel(QStringLiteral("SMBus Base:"), tab));
    spdBaseEdit_ = new QLineEdit(QStringLiteral("0xEFA0"), tab);
    spdBaseEdit_->setObjectName(QStringLiteral("d10SpdBaseEdit"));
    spdBaseEdit_->setMaximumWidth(140);
    ctrlRow1->addWidget(spdBaseEdit_);

    ctrlRow1->addWidget(new QLabel(QStringLiteral("tWR (us):"), tab));
    spdTwrSpin_ = new QSpinBox(tab);
    spdTwrSpin_->setObjectName(QStringLiteral("d10SpdTwrSpin"));
    spdTwrSpin_->setRange(0, 50000);
    spdTwrSpin_->setValue(5000);
    ctrlRow1->addWidget(spdTwrSpin_);
    ctrlRow1->addStretch(1);
    lay->addLayout(ctrlRow1);

    auto *optRow = new QHBoxLayout();
    spdEcMuxCheck_ = new QCheckBox(QStringLiteral("Release AMD EC Mux (EC[0,0x40]=0)"), tab);
    spdEcMuxCheck_->setObjectName(QStringLiteral("d10SpdEcMuxCheck"));
    spdWpCriticalCheck_ = new QCheckBox(QStringLiteral("Write-Protect Critical Blocks (0..9)"), tab);
    spdWpCriticalCheck_->setObjectName(QStringLiteral("d10SpdWpCriticalCheck"));
    spdWpCriticalCheck_->setChecked(true);
    spdLeaveWpOffCheck_ = new QCheckBox(QStringLiteral("Leave Write Protect Off"), tab);
    spdLeaveWpOffCheck_->setObjectName(QStringLiteral("d10SpdLeaveWpOffCheck"));
    spdAsusJumperCheck_ = new QCheckBox(QStringLiteral("ASUS MR_Test2 Jumper Hint"), tab);
    spdAsusJumperCheck_->setObjectName(QStringLiteral("d10SpdAsusJumperCheck"));
    optRow->addWidget(spdEcMuxCheck_);
    optRow->addWidget(spdWpCriticalCheck_);
    optRow->addWidget(spdLeaveWpOffCheck_);
    optRow->addWidget(spdAsusJumperCheck_);
    optRow->addStretch(1);
    lay->addLayout(optRow);

    auto *btnRow = new QHBoxLayout();
    spdReadBtn_ = new QPushButton(QStringLiteral("Read SPD (spd-read)"), tab);
    spdReadBtn_->setObjectName(QStringLiteral("d10SpdReadBtn"));
    connect(spdReadBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onSpdReadClicked);
    btnRow->addWidget(spdReadBtn_);

    spdWriteBtn_ = new QPushButton(QStringLiteral("Write SPD (spd-write)"), tab);
    spdWriteBtn_->setObjectName(QStringLiteral("d10SpdWriteBtn"));
    connect(spdWriteBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onSpdWriteClicked);
    btnRow->addWidget(spdWriteBtn_);

    spdDecodeBtn_ = new QPushButton(QStringLiteral("Decode Hex (spd-decode)"), tab);
    spdDecodeBtn_->setObjectName(QStringLiteral("d10SpdDecodeBtn"));
    connect(spdDecodeBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onSpdDecodeClicked);
    btnRow->addWidget(spdDecodeBtn_);

    spdLoadFileBtn_ = new QPushButton(QStringLiteral("Load SPD .bin/.hex..."), tab);
    spdLoadFileBtn_->setObjectName(QStringLiteral("d10SpdLoadFileBtn"));
    connect(spdLoadFileBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onSpdLoadFileClicked);
    btnRow->addWidget(spdLoadFileBtn_);

    spdExportBtn_ = new QPushButton(QStringLiteral("Export 0x450 .bin..."), tab);
    spdExportBtn_->setObjectName(QStringLiteral("d10SpdExportBtn"));
    connect(spdExportBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onSpdExportClicked);
    btnRow->addWidget(spdExportBtn_);
    btnRow->addStretch(1);
    lay->addLayout(btnRow);

    spdProgress_ = new QProgressBar(tab);
    spdProgress_->setObjectName(QStringLiteral("d10SpdProgress"));
    spdProgress_->setRange(0, 100);
    spdProgress_->setValue(0);
    lay->addWidget(spdProgress_);

    auto *hexLabel = new QLabel(
        QStringLiteral("Offline SPD Hex Input / Dump Preview (accepts 1104B 0x450 DDR5_SPD_Bin or 512B/1024B raw EEPROM hex):"),
        tab);
    lay->addWidget(hexLabel);

    spdHexEdit_ = new QPlainTextEdit(tab);
    spdHexEdit_->setObjectName(QStringLiteral("d10SpdHexEdit"));
    spdHexEdit_->setFont(makeMonoFont());
    spdHexEdit_->setMaximumHeight(96);
    lay->addWidget(spdHexEdit_);

    spdTable_ = new QTableWidget(0, 3, tab);
    spdTable_->setObjectName(QStringLiteral("d10SpdTable"));
    configureReadOnlyTable(spdTable_,
                           QStringList() << QStringLiteral("Field")
                                         << QStringLiteral("Value")
                                         << QStringLiteral("Details"));
    lay->addWidget(spdTable_, 1);

    spdLog_ = new QPlainTextEdit(tab);
    spdLog_->setObjectName(QStringLiteral("d10SpdLog"));
    spdLog_->setReadOnly(true);
    spdLog_->setFont(makeMonoFont());
    spdLog_->setMaximumHeight(72);
    lay->addWidget(spdLog_);

    return tab;
}

QWidget *R9D10Ddr5MemPanel::buildPmicTab() {
    auto *scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    auto *tab = new QWidget(scroll);
    auto *lay = new QVBoxLayout(tab);
    lay->setSpacing(6);

    // Group 1: Direct JEDEC PMIC Read / Write
    auto *pmicGrp = new QGroupBox(QStringLiteral("JEDEC PMIC5000 / PMIC5100 (pmic-read / pmic-write)"), tab);
    auto *pmicLay = new QVBoxLayout(pmicGrp);

    auto *r1 = new QHBoxLayout();
    r1->addWidget(new QLabel(QStringLiteral("PMIC Addr:"), pmicGrp));
    pmicAddrCombo_ = new QComboBox(pmicGrp);
    pmicAddrCombo_->setObjectName(QStringLiteral("d10PmicAddrCombo"));
    populateEvenAddressComboWithAuto(pmicAddrCombo_, 0x90u, 0x9Eu);
    r1->addWidget(pmicAddrCombo_);

    auto *pmicDiscoverBtn = new QPushButton(QStringLiteral("Discover PMICs"), pmicGrp);
    pmicDiscoverBtn->setObjectName(QStringLiteral("d10PmicDiscoverBtn"));
    connect(pmicDiscoverBtn, &QPushButton::clicked, this, [this]() {
        core::R8SmbusI2cTransport *smb = activeSmbusTransport();
        if (!smb) {
            setStatus(QStringLiteral("PMIC discovery unavailable: no SMBus/I2C transport bound."), true, -ENODEV);
            return;
        }
        const std::vector<std::uint8_t> found = probeEvenAddressRange(*smb, 0x90u, 0x9Eu);
        if (found.empty()) {
            const QString msg = isIntelSprEmrGnrServerHostGui(ctx_.transports)
                ? (QStringLiteral("No DDR5 PMIC devices responded on 0x90..0x9E. ") +
                   QString::fromLatin1(kSprServerI3cLockedDiagnostic))
                : QStringLiteral("No DDR5 PMIC devices responded on 0x90..0x9E.");
            setStatus(msg, false, 0);
            return;
        }
        pmicAddrCombo_->clear();
        for (std::size_t i = 0; i < found.size(); ++i) {
            pmicAddrCombo_->addItem(fmtHexByte(found[i]), QVariant(static_cast<unsigned>(found[i])));
        }
        pmicAddrCombo_->addItem(QStringLiteral("Auto (0x90..0x9E)"), QVariant(kAutoAddrSentinel));
        pmicAddrCombo_->setCurrentIndex(0);
        setStatus(QStringLiteral("Discovered %1 PMIC device(s): %2.")
                      .arg(static_cast<qulonglong>(found.size()))
                      .arg(joinHexAddrs(found)),
                  false, 0);
    });
    r1->addWidget(pmicDiscoverBtn);

    pmicRenHackCheck_ = new QCheckBox(QStringLiteral("Renesas High-V Hack (+650 mV)"), pmicGrp);
    pmicRenHackCheck_->setObjectName(QStringLiteral("d10PmicRenHackCheck"));
    r1->addWidget(pmicRenHackCheck_);

    pmicAnpecHighVCheck_ = new QCheckBox(QStringLiteral("Anpec High-V Step (10 mV)"), pmicGrp);
    pmicAnpecHighVCheck_->setObjectName(QStringLiteral("d10PmicAnpecHighVCheck"));
    pmicAnpecHighVCheck_->setEnabled(false);
    r1->addWidget(pmicAnpecHighVCheck_);

    pmicAutoPollCheck_ = new QCheckBox(QStringLiteral("Auto-Poll Telemetry (3000 ms)"), pmicGrp);
    pmicAutoPollCheck_->setObjectName(QStringLiteral("d10PmicAutoPollCheck"));
    pmicAutoPollCheck_->setChecked(false);
    connect(pmicAutoPollCheck_, &QCheckBox::toggled, this, &R9D10Ddr5MemPanel::onPmicAutoPollToggled);
    r1->addWidget(pmicAutoPollCheck_);
    r1->addStretch(1);
    pmicLay->addLayout(r1);

    auto *grid = new QGridLayout();
    pmicSwaSpin_ = new QSpinBox(pmicGrp);
    pmicSwaSpin_->setObjectName(QStringLiteral("d10PmicSwaSpin"));
    pmicSwaSpin_->setRange(800, 2500);
    pmicSwaSpin_->setSingleStep(5);
    pmicSwaSpin_->setValue(1100);

    pmicSwbSpin_ = new QSpinBox(pmicGrp);
    pmicSwbSpin_->setObjectName(QStringLiteral("d10PmicSwbSpin"));
    pmicSwbSpin_->setRange(800, 2500);
    pmicSwbSpin_->setSingleStep(5);
    pmicSwbSpin_->setValue(1100);

    pmicSwcSpin_ = new QSpinBox(pmicGrp);
    pmicSwcSpin_->setObjectName(QStringLiteral("d10PmicSwcSpin"));
    pmicSwcSpin_->setRange(1500, 2135);
    pmicSwcSpin_->setSingleStep(5);
    pmicSwcSpin_->setValue(1800);

    pmicV18Combo_ = new QComboBox(pmicGrp);
    pmicV18Combo_->setObjectName(QStringLiteral("d10PmicV18Combo"));
    const unsigned v18Vals[4] = {1700u, 1800u, 1900u, 2000u};
    for (int i = 0; i < 4; ++i) {
        pmicV18Combo_->addItem(QStringLiteral("%1 mV").arg(v18Vals[i]), QVariant(v18Vals[i]));
    }
    pmicV18Combo_->setCurrentIndex(1);

    pmicV10Combo_ = new QComboBox(pmicGrp);
    pmicV10Combo_->setObjectName(QStringLiteral("d10PmicV10Combo"));
    const unsigned v10Vals[4] = {900u, 1000u, 1100u, 1200u};
    for (int i = 0; i < 4; ++i) {
        pmicV10Combo_->addItem(QStringLiteral("%1 mV").arg(v10Vals[i]), QVariant(v10Vals[i]));
    }
    pmicV10Combo_->setCurrentIndex(1);

    auto makeFswCombo = [&](const QString &objName) -> QComboBox * {
        auto *cb = new QComboBox(pmicGrp);
        cb->setObjectName(objName);
        const unsigned fswVals[4] = {750u, 1000u, 1250u, 1500u};
        for (int i = 0; i < 4; ++i) {
            cb->addItem(QStringLiteral("%1 kHz").arg(fswVals[i]), QVariant(fswVals[i]));
        }
        return cb;
    };
    pmicFswACombo_ = makeFswCombo(QStringLiteral("d10PmicFswACombo"));
    pmicFswBCombo_ = makeFswCombo(QStringLiteral("d10PmicFswBCombo"));
    pmicFswCCombo_ = makeFswCombo(QStringLiteral("d10PmicFswCCombo"));

    grid->addWidget(new QLabel(QStringLiteral("SWA (mV):"), pmicGrp), 0, 0);
    grid->addWidget(pmicSwaSpin_, 0, 1);
    grid->addWidget(new QLabel(QStringLiteral("SWB (mV):"), pmicGrp), 0, 2);
    grid->addWidget(pmicSwbSpin_, 0, 3);
    grid->addWidget(new QLabel(QStringLiteral("SWC (mV):"), pmicGrp), 0, 4);
    grid->addWidget(pmicSwcSpin_, 0, 5);
    grid->addWidget(new QLabel(QStringLiteral("V18:"), pmicGrp), 0, 6);
    grid->addWidget(pmicV18Combo_, 0, 7);

    grid->addWidget(new QLabel(QStringLiteral("V10:"), pmicGrp), 1, 0);
    grid->addWidget(pmicV10Combo_, 1, 1);
    grid->addWidget(new QLabel(QStringLiteral("FSW A:"), pmicGrp), 1, 2);
    grid->addWidget(pmicFswACombo_, 1, 3);
    grid->addWidget(new QLabel(QStringLiteral("FSW B:"), pmicGrp), 1, 4);
    grid->addWidget(pmicFswBCombo_, 1, 5);
    grid->addWidget(new QLabel(QStringLiteral("FSW C:"), pmicGrp), 1, 6);
    grid->addWidget(pmicFswCCombo_, 1, 7);
    pmicLay->addLayout(grid);

    auto *pmicBtns = new QHBoxLayout();
    pmicReadBtn_ = new QPushButton(QStringLiteral("Read PMIC (pmic-read)"), pmicGrp);
    pmicReadBtn_->setObjectName(QStringLiteral("d10PmicReadBtn"));
    connect(pmicReadBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onPmicReadClicked);
    pmicBtns->addWidget(pmicReadBtn_);

    pmicWriteBtn_ = new QPushButton(QStringLiteral("Apply PMIC (pmic-write)"), pmicGrp);
    pmicWriteBtn_->setObjectName(QStringLiteral("d10PmicWriteBtn"));
    connect(pmicWriteBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onPmicWriteClicked);
    pmicBtns->addWidget(pmicWriteBtn_);

    pmicSyncSwaBtn_ = new QPushButton(QStringLiteral("Sync All SWA"), pmicGrp);
    pmicSyncSwaBtn_->setObjectName(QStringLiteral("d10PmicSyncSwaBtn"));
    connect(pmicSyncSwaBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onPmicSyncSwaClicked);
    pmicBtns->addWidget(pmicSyncSwaBtn_);

    pmicSyncSwbBtn_ = new QPushButton(QStringLiteral("Sync All SWB"), pmicGrp);
    pmicSyncSwbBtn_->setObjectName(QStringLiteral("d10PmicSyncSwbBtn"));
    connect(pmicSyncSwbBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onPmicSyncSwbClicked);
    pmicBtns->addWidget(pmicSyncSwbBtn_);

    pmicMaxoutConfirmCheck_ = new QCheckBox(QStringLiteral("Allow Maxout Protections"), pmicGrp);
    pmicMaxoutConfirmCheck_->setObjectName(QStringLiteral("d10PmicMaxoutConfirmCheck"));
    pmicMaxoutConfirmCheck_->setChecked(false);
    pmicBtns->addWidget(pmicMaxoutConfirmCheck_);

    pmicMaxoutBtn_ = new QPushButton(QStringLiteral("Maxout All Limits (10 Regs)"), pmicGrp);
    pmicMaxoutBtn_->setObjectName(QStringLiteral("d10PmicMaxoutBtn"));
    connect(pmicMaxoutBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onPmicMaxoutClicked);
    pmicBtns->addWidget(pmicMaxoutBtn_);
    pmicBtns->addStretch(1);
    pmicLay->addLayout(pmicBtns);

    pmicTable_ = new QTableWidget(0, 3, pmicGrp);
    pmicTable_->setObjectName(QStringLiteral("d10PmicTable"));
    configureReadOnlyTable(pmicTable_,
                           QStringList() << QStringLiteral("Metric / Setting")
                                         << QStringLiteral("Value")
                                         << QStringLiteral("Notes"));
    pmicTable_->setMinimumHeight(180);
    pmicLay->addWidget(pmicTable_);
    lay->addWidget(pmicGrp);

    // Group 2: EC_PMIC2 Bank 1 Boot-Override + Double-Gated 0xCF9 Cold Reset
    auto *ecGrp = new QGroupBox(QStringLiteral("EC_PMIC2 Bank 1 Boot-Override & 0xCF9 Cold Reset Gate"), tab);
    auto *ecLay = new QVBoxLayout(ecGrp);

    auto *ecRow1 = new QHBoxLayout();
    ecRow1->addWidget(new QLabel(QStringLiteral("Slot (0..7):"), ecGrp));
    ecSlotSpin_ = new QSpinBox(ecGrp);
    ecSlotSpin_->setObjectName(QStringLiteral("d10EcSlotSpin"));
    ecSlotSpin_->setRange(0, 7);
    ecRow1->addWidget(ecSlotSpin_);

    ecRow1->addWidget(new QLabel(QStringLiteral("Enable Mask:"), ecGrp));
    ecEnableMaskEdit_ = new QLineEdit(QStringLiteral("0x00"), ecGrp);
    ecEnableMaskEdit_->setObjectName(QStringLiteral("d10EcEnableMaskEdit"));
    ecEnableMaskEdit_->setMaximumWidth(80);
    ecRow1->addWidget(ecEnableMaskEdit_);

    ecRow1->addWidget(new QLabel(QStringLiteral("OCP (A):"), ecGrp));
    ecOcpSpin_ = new QDoubleSpinBox(ecGrp);
    ecOcpSpin_->setObjectName(QStringLiteral("d10EcOcpSpin"));
    ecOcpSpin_->setRange(0.0, 7.875);
    ecOcpSpin_->setSingleStep(0.125);
    ecOcpSpin_->setDecimals(3);
    ecOcpSpin_->setValue(4.0);
    ecRow1->addWidget(ecOcpSpin_);

    ecHighVCheck_ = new QCheckBox(QStringLiteral("High-V Mode"), ecGrp);
    ecHighVCheck_->setObjectName(QStringLiteral("d10EcHighVCheck"));
    ecRenHackCheck_ = new QCheckBox(QStringLiteral("Ren Hack"), ecGrp);
    ecRenHackCheck_->setObjectName(QStringLiteral("d10EcRenHackCheck"));
    ecRenVdroopCheck_ = new QCheckBox(QStringLiteral("Ren Vdroop"), ecGrp);
    ecRenVdroopCheck_->setObjectName(QStringLiteral("d10EcRenVdroopCheck"));
    ecPwrgdCheck_ = new QCheckBox(QStringLiteral("Trigger PWRGD"), ecGrp);
    ecPwrgdCheck_->setObjectName(QStringLiteral("d10EcPwrgdCheck"));
    ecPlRstCheck_ = new QCheckBox(QStringLiteral("Trigger PLTRST"), ecGrp);
    ecPlRstCheck_->setObjectName(QStringLiteral("d10EcPlRstCheck"));
    ecRow1->addWidget(ecHighVCheck_);
    ecRow1->addWidget(ecRenHackCheck_);
    ecRow1->addWidget(ecRenVdroopCheck_);
    ecRow1->addWidget(ecPwrgdCheck_);
    ecRow1->addWidget(ecPlRstCheck_);
    ecRow1->addStretch(1);
    ecLay->addLayout(ecRow1);

    auto *cf9Row = new QHBoxLayout();
    allowColdResetCheck_ = new QCheckBox(QStringLiteral("Allow Cold Reset (0xCF9)"), ecGrp);
    allowColdResetCheck_->setObjectName(QStringLiteral("d10AllowColdResetCheck"));
    allowColdResetCheck_->setChecked(false);
    connect(allowColdResetCheck_, &QCheckBox::toggled, this, &R9D10Ddr5MemPanel::onAllowColdResetToggled);
    cf9Row->addWidget(allowColdResetCheck_);

    requestColdResetCheck_ = new QCheckBox(QStringLiteral("Trigger Cold Reset on Apply (outb 0xCF9 = 0x0E)"), ecGrp);
    requestColdResetCheck_->setObjectName(QStringLiteral("d10RequestColdResetCheck"));
    requestColdResetCheck_->setChecked(false);
    requestColdResetCheck_->setEnabled(false);
    cf9Row->addWidget(requestColdResetCheck_);
    cf9Row->addStretch(1);
    ecLay->addLayout(cf9Row);

    auto *ecBtns = new QHBoxLayout();
    ecPmic2ApplyBtn_ = new QPushButton(QStringLiteral("Apply EC_PMIC2"), ecGrp);
    ecPmic2ApplyBtn_->setObjectName(QStringLiteral("d10EcPmic2ApplyBtn"));
    connect(ecPmic2ApplyBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onEcPmic2ApplyClicked);
    ecBtns->addWidget(ecPmic2ApplyBtn_);

    ecClearVbootBtn_ = new QPushButton(QStringLiteral("Clear Vboot Done"), ecGrp);
    ecClearVbootBtn_->setObjectName(QStringLiteral("d10EcClearVbootBtn"));
    connect(ecClearVbootBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onEcClearVbootClicked);
    ecBtns->addWidget(ecClearVbootBtn_);

    ecDetectRenHackBtn_ = new QPushButton(QStringLiteral("Detect Ren Hack (RO)"), ecGrp);
    ecDetectRenHackBtn_->setObjectName(QStringLiteral("d10EcDetectRenHackBtn"));
    connect(ecDetectRenHackBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onEcDetectRenHackClicked);
    ecBtns->addWidget(ecDetectRenHackBtn_);
    ecBtns->addStretch(1);
    ecLay->addLayout(ecBtns);

    lay->addWidget(ecGrp);
    scroll->setWidget(tab);
    return scroll;
}

QWidget *R9D10Ddr5MemPanel::buildPmicRawTab() {
    auto *tab = new QWidget(this);
    auto *lay = new QVBoxLayout(tab);
    lay->setSpacing(6);

    auto *row = new QHBoxLayout();
    row->addWidget(new QLabel(QStringLiteral("PMIC Addr:"), tab));
    pmicRawAddrCombo_ = new QComboBox(tab);
    pmicRawAddrCombo_->setObjectName(QStringLiteral("d10PmicRawAddrCombo"));
    populateEvenAddressComboWithAuto(pmicRawAddrCombo_, 0x90u, 0x9Eu);
    row->addWidget(pmicRawAddrCombo_);

    auto *pmicRawDiscoverBtn = new QPushButton(QStringLiteral("Discover PMICs"), tab);
    pmicRawDiscoverBtn->setObjectName(QStringLiteral("d10PmicRawDiscoverBtn"));
    connect(pmicRawDiscoverBtn, &QPushButton::clicked, this, [this]() {
        core::R8SmbusI2cTransport *smb = activeSmbusTransport();
        if (!smb) {
            setStatus(QStringLiteral("PMIC discovery unavailable: no SMBus/I2C transport bound."), true, -ENODEV);
            return;
        }
        const std::vector<std::uint8_t> found = probeEvenAddressRange(*smb, 0x90u, 0x9Eu);
        if (found.empty()) {
            const QString msg = isIntelSprEmrGnrServerHostGui(ctx_.transports)
                ? (QStringLiteral("No DDR5 PMIC devices responded on 0x90..0x9E. ") +
                   QString::fromLatin1(kSprServerI3cLockedDiagnostic))
                : QStringLiteral("No DDR5 PMIC devices responded on 0x90..0x9E.");
            setStatus(msg, false, 0);
            return;
        }
        pmicRawAddrCombo_->clear();
        for (std::size_t i = 0; i < found.size(); ++i) {
            pmicRawAddrCombo_->addItem(fmtHexByte(found[i]), QVariant(static_cast<unsigned>(found[i])));
        }
        pmicRawAddrCombo_->addItem(QStringLiteral("Auto (0x90..0x9E)"), QVariant(kAutoAddrSentinel));
        pmicRawAddrCombo_->setCurrentIndex(0);
        setStatus(QStringLiteral("Discovered %1 PMIC device(s): %2.")
                      .arg(static_cast<qulonglong>(found.size()))
                      .arg(joinHexAddrs(found)),
                  false, 0);
    });
    row->addWidget(pmicRawDiscoverBtn);

    row->addWidget(new QLabel(QStringLiteral("Reg Count:"), tab));
    pmicRawCountSpin_ = new QSpinBox(tab);
    pmicRawCountSpin_->setObjectName(QStringLiteral("d10PmicRawCountSpin"));
    pmicRawCountSpin_->setRange(1, 256);
    pmicRawCountSpin_->setValue(64);
    row->addWidget(pmicRawCountSpin_);

    pmicRawReadBtn_ = new QPushButton(QStringLiteral("Read Raw Registers (pmic-raw)"), tab);
    pmicRawReadBtn_->setObjectName(QStringLiteral("d10PmicRawReadBtn"));
    connect(pmicRawReadBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onPmicRawReadClicked);
    row->addWidget(pmicRawReadBtn_);

    row->addWidget(new QLabel(QStringLiteral("Reg:"), tab));
    pmicRawRegEdit_ = new QLineEdit(QStringLiteral("0x21"), tab);
    pmicRawRegEdit_->setObjectName(QStringLiteral("d10PmicRawRegEdit"));
    pmicRawRegEdit_->setMaximumWidth(70);
    row->addWidget(pmicRawRegEdit_);

    row->addWidget(new QLabel(QStringLiteral("Val:"), tab));
    pmicRawValEdit_ = new QLineEdit(QStringLiteral("0x78"), tab);
    pmicRawValEdit_->setObjectName(QStringLiteral("d10PmicRawValEdit"));
    pmicRawValEdit_->setMaximumWidth(70);
    row->addWidget(pmicRawValEdit_);

    pmicRawWriteBtn_ = new QPushButton(QStringLiteral("Write Raw Reg"), tab);
    pmicRawWriteBtn_->setObjectName(QStringLiteral("d10PmicRawWriteBtn"));
    connect(pmicRawWriteBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onPmicRawWriteClicked);
    row->addWidget(pmicRawWriteBtn_);
    row->addStretch(1);
    lay->addLayout(row);

    pmicRawTable_ = new QTableWidget(0, 4, tab);
    pmicRawTable_->setObjectName(QStringLiteral("d10PmicRawTable"));
    configureReadOnlyTable(pmicRawTable_,
                           QStringList() << QStringLiteral("Offset")
                                         << QStringLiteral("Hex")
                                         << QStringLiteral("Dec")
                                         << QStringLiteral("Binary"));
    lay->addWidget(pmicRawTable_, 1);
    return tab;
}

QWidget *R9D10Ddr5MemPanel::buildCkdTab() {
    auto *tab = new QWidget(this);
    auto *lay = new QVBoxLayout(tab);
    lay->setSpacing(6);

    auto *row = new QHBoxLayout();
    row->addWidget(new QLabel(QStringLiteral("CKD Addr:"), tab));
    ckdAddrCombo_ = new QComboBox(tab);
    ckdAddrCombo_->setObjectName(QStringLiteral("d10CkdAddrCombo"));
    populateEvenAddressCombo(ckdAddrCombo_, 0xB0u, 0xBEu);
    row->addWidget(ckdAddrCombo_);

    ckdDiscoverBtn_ = new QPushButton(QStringLiteral("Discover CKDs (0xB0..0xBE)"), tab);
    ckdDiscoverBtn_->setObjectName(QStringLiteral("d10CkdDiscoverBtn"));
    connect(ckdDiscoverBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onCkdDiscoverClicked);
    row->addWidget(ckdDiscoverBtn_);

    ckdReadBtn_ = new QPushButton(QStringLiteral("Read 25 CKD Regs (ckd-read)"), tab);
    ckdReadBtn_->setObjectName(QStringLiteral("d10CkdReadBtn"));
    connect(ckdReadBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onCkdReadClicked);
    row->addWidget(ckdReadBtn_);

    ckdWriteBtn_ = new QPushButton(QStringLiteral("Write 25 CKD Regs (ckd-write)"), tab);
    ckdWriteBtn_->setObjectName(QStringLiteral("d10CkdWriteBtn"));
    connect(ckdWriteBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onCkdWriteClicked);
    row->addWidget(ckdWriteBtn_);
    row->addStretch(1);
    lay->addLayout(row);

    ckdTable_ = new QTableWidget(static_cast<int>(core::kDdr5CkdRegCount), 4, tab);
    ckdTable_->setObjectName(QStringLiteral("d10CkdTable"));
    ckdTable_->setHorizontalHeaderLabels(
        QStringList() << QStringLiteral("Offset")
                      << QStringLiteral("Hex Value (Editable)")
                      << QStringLiteral("Dec")
                      << QStringLiteral("Description"));
    ckdTable_->setAlternatingRowColors(true);
    ckdTable_->verticalHeader()->hide();
    ckdTable_->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    ckdTable_->horizontalHeader()->setStretchLastSection(true);
    populateCkdTable(lastCkdRegs_);
    lay->addWidget(ckdTable_, 1);
    return tab;
}

QWidget *R9D10Ddr5MemPanel::buildRcdTab() {
    auto *tab = new QWidget(this);
    auto *lay = new QVBoxLayout(tab);
    lay->setSpacing(6);

    auto *r1 = new QHBoxLayout();
    r1->addWidget(new QLabel(QStringLiteral("RCD Addr:"), tab));
    rcdAddrCombo_ = new QComboBox(tab);
    rcdAddrCombo_->setObjectName(QStringLiteral("d10RcdAddrCombo"));
    populateEvenAddressCombo(rcdAddrCombo_, 0xB0u, 0xBEu);
    r1->addWidget(rcdAddrCombo_);

    rcdDiscoverBtn_ = new QPushButton(QStringLiteral("Discover RCDs"), tab);
    rcdDiscoverBtn_->setObjectName(QStringLiteral("d10RcdDiscoverBtn"));
    connect(rcdDiscoverBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onRcdDiscoverClicked);
    r1->addWidget(rcdDiscoverBtn_);

    rcdReadBtn_ = new QPushButton(QStringLiteral("Read 576B Snapshot (rcd-read)"), tab);
    rcdReadBtn_->setObjectName(QStringLiteral("d10RcdReadBtn"));
    connect(rcdReadBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onRcdReadClicked);
    r1->addWidget(rcdReadBtn_);

    rcdWriteBtn_ = new QPushButton(QStringLiteral("Write 576B Snapshot (rcd-write)"), tab);
    rcdWriteBtn_->setObjectName(QStringLiteral("d10RcdWriteBtn"));
    connect(rcdWriteBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onRcdWriteClicked);
    r1->addWidget(rcdWriteBtn_);

    rcdErrorsBtn_ = new QPushButton(QStringLiteral("Poll DFE Errors (rcd-errors)"), tab);
    rcdErrorsBtn_->setObjectName(QStringLiteral("d10RcdErrorsBtn"));
    connect(rcdErrorsBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onRcdErrorsClicked);
    r1->addWidget(rcdErrorsBtn_);

    rcdAutoPollCheck_ = new QCheckBox(QStringLiteral("Auto-Poll DFE (500 ms)"), tab);
    rcdAutoPollCheck_->setObjectName(QStringLiteral("d10RcdAutoPollCheck"));
    rcdAutoPollCheck_->setChecked(false);
    connect(rcdAutoPollCheck_, &QCheckBox::toggled, this, &R9D10Ddr5MemPanel::onRcdAutoPollToggled);
    r1->addWidget(rcdAutoPollCheck_);
    r1->addStretch(1);
    lay->addLayout(r1);

    auto *r2 = new QHBoxLayout();
    r2->addWidget(new QLabel(QStringLiteral("Ch:"), tab));
    rcdChCombo_ = new QComboBox(tab);
    rcdChCombo_->setObjectName(QStringLiteral("d10RcdChCombo"));
    rcdChCombo_->addItem(QStringLiteral("ChA (0)"), QVariant(0));
    rcdChCombo_->addItem(QStringLiteral("ChB (1)"), QVariant(1));
    r2->addWidget(rcdChCombo_);

    r2->addWidget(new QLabel(QStringLiteral("Page:"), tab));
    rcdPageSpin_ = new QSpinBox(tab);
    rcdPageSpin_->setObjectName(QStringLiteral("d10RcdPageSpin"));
    rcdPageSpin_->setRange(0, 5);
    r2->addWidget(rcdPageSpin_);

    r2->addWidget(new QLabel(QStringLiteral("Reg:"), tab));
    rcdRegEdit_ = new QLineEdit(QStringLiteral("0x00"), tab);
    rcdRegEdit_->setObjectName(QStringLiteral("d10RcdRegEdit"));
    rcdRegEdit_->setMaximumWidth(64);
    r2->addWidget(rcdRegEdit_);

    r2->addWidget(new QLabel(QStringLiteral("DWORD (4B):"), tab));
    rcdDwordEdit_ = new QLineEdit(QStringLiteral("00 00 00 00"), tab);
    rcdDwordEdit_->setObjectName(QStringLiteral("d10RcdDwordEdit"));
    rcdDwordEdit_->setMaximumWidth(130);
    r2->addWidget(rcdDwordEdit_);

    rcdDwordReadBtn_ = new QPushButton(QStringLiteral("Read DWORD"), tab);
    rcdDwordReadBtn_->setObjectName(QStringLiteral("d10RcdDwordReadBtn"));
    connect(rcdDwordReadBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onRcdDwordReadClicked);
    r2->addWidget(rcdDwordReadBtn_);

    rcdDwordWriteBtn_ = new QPushButton(QStringLiteral("Write DWORD"), tab);
    rcdDwordWriteBtn_->setObjectName(QStringLiteral("d10RcdDwordWriteBtn"));
    connect(rcdDwordWriteBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onRcdDwordWriteClicked);
    r2->addWidget(rcdDwordWriteBtn_);

    r2->addWidget(new QLabel(QStringLiteral("RW04 Cmd:"), tab));
    rcdCmdEdit_ = new QLineEdit(QStringLiteral("0x00"), tab);
    rcdCmdEdit_->setObjectName(QStringLiteral("d10RcdCmdEdit"));
    rcdCmdEdit_->setMaximumWidth(64);
    r2->addWidget(rcdCmdEdit_);

    rcdExecCmdBtn_ = new QPushButton(QStringLiteral("Exec RW04 Cmd"), tab);
    rcdExecCmdBtn_->setObjectName(QStringLiteral("d10RcdExecCmdBtn"));
    connect(rcdExecCmdBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onRcdExecCmdClicked);
    r2->addWidget(rcdExecCmdBtn_);
    r2->addStretch(1);
    lay->addLayout(r2);

    auto *splitRow = new QHBoxLayout();
    rcdDumpView_ = new QPlainTextEdit(tab);
    rcdDumpView_->setObjectName(QStringLiteral("d10RcdDumpView"));
    rcdDumpView_->setReadOnly(true);
    rcdDumpView_->setFont(makeMonoFont());
    splitRow->addWidget(rcdDumpView_, 3);

    rcdErrorsTable_ = new QTableWidget(0, 3, tab);
    rcdErrorsTable_->setObjectName(QStringLiteral("d10RcdErrorsTable"));
    configureReadOnlyTable(rcdErrorsTable_,
                           QStringList() << QStringLiteral("DFE Pin")
                                         << QStringLiteral("ChA Errors")
                                         << QStringLiteral("ChB Errors"));
    splitRow->addWidget(rcdErrorsTable_, 2);
    lay->addLayout(splitRow, 1);

    return tab;
}

QWidget *R9D10Ddr5MemPanel::buildDimmFlexTab() {
    auto *tab = new QWidget(this);
    auto *lay = new QVBoxLayout(tab);
    lay->setSpacing(6);

    auto *r1 = new QHBoxLayout();
    r1->addWidget(new QLabel(QStringLiteral("Generation:"), tab));
    flexGenCombo_ = new QComboBox(tab);
    flexGenCombo_->setObjectName(QStringLiteral("d10FlexGenCombo"));
    flexGenCombo_->addItem(QStringLiteral("ADL Flex 1 (EC 0x02)"), QVariant(0));
    flexGenCombo_->addItem(QStringLiteral("ARL Flex 2 (EC 0x02 / STRIX 0x05)"), QVariant(1));
    flexGenCombo_->addItem(QStringLiteral("NVL Flex 3 (EC 0x0D)"), QVariant(2));
    flexGenCombo_->setCurrentIndex(2);
    r1->addWidget(flexGenCombo_);

    r1->addWidget(new QLabel(QStringLiteral("Board Product:"), tab));
    flexBoardEdit_ = new QLineEdit(QStringLiteral("ROG MAXIMUS"), tab);
    flexBoardEdit_->setObjectName(QStringLiteral("d10FlexBoardEdit"));
    flexBoardEdit_->setMaximumWidth(200);
    r1->addWidget(flexBoardEdit_);

    flexReadBtn_ = new QPushButton(QStringLiteral("Read Status (dimm-flex)"), tab);
    flexReadBtn_->setObjectName(QStringLiteral("d10FlexReadBtn"));
    connect(flexReadBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onFlexReadClicked);
    r1->addWidget(flexReadBtn_);
    r1->addStretch(1);
    lay->addLayout(r1);

    auto *r2 = new QHBoxLayout();
    flexEnableCheck_ = new QCheckBox(QStringLiteral("Enable DIMM Flex (EC[1, 0xC1])"), tab);
    flexEnableCheck_->setObjectName(QStringLiteral("d10FlexEnableCheck"));
    r2->addWidget(flexEnableCheck_);

    r2->addWidget(new QLabel(QStringLiteral("L1 Temp (C):"), tab));
    flexL1Spin_ = new QSpinBox(tab);
    flexL1Spin_->setObjectName(QStringLiteral("d10FlexL1Spin"));
    flexL1Spin_->setRange(0, 125);
    flexL1Spin_->setValue(45);
    r2->addWidget(flexL1Spin_);

    r2->addWidget(new QLabel(QStringLiteral("L2 Temp (C):"), tab));
    flexL2Spin_ = new QSpinBox(tab);
    flexL2Spin_->setObjectName(QStringLiteral("d10FlexL2Spin"));
    flexL2Spin_->setRange(0, 125);
    flexL2Spin_->setValue(55);
    r2->addWidget(flexL2Spin_);

    flexApplyBtn_ = new QPushButton(QStringLiteral("Apply Enable & Thresholds"), tab);
    flexApplyBtn_->setObjectName(QStringLiteral("d10FlexApplyBtn"));
    connect(flexApplyBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onFlexApplyClicked);
    r2->addWidget(flexApplyBtn_);
    r2->addStretch(1);
    lay->addLayout(r2);

    auto *r3 = new QHBoxLayout();
    r3->addWidget(new QLabel(QStringLiteral("Profile CSV (.sav):"), tab));
    flexCsvEdit_ = new QLineEdit(QStringLiteral("30,36,36,76,112"), tab);
    flexCsvEdit_->setObjectName(QStringLiteral("d10FlexCsvEdit"));
    r3->addWidget(flexCsvEdit_, 1);

    flexCsvDecodeBtn_ = new QPushButton(QStringLiteral("Decode CSV"), tab);
    flexCsvDecodeBtn_->setObjectName(QStringLiteral("d10FlexCsvDecodeBtn"));
    connect(flexCsvDecodeBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onFlexCsvDecodeClicked);
    r3->addWidget(flexCsvDecodeBtn_);

    flexCsvEncodeBtn_ = new QPushButton(QStringLiteral("Encode CSV"), tab);
    flexCsvEncodeBtn_->setObjectName(QStringLiteral("d10FlexCsvEncodeBtn"));
    connect(flexCsvEncodeBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onFlexCsvEncodeClicked);
    r3->addWidget(flexCsvEncodeBtn_);
    lay->addLayout(r3);

    flexTable_ = new QTableWidget(0, 3, tab);
    flexTable_->setObjectName(QStringLiteral("d10FlexTable"));
    configureReadOnlyTable(flexTable_,
                           QStringList() << QStringLiteral("Key / Timing Index")
                                         << QStringLiteral("Value")
                                         << QStringLiteral("Details"));
    lay->addWidget(flexTable_, 1);

    return tab;
}

QWidget *R9D10Ddr5MemPanel::buildMemtimeTab() {
    auto *scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    auto *tab = new QWidget(scroll);
    auto *lay = new QVBoxLayout(tab);
    lay->setSpacing(6);

    auto *barRow = new QHBoxLayout();
    barRow->addWidget(new QLabel(QStringLiteral("Platform:"), tab));
    memtimeGenCombo_ = new QComboBox(tab);
    memtimeGenCombo_->setObjectName(QStringLiteral("d10MemtimeGenCombo"));
    memtimeGenCombo_->addItem(QStringLiteral("Auto (AMD UMC / Intel NVL / SPR IMC)"), QVariant(3));
    memtimeGenCombo_->addItem(QStringLiteral("ARL (Arrow Lake)"), QVariant(1));
    memtimeGenCombo_->addItem(QStringLiteral("GNR-SP (Granite Rapids)"), QVariant(2));
    memtimeGenCombo_->addItem(QStringLiteral("NVL (Nova Lake)"), QVariant(0));
    memtimeGenCombo_->addItem(QStringLiteral("AMD UMC (AM5 / TR5)"), QVariant(4));
    memtimeGenCombo_->addItem(QStringLiteral("SPR-WS / EMR (IMC Topology, RO)"), QVariant(5));
    barRow->addWidget(memtimeGenCombo_);

    barRow->addWidget(new QLabel(QStringLiteral("MCHBAR / MC BAR:"), tab));
    memtimeBarEdit_ = new QLineEdit(QStringLiteral("0xFED10000"), tab);
    memtimeBarEdit_->setObjectName(QStringLiteral("d10MemtimeBarEdit"));
    memtimeBarEdit_->setMaximumWidth(170);
    barRow->addWidget(memtimeBarEdit_);

    memtimeResolveBarBtn_ = new QPushButton(QStringLiteral("Resolve MCHBAR"), tab);
    memtimeResolveBarBtn_->setObjectName(QStringLiteral("d10MemtimeResolveBarBtn"));
    connect(memtimeResolveBarBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onMemtimeResolveBarClicked);
    barRow->addWidget(memtimeResolveBarBtn_);

    memtimeReadFreqBtn_ = new QPushButton(QStringLiteral("Read Timings / Freq & ODT"), tab);
    memtimeReadFreqBtn_->setObjectName(QStringLiteral("d10MemtimeReadFreqBtn"));
    connect(memtimeReadFreqBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onMemtimeReadFreqClicked);
    barRow->addWidget(memtimeReadFreqBtn_);

    auto *readAmdUmcBtn = new QPushButton(QStringLiteral("Read AMD UMC Timings"), tab);
    readAmdUmcBtn->setObjectName(QStringLiteral("d10MemtimeReadAmdUmcBtn"));
    connect(readAmdUmcBtn, &QPushButton::clicked, this, [this]() {
        (void)readAmdUmcLive();
    });
    barRow->addWidget(readAmdUmcBtn);
    barRow->addStretch(1);
    lay->addLayout(barRow);

    // AMD UMC Bank & Refresh Slot selectors (1:1 with CLI `memtime --bank` / `--refresh-slot`)
    auto *umcRow = new QHBoxLayout();
    umcRow->addWidget(new QLabel(QStringLiteral("UMC Bank:"), tab));
    umcBankCombo_ = new QComboBox(tab);
    umcBankCombo_->setObjectName(QStringLiteral("d10UmcBankCombo"));
    umcBankCombo_->addItem(QStringLiteral("Auto (Scan Active Banks)"), QVariant(-1));
    for (unsigned b = 0u; b <= 22u; ++b) {
        const std::uint32_t smnBase = 0x50000u + b * 0x100000u;
        umcBankCombo_->addItem(
            QStringLiteral("Bank %1 (0x%2)")
                .arg(b)
                .arg(static_cast<qulonglong>(smnBase), 5, 16, QLatin1Char('0')).toUpper(),
            QVariant(static_cast<int>(b)));
    }
    umcRow->addWidget(umcBankCombo_);

    umcRow->addWidget(new QLabel(QStringLiteral("Refresh Slot:"), tab));
    umcRefreshSlotCombo_ = new QComboBox(tab);
    umcRefreshSlotCombo_->setObjectName(QStringLiteral("d10UmcRefreshSlotCombo"));
    umcRefreshSlotCombo_->addItem(QStringLiteral("Auto (Detect Populated)"), QVariant(-1));
    for (unsigned s = 0u; s < 16u; ++s) {
        const unsigned delta = (s / 4u) * 0x100u + (s % 4u) * 4u;
        umcRefreshSlotCombo_->addItem(
            QStringLiteral("Slot %1 (+0x%2)")
                .arg(s)
                .arg(delta, 2, 16, QLatin1Char('0')).toUpper(),
            QVariant(static_cast<int>(s)));
    }
    umcRow->addWidget(umcRefreshSlotCombo_);
    umcRow->addStretch(1);
    lay->addLayout(umcRow);

    // NVL SAGV Dynamic Frequency
    auto *sagvRow = new QHBoxLayout();
    sagvReadBtn_ = new QPushButton(QStringLiteral("Read SAGV Point"), tab);
    sagvReadBtn_->setObjectName(QStringLiteral("d10SagvReadBtn"));
    connect(sagvReadBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onSagvReadClicked);
    sagvRow->addWidget(sagvReadBtn_);

    sagvRow->addWidget(new QLabel(QStringLiteral("Target SAGV Point (0..3):"), tab));
    sagvPointSpin_ = new QSpinBox(tab);
    sagvPointSpin_->setObjectName(QStringLiteral("d10SagvPointSpin"));
    sagvPointSpin_->setRange(0, 3);
    sagvRow->addWidget(sagvPointSpin_);

    sagvWriteBtn_ = new QPushButton(QStringLiteral("Set SAGV Point"), tab);
    sagvWriteBtn_->setObjectName(QStringLiteral("d10SagvWriteBtn"));
    connect(sagvWriteBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onSagvWriteClicked);
    sagvRow->addWidget(sagvWriteBtn_);
    sagvRow->addStretch(1);
    lay->addLayout(sagvRow);

    // OC Mailbox MSR 0x150 Timing Read/Write
    auto *mbGrp = new QGroupBox(QStringLiteral("OC Mailbox (MSR 0x150) Timing Read / Write (memtime)"), tab);
    auto *mbGrid = new QGridLayout(mbGrp);

    timingUiIdxSpin_ = new QSpinBox(mbGrp);
    timingUiIdxSpin_->setObjectName(QStringLiteral("d10TimingUiIdxSpin"));
    timingUiIdxSpin_->setRange(0, 255);
    timingUiIdxSpin_->setValue(5); // CR index 5 (R8 format "1"/"2")

    timingRegEdit_ = new QLineEdit(QStringLiteral("0x01"), mbGrp);
    timingRegEdit_->setObjectName(QStringLiteral("d10TimingRegEdit"));

    timingTargetEdit_ = new QLineEdit(QStringLiteral("0x00"), mbGrp);
    timingTargetEdit_->setObjectName(QStringLiteral("d10TimingTargetEdit"));

    timingShiftSpin_ = new QSpinBox(mbGrp);
    timingShiftSpin_->setObjectName(QStringLiteral("d10TimingShiftSpin"));
    timingShiftSpin_->setRange(0, 31);

    timingMaskEdit_ = new QLineEdit(QStringLiteral("0xFF"), mbGrp);
    timingMaskEdit_->setObjectName(QStringLiteral("d10TimingMaskEdit"));

    timingValSpin_ = new QSpinBox(mbGrp);
    timingValSpin_->setObjectName(QStringLiteral("d10TimingValSpin"));
    timingValSpin_->setRange(0, 65535);
    timingValSpin_->setValue(30);

    mbGrid->addWidget(new QLabel(QStringLiteral("UI Index:"), mbGrp), 0, 0);
    mbGrid->addWidget(timingUiIdxSpin_, 0, 1);
    mbGrid->addWidget(new QLabel(QStringLiteral("Reg:"), mbGrp), 0, 2);
    mbGrid->addWidget(timingRegEdit_, 0, 3);
    mbGrid->addWidget(new QLabel(QStringLiteral("Target:"), mbGrp), 0, 4);
    mbGrid->addWidget(timingTargetEdit_, 0, 5);
    mbGrid->addWidget(new QLabel(QStringLiteral("Shift:"), mbGrp), 1, 0);
    mbGrid->addWidget(timingShiftSpin_, 1, 1);
    mbGrid->addWidget(new QLabel(QStringLiteral("Mask:"), mbGrp), 1, 2);
    mbGrid->addWidget(timingMaskEdit_, 1, 3);
    mbGrid->addWidget(new QLabel(QStringLiteral("Value:"), mbGrp), 1, 4);
    mbGrid->addWidget(timingValSpin_, 1, 5);

    auto *mbBtns = new QHBoxLayout();
    timingGeardownCheck_ = new QCheckBox(QStringLiteral("GearDown (ceil(v/2))"), mbGrp);
    timingGeardownCheck_->setObjectName(QStringLiteral("d10TimingGeardownCheck"));
    timingGeardownCheck_->setChecked(false);
    mbBtns->addWidget(timingGeardownCheck_);

    timingReadBtn_ = new QPushButton(QStringLiteral("Read NVL Timing Mailbox"), mbGrp);
    timingReadBtn_->setObjectName(QStringLiteral("d10TimingReadBtn"));
    connect(timingReadBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onTimingReadClicked);
    mbBtns->addWidget(timingReadBtn_);

    timingWriteBtn_ = new QPushButton(QStringLiteral("Write Timing Mailbox"), mbGrp);
    timingWriteBtn_->setObjectName(QStringLiteral("d10TimingWriteBtn"));
    connect(timingWriteBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onTimingWriteClicked);
    mbBtns->addWidget(timingWriteBtn_);

    trdpdenWriteBtn_ = new QPushButton(QStringLiteral("Write Split tRDPDEN (0x21)"), mbGrp);
    trdpdenWriteBtn_->setObjectName(QStringLiteral("d10TrdpdenWriteBtn"));
    connect(trdpdenWriteBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onTrdpdenWriteClicked);
    mbBtns->addWidget(trdpdenWriteBtn_);
    mbBtns->addStretch(1);
    mbGrid->addLayout(mbBtns, 2, 0, 1, 6);
    lay->addWidget(mbGrp);

    // GNR-SP Actual Timing Formula & Channel Training
    auto *gnrRow = new QHBoxLayout();
    gnrRow->addWidget(new QLabel(QStringLiteral("GNR Field:"), tab));
    gnrFieldCombo_ = new QComboBox(tab);
    gnrFieldCombo_->setObjectName(QStringLiteral("d10GnrFieldCombo"));
    gnrFieldCombo_->addItems(QStringList()
                             << QStringLiteral("T_CL") << QStringLiteral("T_RCD_WR")
                             << QStringLiteral("T_RCD_RD") << QStringLiteral("T_RAS")
                             << QStringLiteral("T_RP") << QStringLiteral("T_RTP")
                             << QStringLiteral("T_FAW") << QStringLiteral("T_RRD_L")
                             << QStringLiteral("T_RRD_S") << QStringLiteral("CMD_RATE"));
    gnrRow->addWidget(gnrFieldCombo_);

    gnrRow->addWidget(new QLabel(QStringLiteral("Raw:"), tab));
    gnrRawSpin_ = new QSpinBox(tab);
    gnrRawSpin_->setObjectName(QStringLiteral("d10GnrRawSpin"));
    gnrRawSpin_->setRange(0, 65535);
    gnrRawSpin_->setValue(20);
    gnrRow->addWidget(gnrRawSpin_);

    gnrRow->addWidget(new QLabel(QStringLiteral("CR:"), tab));
    gnrCrSpin_ = new QSpinBox(tab);
    gnrCrSpin_->setObjectName(QStringLiteral("d10GnrCrSpin"));
    gnrCrSpin_->setRange(1, 4);
    gnrCrSpin_->setValue(2);
    gnrRow->addWidget(gnrCrSpin_);

    gnrCalcBtn_ = new QPushButton(QStringLiteral("Compute GNR Timing (Offline)"), tab);
    gnrCalcBtn_->setObjectName(QStringLiteral("d10GnrCalcBtn"));
    connect(gnrCalcBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onGnrCalcClicked);
    gnrRow->addWidget(gnrCalcBtn_);

    gnrTrainReadBtn_ = new QPushButton(QStringLiteral("Read GNR RTL/IOL/IOCOMP"), tab);
    gnrTrainReadBtn_->setObjectName(QStringLiteral("d10GnrTrainReadBtn"));
    connect(gnrTrainReadBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onGnrTrainReadClicked);
    gnrRow->addWidget(gnrTrainReadBtn_);
    gnrRow->addStretch(1);
    lay->addLayout(gnrRow);

    memtimeTable_ = new QTableWidget(0, 3, tab);
    memtimeTable_->setObjectName(QStringLiteral("d10MemtimeTable"));
    configureReadOnlyTable(memtimeTable_,
                           QStringList() << QStringLiteral("Parameter")
                                         << QStringLiteral("Value")
                                         << QStringLiteral("Details"));
    memtimeTable_->setMinimumHeight(200);
    lay->addWidget(memtimeTable_, 1);

    scroll->setWidget(tab);
    return scroll;
}

QWidget *R9D10Ddr5MemPanel::buildDramTunersTab() {
    auto *scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    auto *tab = new QWidget(scroll);
    auto *lay = new QVBoxLayout(tab);
    lay->setSpacing(6);

    // Path normalizer (H17) & MRC #define parser
    auto *tunerGrp = new QGroupBox(QStringLiteral("Hidden DRAM Tuners — Safe Path Normalizer & MRC #define Parser (dram-tuners)"), tab);
    auto *tunerLay = new QVBoxLayout(tunerGrp);

    auto *pathRow = new QHBoxLayout();
    pathRow->addWidget(new QLabel(QStringLiteral("MRC Reg Path:"), tunerGrp));
    tunerPathEdit_ = new QLineEdit(QStringLiteral("mrcreg\\adl\\reg1.txt"), tunerGrp);
    tunerPathEdit_->setObjectName(QStringLiteral("d10TunerPathEdit"));
    pathRow->addWidget(tunerPathEdit_, 1);

    tunerNormalizeBtn_ = new QPushButton(QStringLiteral("Normalize Safe Path"), tunerGrp);
    tunerNormalizeBtn_->setObjectName(QStringLiteral("d10TunerNormalizeBtn"));
    connect(tunerNormalizeBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onTunerNormalizeClicked);
    pathRow->addWidget(tunerNormalizeBtn_);

    tunerPathResult_ = new QLabel(QStringLiteral("(not checked)"), tunerGrp);
    tunerPathResult_->setObjectName(QStringLiteral("d10TunerPathResult"));
    pathRow->addWidget(tunerPathResult_);
    tunerLay->addLayout(pathRow);

    tunerDefinesEdit_ = new QPlainTextEdit(tunerGrp);
    tunerDefinesEdit_->setObjectName(QStringLiteral("d10TunerDefinesEdit"));
    tunerDefinesEdit_->setFont(makeMonoFont());
    tunerDefinesEdit_->setMaximumHeight(84);
    tunerDefinesEdit_->setPlainText(
        QStringLiteral("#define RXBIAS_RX_XTALK_GMCTRL 0x1A4\n"
                       "#define LDO_DLY_CTRL 0x208\n"
                       "#define DFE_NBIAS_VOC_TRIM 0x310\n"));
    tunerLay->addWidget(tunerDefinesEdit_);

    auto *defBtns = new QHBoxLayout();
    tunerParseBtn_ = new QPushButton(QStringLiteral("Parse MRC #defines"), tunerGrp);
    tunerParseBtn_->setObjectName(QStringLiteral("d10TunerParseBtn"));
    connect(tunerParseBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onTunerParseClicked);
    defBtns->addWidget(tunerParseBtn_);

    tunerLoadFileBtn_ = new QPushButton(QStringLiteral("Load MRC File..."), tunerGrp);
    tunerLoadFileBtn_->setObjectName(QStringLiteral("d10TunerLoadFileBtn"));
    connect(tunerLoadFileBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onTunerLoadFileClicked);
    defBtns->addWidget(tunerLoadFileBtn_);
    defBtns->addStretch(1);
    tunerLay->addLayout(defBtns);

    auto *tunerSplit = new QHBoxLayout();
    tunerTable_ = new QTableWidget(0, 3, tunerGrp);
    tunerTable_->setObjectName(QStringLiteral("d10TunerTable"));
    configureReadOnlyTable(tunerTable_,
                           QStringList() << QStringLiteral("Define Name")
                                         << QStringLiteral("Hex")
                                         << QStringLiteral("Decimal"));
    tunerTable_->setMinimumHeight(140);
    tunerSplit->addWidget(tunerTable_, 1);

    tunerMetaTable_ = new QTableWidget(0, 3, tunerGrp);
    tunerMetaTable_->setObjectName(QStringLiteral("d10TunerMetaTable"));
    configureReadOnlyTable(tunerMetaTable_,
                           QStringList() << QStringLiteral("Category")
                                         << QStringLiteral("Item")
                                         << QStringLiteral("Details"));
    tunerMetaTable_->setMinimumHeight(140);
    tunerSplit->addWidget(tunerMetaTable_, 1);
    tunerLay->addLayout(tunerSplit);
    lay->addWidget(tunerGrp);

    // Offline S06 Capture JSON Replay
    auto *capGrp = new QGroupBox(QStringLiteral("Offline S06 Capture JSON Replay (12 Registered r84S06Actions)"), tab);
    auto *capLay = new QVBoxLayout(capGrp);

    captureJsonEdit_ = new QPlainTextEdit(capGrp);
    captureJsonEdit_->setObjectName(QStringLiteral("d10CaptureJsonEdit"));
    captureJsonEdit_->setFont(makeMonoFont());
    captureJsonEdit_->setMaximumHeight(84);
    captureJsonEdit_->setPlainText(
        QStringLiteral("{\"schema\":1,\"board\":\"global\",\"action\":\"s06-pmic-telemetry\","
                       "\"inputs\":{\"policy\":\"safe\",\"r1a\":170,\"r1b\":84,\"ren_hack\":true}}"));
    capLay->addWidget(captureJsonEdit_);

    auto *capBtns = new QHBoxLayout();
    captureDecodeBtn_ = new QPushButton(QStringLiteral("Decode Capture JSON"), capGrp);
    captureDecodeBtn_->setObjectName(QStringLiteral("d10CaptureDecodeBtn"));
    connect(captureDecodeBtn_, &QPushButton::clicked, this, &R9D10Ddr5MemPanel::onCaptureDecodeClicked);
    capBtns->addWidget(captureDecodeBtn_);
    capBtns->addStretch(1);
    capLay->addLayout(capBtns);

    captureTable_ = new QTableWidget(0, 4, capGrp);
    captureTable_->setObjectName(QStringLiteral("d10CaptureTable"));
    configureReadOnlyTable(captureTable_,
                           QStringList() << QStringLiteral("Control")
                                         << QStringLiteral("Label")
                                         << QStringLiteral("Raw")
                                         << QStringLiteral("Display"));
    captureTable_->setMinimumHeight(140);
    capLay->addWidget(captureTable_);
    lay->addWidget(capGrp);

    scroll->setWidget(tab);
    return scroll;
}

// ============================================================================
// Table Population Helpers
// ============================================================================

void R9D10Ddr5MemPanel::populateSpdTableFromImage(const core::Ddr5SpdImage &img,
                                                  const core::SpdSnapshot &snap) {
    spdTable_->setRowCount(0);
    const std::uint8_t spdAddr = comboAddrByte(spdAddrCombo_, 0xA0u);
    const std::uint8_t pmicPair = core::dramPmicPairAddress(spdAddr);
    appendKvRow(spdTable_, QStringLiteral("Target SPD / Paired PMIC"),
                QStringLiteral("%1 / %2").arg(fmtHexByte(spdAddr), fmtHexByte(pmicPair)),
                QStringLiteral("MR11=%1 MR12=%2 MR13=%3")
                    .arg(fmtHexByte(img.mrRegs[0x0Bu]),
                         fmtHexByte(img.mrRegs[0x0Cu]),
                         fmtHexByte(img.mrRegs[0x0Du])));
    appendKvRow(spdTable_, QStringLiteral("Decode Status"),
                snap.error == 0 ? QStringLiteral("OK") : errnoHint(snap.error),
                QStringLiteral("MemoryType=0x") +
                    QStringLiteral("%1").arg(snap.memoryType, 2, 16, QLatin1Char('0')).toUpper());
    appendKvRow(spdTable_, QStringLiteral("Base CRC"),
                snap.crcChecked ? (snap.crcValid ? QStringLiteral("VALID") : QStringLiteral("INVALID"))
                                : QStringLiteral("Not Checked"),
                QStringLiteral("0x1FE..0x1FF"));

    for (std::size_t i = 0; i < snap.fields.size(); ++i) {
        appendKvRow(spdTable_,
                    QString::fromStdString(snap.fields[i].name),
                    QString::fromStdString(snap.fields[i].value),
                    QStringLiteral("JEDEC Base"));
    }

    if (snap.cas.decoded && !snap.cas.latencies.empty()) {
        QStringList cls;
        for (std::size_t i = 0; i < snap.cas.latencies.size(); ++i) {
            cls.push_back(QString::number(snap.cas.latencies[i]));
        }
        appendKvRow(spdTable_, QStringLiteral("Supported CAS"),
                    cls.join(QStringLiteral(", ")),
                    QString::fromStdString(snap.cas.encoding));
    }

    if (snap.xmp.present) {
        appendKvRow(spdTable_, QStringLiteral("XMP Header"),
                    QStringLiteral("Rev 0x%1 (mask=0x%2)")
                        .arg(snap.xmp.revision, 2, 16, QLatin1Char('0'))
                        .arg(snap.xmp.enabledMask, 2, 16, QLatin1Char('0')),
                    snap.xmp.crc.checked
                        ? (snap.xmp.crc.valid ? QStringLiteral("CRC VALID") : QStringLiteral("CRC INVALID"))
                        : QStringLiteral("No header CRC"));

        // Safe XMP 3.0 profile name decode (H18 safe mapper)
        if (img.eeprom[0x280u] == 0x0Cu && img.eeprom[0x281u] == 0x4Au && img.eeprom[0x282u] == 0x30u) {
            for (unsigned p = 0; p < 3u; ++p) {
                const std::string safeName = core::decodeXmpProfileName(
                    &img.eeprom[0x28Eu + 16u * p], 16u, core::S06ExecutionPolicy::SafeHardwareWrite);
                if (!safeName.empty()) {
                    appendKvRow(spdTable_,
                                QStringLiteral("XMP 3.0 Profile %1 Name").arg(p + 1u),
                                QString::fromStdString(safeName),
                                QStringLiteral("SafeH18"));
                }
            }
        }
        for (std::size_t i = 0; i < snap.xmp.profiles.size(); ++i) {
            const core::SpdXmpProfile &prof = snap.xmp.profiles[i];
            QString summary = prof.enabled ? QStringLiteral("Enabled") : QStringLiteral("Disabled");
            if (!prof.name.empty()) {
                summary += QStringLiteral(" | ") + QString::fromStdString(prof.name);
            }
            if (prof.crc.checked) {
                summary += prof.crc.valid ? QStringLiteral(" | CRC OK") : QStringLiteral(" | CRC BAD");
            }
            appendKvRow(spdTable_, QStringLiteral("XMP Profile %1").arg(prof.index),
                        summary,
                        QStringLiteral("%1 values").arg(static_cast<qulonglong>(prof.values.size())));
        }
        for (std::size_t i = 0; i < snap.xmp.userProfiles.size(); ++i) {
            const core::SpdXmpProfile &up = snap.xmp.userProfiles[i];
            appendKvRow(spdTable_, QStringLiteral("XMP User %1").arg(up.index),
                        QString::fromStdString(up.storageState),
                        up.crc.checked
                            ? (up.crc.valid ? QStringLiteral("CRC OK") : QStringLiteral("CRC BAD"))
                            : QStringLiteral("Unchecked"));
        }
    }

    if (snap.expo.present) {
        const core::SpdExpo &expo = snap.expo;
        const QString expoRevLabel = !expo.crc.checked
            ? QStringLiteral("Block truncated")
            : (expo.revision == 0x10u
                   ? QStringLiteral("Rev 0x10 (1.0)")
                   : (expo.revision == 0x11u
                          ? QStringLiteral("Rev 0x11 (1.1)")
                          : QStringLiteral("Rev 0x%1").arg(expo.revision, 2, 16, QLatin1Char('0'))));
        const QString expoState = !expo.crc.checked
            ? QStringLiteral("Block truncated")
            : (!expo.crc.valid
                   ? QStringLiteral("Bundle CRC INVALID")
                   : ((expo.revision != 0x10u && expo.revision != 0x11u)
                          ? QStringLiteral("Unsupported revision")
                          : QStringLiteral("Bundle CRC VALID")));
        appendKvRow(spdTable_, QStringLiteral("AMD EXPO"),
                    QStringLiteral("%1 (%2 profiles)")
                        .arg(expoRevLabel)
                        .arg(static_cast<qulonglong>(expo.profiles.size())),
                    expoState);
        if (expo.crc.checked) {
            appendKvRow(spdTable_, QStringLiteral("EXPO CRC stored / computed"),
                        QStringLiteral("%1 / %2")
                            .arg(expo.crc.stored, 4, 16, QLatin1Char('0'))
                            .arg(expo.crc.computed, 4, 16, QLatin1Char('0')),
                        expoState);
            appendKvRow(spdTable_, QStringLiteral("EXPO Configuration / feature bytes"),
                        QStringLiteral("%1 / %2")
                            .arg(expo.configurationRaw, 2, 16, QLatin1Char('0'))
                            .arg(expo.featuresRaw, 2, 16, QLatin1Char('0')),
                        QStringLiteral("hex | %1").arg(expoState));
        }
        for (std::size_t i = 0; i < expo.profiles.size(); ++i) {
            const core::SpdExpoProfile &prof = expo.profiles[i];
            const QString prefix = QStringLiteral("EXPO %1").arg(prof.index);
            const QString profStatus = !prof.enabled
                ? QStringLiteral("Disabled")
                : (prof.error != 0 ? errnoHint(prof.error) : QStringLiteral("Block CRC valid"));
            appendKvRow(spdTable_,
                        QStringLiteral("%1 Stored profile").arg(prefix),
                        prof.enabled ? QStringLiteral("Enabled") : QStringLiteral("Disabled"),
                        profStatus);
            for (std::size_t vi = 0; vi < prof.values.size(); ++vi) {
                const core::SpdQuantity &q = prof.values[vi];
                const QString valWithUnit = q.unit.empty()
                    ? QString::number(q.value)
                    : QStringLiteral("%1 %2").arg(q.value).arg(QString::fromStdString(q.unit));
                appendKvRow(spdTable_,
                            QStringLiteral("%1 %2").arg(prefix, QString::fromStdString(q.name)),
                            valWithUnit,
                            profStatus);
            }
            for (std::size_t ei = 0; ei < prof.storedEnhancedTimings.size(); ++ei) {
                const core::SpdQuantity &q = prof.storedEnhancedTimings[ei];
                const QString valWithUnit = q.unit.empty()
                    ? QString::number(q.value)
                    : QStringLiteral("%1 %2").arg(q.value).arg(QString::fromStdString(q.unit));
                appendKvRow(spdTable_,
                            QStringLiteral("%1 Stored enhanced %2").arg(prefix, QString::fromStdString(q.name)),
                            valWithUnit,
                            QStringLiteral("CRC OK; enable unknown"));
            }
        }
    }
}

void R9D10Ddr5MemPanel::populateSpdHexPreview(const core::Ddr5SpdImage &img) {
    QString out;
    out.reserve(3200);
    for (std::size_t i = 0; i < img.eeprom.size(); ++i) {
        if (i > 0u) {
            out.append((i % 16u == 0u) ? QLatin1Char('\n') : QLatin1Char(' '));
        }
        out.append(QStringLiteral("%1").arg(static_cast<unsigned>(img.eeprom[i]), 2, 16, QLatin1Char('0')).toUpper());
    }
    spdHexEdit_->setPlainText(out);
}

void R9D10Ddr5MemPanel::appendPmicTableRows(std::uint8_t addr,
                                            const core::PmicSettings &set,
                                            const core::PmicTelemetry &tel,
                                            bool prefixAddr) {
    const bool renHack = pmicRenHackCheck_ && pmicRenHackCheck_->isChecked();
    const unsigned dispSwa = core::applyRenesasHackReadMv(set.swaMv, renHack);
    const unsigned dispSwb = core::applyRenesasHackReadMv(set.swbMv, renHack);
    const QString pfx = prefixAddr ? QStringLiteral("[%1] ").arg(fmtHexByte(addr)) : QString();

    appendKvRow(pmicTable_, pfx + QStringLiteral("Vendor"),
                QString::fromLatin1(core::pmicVendorName(set.vendor, core::S06ExecutionPolicy::SafeHardwareWrite)),
                set.secureMode ? QStringLiteral("Secure Mode (Locked)") : QStringLiteral("Programmable Mode"));
    appendKvRow(pmicTable_, pfx + QStringLiteral("SWA / SWB Step"),
                QStringLiteral("%1 mV / %2 mV").arg(set.swaStepMv).arg(set.swbStepMv),
                renHack ? QStringLiteral("Renesas +650 mV offset active") : QStringLiteral("Standard"));
    appendKvRow(pmicTable_, pfx + QStringLiteral("SWA Setpoint / ADC"),
                QStringLiteral("%1 mV / %2 mV").arg(dispSwa).arg(tel.swaMv),
                QStringLiteral("Iout = %1 A").arg(QString::number(tel.swaCurrentA, 'f', 3)));
    appendKvRow(pmicTable_, pfx + QStringLiteral("SWB Setpoint / ADC"),
                QStringLiteral("%1 mV / %2 mV").arg(dispSwb).arg(tel.swbMv),
                QStringLiteral("Iout = %1 A").arg(QString::number(tel.swbCurrentA, 'f', 3)));
    appendKvRow(pmicTable_, pfx + QStringLiteral("SWC Setpoint / ADC"),
                QStringLiteral("%1 mV / %2 mV").arg(set.swcMv).arg(tel.swcMv),
                QStringLiteral("Iout = %1 A").arg(QString::number(tel.swcCurrentA, 'f', 3)));
    appendKvRow(pmicTable_, pfx + QStringLiteral("VIN_BULK"),
                QStringLiteral("%1 mV").arg(tel.vinBulkMv),
                QStringLiteral("ADC mux 0xA8"));
    appendKvRow(pmicTable_, pfx + QStringLiteral("V18 / V10 Setpoint (ADC)"),
                QStringLiteral("%1 / %2 mV (%3 / %4 mV)")
                    .arg(set.v18Mv).arg(set.v10Mv).arg(tel.v18Mv).arg(tel.v10Mv),
                QStringLiteral("LDO Rails"));
    appendKvRow(pmicTable_, pfx + QStringLiteral("Switching Freq A/B/C"),
                QStringLiteral("%1 / %2 / %3 kHz").arg(set.fswAKhz).arg(set.fswBKhz).arg(set.fswCKhz),
                QStringLiteral("R29 / R2A"));
    appendKvRow(pmicTable_, pfx + QStringLiteral("PMIC Temperature"),
                QString::fromStdString(tel.tempLabel),
                QStringLiteral("R33 code=%1").arg(static_cast<unsigned>(tel.tempCode)));
}

void R9D10Ddr5MemPanel::populatePmicTable(const core::PmicSettings &set,
                                          const core::PmicTelemetry &tel) {
    pmicTable_->setRowCount(0);
    appendPmicTableRows(comboAddrByte(pmicAddrCombo_, 0x90u), set, tel, false);
}

void R9D10Ddr5MemPanel::populatePmicTableMulti(const std::vector<PmicDimmReading> &readings,
                                               const std::vector<std::uint8_t> &detectedAddrs) {
    pmicTable_->setRowCount(0);
    if (!detectedAddrs.empty()) {
        appendKvRow(pmicTable_, QStringLiteral("Detected PMIC Addrs"),
                    joinHexAddrs(detectedAddrs),
                    QStringLiteral("%1 DIMM(s) read").arg(static_cast<qulonglong>(readings.size())));
    }
    const bool multi = readings.size() > 1u;
    for (std::size_t i = 0; i < readings.size(); ++i) {
        appendPmicTableRows(readings[i].addr, readings[i].settings, readings[i].telemetry, multi);
    }
}

void R9D10Ddr5MemPanel::populatePmicRawTable(const std::vector<std::uint8_t> &regs) {
    pmicRawTable_->setRowCount(static_cast<int>(regs.size()));
    for (std::size_t i = 0; i < regs.size(); ++i) {
        const int r = static_cast<int>(i);
        pmicRawTable_->setItem(r, 0, new QTableWidgetItem(fmtHexByte(static_cast<std::uint8_t>(i))));
        pmicRawTable_->setItem(r, 1, new QTableWidgetItem(fmtHexByte(regs[i])));
        pmicRawTable_->setItem(r, 2, new QTableWidgetItem(QString::number(static_cast<unsigned>(regs[i]))));
        pmicRawTable_->setItem(r, 3, new QTableWidgetItem(fmtBinaryByte(regs[i])));
    }
}

void R9D10Ddr5MemPanel::populateCkdTable(const std::array<std::uint8_t, 25> &regs) {
    ckdTable_->setRowCount(static_cast<int>(core::kDdr5CkdRegCount));
    for (std::size_t i = 0; i < core::kDdr5CkdRegCount; ++i) {
        const int r = static_cast<int>(i);
        const std::uint8_t off = core::kDdr5CkdRegOffsets[i];
        setReadOnlyItem(ckdTable_, r, 0, fmtHexByte(off));
        ckdTable_->setItem(r, 1, new QTableWidgetItem(fmtHexByte(regs[i])));
        setReadOnlyItem(ckdTable_, r, 2, QString::number(static_cast<unsigned>(regs[i])));
        setReadOnlyItem(ckdTable_, r, 3, QString::fromLatin1(ckdOffsetDescription(off)));
    }
}

void R9D10Ddr5MemPanel::populateRcdErrorsTable(const std::array<std::uint16_t, 8> &chA,
                                               const std::array<std::uint16_t, 8> &chB) {
    rcdErrorsTable_->setRowCount(8);
    for (std::size_t i = 0; i < 8u; ++i) {
        const int r = static_cast<int>(i);
        rcdErrorsTable_->setItem(r, 0, new QTableWidgetItem(QStringLiteral("Pin %1").arg(r)));
        rcdErrorsTable_->setItem(r, 1, new QTableWidgetItem(QString::number(static_cast<unsigned>(chA[i]))));
        rcdErrorsTable_->setItem(r, 2, new QTableWidgetItem(QString::number(static_cast<unsigned>(chB[i]))));
    }
}

void R9D10Ddr5MemPanel::populateFlexTableFromStatus(const core::DimmFlexStatus &st,
                                                    std::uint8_t tempReg) {
    flexTable_->setRowCount(0);
    appendKvRow(flexTable_, QStringLiteral("Enabled"),
                st.enabled ? QStringLiteral("Enabled") : QStringLiteral("Disabled"),
                QStringLiteral("EC[1, 0xC1]"));
    appendKvRow(flexTable_, QStringLiteral("Active Level"),
                QString::number(static_cast<unsigned>(st.activeLevel)),
                QStringLiteral("EC[1, 0xC5] + 1"));
    appendKvRow(flexTable_, QStringLiteral("DIMM Temperature"),
                QStringLiteral("%1 C").arg(static_cast<unsigned>(st.temperatureC)),
                QStringLiteral("EC[1, %1]").arg(fmtHexByte(tempReg)));
    appendKvRow(flexTable_, QStringLiteral("Threshold L1 / L2"),
                QStringLiteral("%1 C / %2 C")
                    .arg(static_cast<unsigned>(st.thresholdL1C))
                    .arg(static_cast<unsigned>(st.thresholdL2C)),
                QStringLiteral("EC[1, 0xC6] / EC[1, 0xC7]"));
}

void R9D10Ddr5MemPanel::populateTunerStaticMeta() {
    if (!tunerMetaTable_) return;
    tunerMetaTable_->setRowCount(0);

    const std::vector<std::string> &gnrTabs = core::gnrDramTunerTabNames();
    QStringList gnrList;
    for (std::size_t i = 0; i < gnrTabs.size(); ++i) {
        gnrList.push_back(QString::fromStdString(gnrTabs[i]));
    }
    appendKvRow(tunerMetaTable_, QStringLiteral("GNR-SP Tabs"),
                QString::number(static_cast<qulonglong>(gnrTabs.size())),
                gnrList.join(QStringLiteral(", ")));

    const std::vector<std::string> &nvlTabs = core::nvlDramTunerTabNames();
    QStringList nvlList;
    for (std::size_t i = 0; i < nvlTabs.size(); ++i) {
        nvlList.push_back(QString::fromStdString(nvlTabs[i]));
    }
    appendKvRow(tunerMetaTable_, QStringLiteral("NVL Tabs"),
                QString::number(static_cast<qulonglong>(nvlTabs.size())),
                nvlList.join(QStringLiteral(", ")));

    const std::vector<core::GnrTunerStringDelta> &deltas = core::gnrSpR8TunerStringDeltas();
    for (std::size_t i = 0; i < deltas.size(); ++i) {
        appendKvRow(tunerMetaTable_,
                    QStringLiteral("GNR R8 Delta #%1").arg(static_cast<qulonglong>(i + 1u)),
                    QString::fromLatin1(deltas[i].newR8Label),
                    QStringLiteral("replaces %1 (x%2)")
                        .arg(QString::fromLatin1(deltas[i].oldLabel))
                        .arg(deltas[i].occurrences));
    }

    const std::vector<core::R84S06ClassInventoryEntry> &inv = core::r84S06ClassInventory();
    appendKvRow(tunerMetaTable_, QStringLiteral("S06 Class Inventory"),
                QStringLiteral("%1 classes").arg(static_cast<qulonglong>(inv.size())),
                QStringLiteral("DDR5 SPD/PMIC/CKD/RCD/DIMM Flex/Memtime/Tuners"));
}

// ============================================================================
// 1. SPD Operations (`spd-read`, `spd-write`, `spd-decode`)
// ============================================================================

bool R9D10Ddr5MemPanel::readSpdLive() {
    const bool autoAddr = isComboAutoAddr(spdAddrCombo_);
    std::uint8_t addr = comboAddrByte(spdAddrCombo_, 0xA0u);
    std::vector<std::uint8_t> detectedAddrs;
    if (autoAddr && !spdTransportOverride_) {
        const int mode = spdBusCombo_ ? spdBusCombo_->currentData().toInt() : 0;
        const bool releaseMux = spdEcMuxCheck_ && spdEcMuxCheck_->isChecked();
        QString probeErr;
        const int prc = probeSpdAddressesGui(
            ctx_.transports, mode, spdBaseEdit_ ? spdBaseEdit_->text() : QString(),
            releaseMux, detectedAddrs, probeErr);
        if (prc != 0) {
            setStatus(QStringLiteral("SPD auto-discovery unavailable: %1").arg(probeErr), true, prc);
            return false;
        }
        if (detectedAddrs.empty()) {
            const QString msg = isIntelSprEmrGnrServerHostGui(ctx_.transports)
                ? (QStringLiteral("No DDR5 SPD devices responded on 0xA0..0xAE. ") +
                   QString::fromLatin1(kSprServerI3cLockedDiagnostic))
                : QStringLiteral("No DDR5 SPD devices responded on 0xA0..0xAE.");
            setStatus(msg, true, -ENXIO);
            return false;
        }
        addr = detectedAddrs.front();
    }

    core::R8Spd5118Transport *transport = spdTransportOverride_.get();
    std::unique_ptr<core::R8Spd5118Transport> owned;
    if (!transport) {
        QString err;
        owned = createSpdTransport(err);
        if (!owned) {
            setStatus(QStringLiteral("SPD read unavailable: %1").arg(err), true, -ENODEV);
            return false;
        }
        transport = owned.get();
    }

    core::SpdReadReport rep;
    const int rc = spdSession_.readFromTarget(*transport, addr, &rep);
    spdProgress_->setValue(static_cast<int>(rep.progressPercent));
    spdLog_->clear();
    for (std::size_t i = 0; i < rep.logLines.size(); ++i) {
        spdLog_->appendPlainText(QString::fromStdString(rep.logLines[i]));
    }
    if (rc != 0) {
        setStatus(QStringLiteral("SPD read from %1 failed: %2").arg(fmtHexByte(addr), errnoHint(rc)),
                  true, rc);
        return false;
    }

    const core::SpdSnapshot snap = spdSession_.decodeOfflineSnapshot();
    populateSpdTableFromImage(spdSession_.image(), snap);
    if (autoAddr) {
        const std::uint8_t pmicPair = core::dramPmicPairAddress(addr);
        if (spdTable_->rowCount() > 0 && spdTable_->item(0, 1)) {
            spdTable_->item(0, 1)->setText(
                QStringLiteral("%1 / %2").arg(fmtHexByte(addr), fmtHexByte(pmicPair)));
        }
        if (!detectedAddrs.empty()) {
            appendKvRow(spdTable_, QStringLiteral("Detected SPD Addrs"),
                        joinHexAddrs(detectedAddrs),
                        QStringLiteral("Auto-discovered 0xA0..0xAE"));
        }
    }
    populateSpdHexPreview(spdSession_.image());
    const QString detectedSuffix =
        detectedAddrs.empty()
            ? QString()
            : QStringLiteral(" [detected: %1]").arg(joinHexAddrs(detectedAddrs));
    setStatus(QStringLiteral("SPD read from %1 complete (1024B EEPROM + 64B MR, CRC %2)%3.")
                  .arg(fmtHexByte(addr),
                       snap.crcValid ? QStringLiteral("VALID") : QStringLiteral("CHECK"),
                       detectedSuffix),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::writeSpdLive() {
    if (!spdSession_.isLoaded()) {
        setStatus(QStringLiteral("SPD write aborted: load a 0x450 .bin or read/decode an SPD image first."),
                  true, -ENOENT);
        return false;
    }
    if (isComboAutoAddr(spdAddrCombo_)) {
        setStatus(QStringLiteral("SPD write requires an explicit target address (click Discover SPDs or select 0xA0..0xAE)."),
                  true, -EINVAL);
        return false;
    }

    const std::uint8_t addr = comboAddrByte(spdAddrCombo_, 0xA0u);
    core::R8Spd5118Transport *transport = spdTransportOverride_.get();
    std::unique_ptr<core::R8Spd5118Transport> owned;
    if (!transport) {
        QString err;
        owned = createSpdTransport(err);
        if (!owned) {
            setStatus(QStringLiteral("SPD write unavailable: %1").arg(err), true, -ENODEV);
            return false;
        }
        transport = owned.get();
    }

    const bool confirmed = confirmWrite(
        QStringLiteral("Confirm DDR5 SPD EEPROM Write"),
        QStringLiteral("Write 1024-byte DDR5 SPD EEPROM to target %1?\n"
                       "SafeHardwareWrite policy active: BIOS WP gate enforced, MR0..63 protected, tWR=%2 us, byte readback verified.")
            .arg(fmtHexByte(addr))
            .arg(spdTwrSpin_->value()));
    if (!confirmed) {
        setStatus(QStringLiteral("SPD write to %1 cancelled by user.").arg(fmtHexByte(addr)),
                  false, -ECANCELED);
        return false;
    }

    core::SpdWriteOptions opts;
    opts.policy = core::S06ExecutionPolicy::SafeHardwareWrite;
    opts.confirmWrite = true;
    opts.leaveWriteProtectOff = spdLeaveWpOffCheck_->isChecked();
    opts.writeProtectCriticalParts = spdWpCriticalCheck_->isChecked();
    opts.isAsusJumperBoard = spdAsusJumperCheck_->isChecked();
    opts.eepromTwrUs = static_cast<std::uint32_t>(spdTwrSpin_->value());

    const core::SpdWriteReport rep = spdSession_.writeToTarget(*transport, addr, opts);
    spdLog_->clear();
    for (std::size_t i = 0; i < rep.logLines.size(); ++i) {
        spdLog_->appendPlainText(QString::fromStdString(rep.logLines[i]));
    }
    if (rep.error != 0) {
        spdProgress_->setValue(0);
        setStatus(QStringLiteral("SPD write to %1 failed: %2 (written=%3, skippedLocked=%4)")
                      .arg(fmtHexByte(addr), errnoHint(rep.error))
                      .arg(static_cast<qulonglong>(rep.bytesWritten))
                      .arg(static_cast<qulonglong>(rep.bytesSkippedLocked)),
                  true, rep.error);
        return false;
    }

    spdProgress_->setValue(100);
    setStatus(QStringLiteral("SPD write to %1 succeeded (written=%2 B, skippedLocked=%3 B).")
                  .arg(fmtHexByte(addr))
                  .arg(static_cast<qulonglong>(rep.bytesWritten))
                  .arg(static_cast<qulonglong>(rep.bytesSkippedLocked)),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::loadSpdBinBytes(const std::vector<std::uint8_t> &raw) {
    if (raw.size() == core::kDdr5SpdBinFileSize) {
        const int rc = spdSession_.loadBinBytes(raw);
        if (rc != 0) {
            setStatus(QStringLiteral("Invalid 0x450 DDR5_SPD_Bin container: %1").arg(errnoHint(rc)),
                      true, rc);
            return false;
        }
        const core::SpdSnapshot snap = spdSession_.decodeOfflineSnapshot();
        populateSpdTableFromImage(spdSession_.image(), snap);
        populateSpdHexPreview(spdSession_.image());
        spdProgress_->setValue(100);
        setStatus(QStringLiteral("Loaded 0x450 DDR5_SPD_Bin (1104 B); Base CRC %1.")
                      .arg(snap.crcValid ? QStringLiteral("VALID") : QStringLiteral("INVALID")),
                  false, 0);
        return true;
    }

    if (raw.size() == core::kDdr5SpdEepromSize) {
        core::Ddr5SpdImage img;
        std::copy(raw.begin(), raw.end(), img.eeprom.begin());
        std::vector<std::uint8_t> framed;
        core::encodeDdr5SpdBin(img, framed);
        const int rc = spdSession_.loadBinBytes(framed);
        if (rc != 0) {
            setStatus(QStringLiteral("Failed to stage 1024B SPD image: %1").arg(errnoHint(rc)), true, rc);
            return false;
        }
        const core::SpdSnapshot snap = spdSession_.decodeOfflineSnapshot();
        populateSpdTableFromImage(spdSession_.image(), snap);
        populateSpdHexPreview(spdSession_.image());
        spdProgress_->setValue(100);
        setStatus(QStringLiteral("Decoded 1024B raw DDR5 SPD EEPROM offline; Base CRC %1.")
                      .arg(snap.crcValid ? QStringLiteral("VALID") : QStringLiteral("INVALID")),
                  false, 0);
        return true;
    }

    if (raw.size() == 512u) {
        const core::SpdSnapshot snap = core::decodeSpd(raw);
        core::Ddr5SpdImage preview;
        std::copy(raw.begin(), raw.end(), preview.eeprom.begin());
        populateSpdTableFromImage(preview, snap);
        spdProgress_->setValue(100);
        setStatus(QStringLiteral("Decoded 512B SPD offline (DDR4/legacy); Base CRC %1.")
                      .arg(snap.crcValid ? QStringLiteral("VALID") : QStringLiteral("INVALID")),
                  snap.error != 0, snap.error);
        return snap.error == 0;
    }

    setStatus(QStringLiteral("Unsupported SPD size (%1 bytes; expected 1104B 0x450 bin, 1024B DDR5, or 512B DDR4).")
                  .arg(static_cast<qulonglong>(raw.size())),
              true, -EINVAL);
    return false;
}

bool R9D10Ddr5MemPanel::decodeSpdHexText(const QString &hexText) {
    std::vector<std::uint8_t> bytes;
    QString err;
    if (!parseHexByteStream(hexText, bytes, err)) {
        setStatus(QStringLiteral("SPD hex decode error: %1").arg(err), true, -EINVAL);
        return false;
    }
    return loadSpdBinBytes(bytes);
}

bool R9D10Ddr5MemPanel::loadSpdFromFile(const QString &path) {
    if (path.isEmpty()) {
        setStatus(QStringLiteral("SPD file load aborted: empty path."), true, -EINVAL);
        return false;
    }
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        setStatus(QStringLiteral("Failed to open SPD file: %1").arg(f.errorString()), true, -EIO);
        return false;
    }
    const qint64 maxBytes = 256 * 1024;
    if (f.size() > maxBytes) {
        setStatus(QStringLiteral("SPD file exceeds 256 KiB limit."), true, -EINVAL);
        return false;
    }
    const QByteArray raw = f.read(maxBytes + 1);
    f.close();
    if (raw.size() > maxBytes) {
        setStatus(QStringLiteral("SPD file exceeds 256 KiB limit."), true, -EINVAL);
        return false;
    }

    if (static_cast<std::size_t>(raw.size()) == core::kDdr5SpdBinFileSize ||
        static_cast<std::size_t>(raw.size()) == core::kDdr5SpdEepromSize ||
        static_cast<std::size_t>(raw.size()) == 512u) {
        std::vector<std::uint8_t> vec(static_cast<std::size_t>(raw.size()), 0u);
        std::memcpy(vec.data(), raw.constData(), static_cast<std::size_t>(raw.size()));
        return loadSpdBinBytes(vec);
    }

    return decodeSpdHexText(QString::fromUtf8(raw));
}

bool R9D10Ddr5MemPanel::exportSpdBinToFile(const QString &path) {
    if (!spdSession_.isLoaded()) {
        setStatus(QStringLiteral("SPD export aborted: no SPD image loaded."), true, -ENOENT);
        return false;
    }
    std::vector<std::uint8_t> out;
    const int rc = spdSession_.saveCurrentBytes(out);
    if (rc != 0) {
        setStatus(QStringLiteral("SPD encode failed: %1").arg(errnoHint(rc)), true, rc);
        return false;
    }
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        setStatus(QStringLiteral("Failed to write SPD .bin: %1").arg(f.errorString()), true, -EIO);
        return false;
    }
    const qint64 written = f.write(reinterpret_cast<const char *>(out.data()),
                                   static_cast<qint64>(out.size()));
    f.close();
    if (written != static_cast<qint64>(out.size())) {
        setStatus(QStringLiteral("Short write exporting SPD .bin."), true, -EIO);
        return false;
    }
    setStatus(QStringLiteral("Exported 0x450 DDR5_SPD_Bin (%1 bytes, Safe CRC sealed) to %2.")
                  .arg(static_cast<qulonglong>(out.size()))
                  .arg(path),
              false, 0);
    return true;
}

// ============================================================================
// 2. PMIC & EC_PMIC2 Operations (`pmic-read`, `pmic-write`, 0xCF9 Gate)
// ============================================================================

bool R9D10Ddr5MemPanel::readPmicLive() {
    core::R8SmbusI2cTransport *smb = activeSmbusTransport();
    if (!smb) {
        setStatus(QStringLiteral("PMIC read unavailable: no SMBus/I2C transport bound."), true, -ENODEV);
        return false;
    }
    const bool autoAddr = isComboAutoAddr(pmicAddrCombo_);
    std::vector<std::uint8_t> targetAddrs;
    std::vector<std::uint8_t> detectedAddrs;
    if (autoAddr) {
        detectedAddrs = probeEvenAddressRange(*smb, 0x90u, 0x9Eu);
        if (detectedAddrs.empty()) {
            const QString msg = isIntelSprEmrGnrServerHostGui(ctx_.transports)
                ? (QStringLiteral("No DDR5 PMIC devices responded on 0x90..0x9E. ") +
                   QString::fromLatin1(kSprServerI3cLockedDiagnostic))
                : QStringLiteral("No DDR5 PMIC devices responded on 0x90..0x9E.");
            setStatus(msg, true, -ENXIO);
            return false;
        }
        targetAddrs = detectedAddrs;
    } else {
        targetAddrs.push_back(comboAddrByte(pmicAddrCombo_, 0x90u));
    }

    std::vector<PmicDimmReading> readings;
    readings.reserve(targetAddrs.size());
    for (std::size_t i = 0; i < targetAddrs.size(); ++i) {
        PmicDimmReading item;
        item.addr = targetAddrs[i];
        int rc = core::readPmicSettings(*smb, item.addr, item.settings);
        if (rc == 0) {
            // R12 live PMIC ADC settle delay (5 ms per mux step; 10 ms initial)
            // prevents off-by-one stale R31 readback on Richtek/Renesas/MPS/Anpec PMIC5000/5010.
            rc = core::readPmicTelemetry(
                *smb, item.addr, core::S06ExecutionPolicy::SafeHardwareWrite, item.telemetry, 5u);
        }
        if (rc != 0) {
            setStatus(QStringLiteral("PMIC read @ %1 failed: %2").arg(fmtHexByte(item.addr), errnoHint(rc)),
                      true, rc);
            return false;
        }
        readings.push_back(item);
    }

    lastPmicReadings_ = readings;
    const PmicDimmReading &primary = readings.front();
    lastPmicSettings_ = primary.settings;
    lastPmicTelemetry_ = primary.telemetry;
    if (readings.size() > 1u) {
        populatePmicTableMulti(readings, detectedAddrs);
    } else {
        populatePmicTable(primary.settings, primary.telemetry);
        if (!detectedAddrs.empty()) {
            appendKvRow(pmicTable_, QStringLiteral("Detected PMIC Addrs"),
                        joinHexAddrs(detectedAddrs),
                        QStringLiteral("Active target: %1").arg(fmtHexByte(primary.addr)));
        }
    }

    const bool allowAnpecHighV = (primary.settings.vendor == core::PmicVendor::Anpec && !primary.settings.secureMode);
    pmicAnpecHighVCheck_->setEnabled(allowAnpecHighV);
    pmicAnpecHighVCheck_->setChecked(
        allowAnpecHighV && (primary.settings.swaStepMv == 10u || primary.settings.swbStepMv == 10u));

    const bool renHack = pmicRenHackCheck_->isChecked();
    const unsigned dispSwa = core::applyRenesasHackReadMv(primary.settings.swaMv, renHack);
    const unsigned dispSwb = core::applyRenesasHackReadMv(primary.settings.swbMv, renHack);
    pmicSwaSpin_->setValue(static_cast<int>(std::min(2500u, std::max(800u, dispSwa))));
    pmicSwbSpin_->setValue(static_cast<int>(std::min(2500u, std::max(800u, dispSwb))));
    pmicSwcSpin_->setValue(static_cast<int>(std::min(2135u, std::max(1500u, primary.settings.swcMv))));

    if (readings.size() > 1u) {
        QStringList summaries;
        for (std::size_t i = 0; i < readings.size(); ++i) {
            const PmicDimmReading &d = readings[i];
            const unsigned dSwa = core::applyRenesasHackReadMv(d.settings.swaMv, renHack);
            const unsigned dSwb = core::applyRenesasHackReadMv(d.settings.swbMv, renHack);
            summaries.push_back(
                QStringLiteral("%1(%2, SWA=%3 mV, SWB=%4 mV, Temp=%5)")
                    .arg(fmtHexByte(d.addr),
                         QString::fromLatin1(core::pmicVendorName(d.settings.vendor)))
                    .arg(dSwa)
                    .arg(dSwb)
                    .arg(QString::fromStdString(d.telemetry.tempLabel)));
        }
        setStatus(QStringLiteral("PMIC Auto read OK (%1 DIMMs: %2): %3.")
                      .arg(static_cast<qulonglong>(readings.size()))
                      .arg(joinHexAddrs(detectedAddrs), summaries.join(QStringLiteral("; "))),
                  false, 0);
    } else {
        const QString detectedSuffix =
            detectedAddrs.empty()
                ? QString()
                : QStringLiteral(" [detected: %1]").arg(joinHexAddrs(detectedAddrs));
        setStatus(QStringLiteral("PMIC @ %1 read OK (%2, SWA=%3 mV, SWB=%4 mV, Temp=%5)%6.")
                      .arg(fmtHexByte(primary.addr),
                           QString::fromLatin1(core::pmicVendorName(primary.settings.vendor)))
                      .arg(dispSwa)
                      .arg(dispSwb)
                      .arg(QString::fromStdString(primary.telemetry.tempLabel), detectedSuffix),
                  false, 0);
    }
    return true;
}

bool R9D10Ddr5MemPanel::applyPmicLive() {
    if (isComboAutoAddr(pmicAddrCombo_)) {
        setStatus(QStringLiteral("PMIC write requires an explicit target address (click Discover PMICs or select 0x90..0x9E)."),
                  true, -EINVAL);
        return false;
    }
    core::R8SmbusI2cTransport *smb = activeSmbusTransport();
    if (!smb) {
        setStatus(QStringLiteral("PMIC apply unavailable: no SMBus/I2C transport bound."), true, -ENODEV);
        return false;
    }
    const std::uint8_t addr = comboAddrByte(pmicAddrCombo_, 0x90u);
    const bool renHack = pmicRenHackCheck_->isChecked();
    unsigned hwSwa = static_cast<unsigned>(pmicSwaSpin_->value());
    unsigned hwSwb = static_cast<unsigned>(pmicSwbSpin_->value());
    int rc = core::encodeRenesasHackWriteMv(hwSwa, renHack, core::S06ExecutionPolicy::SafeHardwareWrite, hwSwa);
    if (rc == 0) {
        rc = core::encodeRenesasHackWriteMv(hwSwb, renHack, core::S06ExecutionPolicy::SafeHardwareWrite, hwSwb);
    }
    if (rc != 0) {
        setStatus(QStringLiteral("PMIC setpoint out of Renesas Hack safe range: %1").arg(errnoHint(rc)),
                  true, rc);
        return false;
    }

    core::PmicSettings cfg = lastPmicSettings_;
    cfg.swaMv = hwSwa;
    cfg.swbMv = hwSwb;
    cfg.swcMv = static_cast<unsigned>(pmicSwcSpin_->value());
    cfg.v18Mv = pmicV18Combo_->currentData().toUInt();
    cfg.v10Mv = pmicV10Combo_->currentData().toUInt();
    cfg.fswAKhz = pmicFswACombo_->currentData().toUInt();
    cfg.fswBKhz = pmicFswBCombo_->currentData().toUInt();
    cfg.fswCKhz = pmicFswCCombo_->currentData().toUInt();

    if (!confirmWrite(
            QStringLiteral("Confirm DDR5 PMIC Write"),
            QStringLiteral("Apply PMIC settings to %1 (SWA=%2 mV, SWB=%3 mV, SWC=%4 mV, V18=%5 mV, V10=%6 mV)?")
                .arg(fmtHexByte(addr))
                .arg(cfg.swaMv).arg(cfg.swbMv).arg(cfg.swcMv)
                .arg(cfg.v18Mv).arg(cfg.v10Mv))) {
        setStatus(QStringLiteral("PMIC write to %1 cancelled by user.").arg(fmtHexByte(addr)),
                  false, -ECANCELED);
        return false;
    }

    // D10-R10-07: gate Anpec High-V toggle strictly on unlocked Anpec PMIC and support toggling OFF -> 5 mV.
    if (cfg.vendor == core::PmicVendor::Anpec && !cfg.secureMode) {
        const bool wantHighV = pmicAnpecHighVCheck_->isChecked();
        const bool wasHighV = (cfg.swaStepMv == 10u || cfg.swbStepMv == 10u);
        if (wantHighV != wasHighV) {
            rc = core::switchPmicAnpecResolution(
                *smb, addr, wantHighV, core::S06ExecutionPolicy::SafeHardwareWrite);
            if (rc != 0) {
                setStatus(QStringLiteral("PMIC Anpec resolution switch failed: %1").arg(errnoHint(rc)), true, rc);
                return false;
            }
            cfg.swaStepMv = wantHighV ? 10u : 5u;
            cfg.swbStepMv = wantHighV ? 10u : 5u;
        }
    }

    rc = core::writePmicSettings(*smb, addr, cfg, core::S06ExecutionPolicy::SafeHardwareWrite);
    if (rc != 0) {
        setStatus(QStringLiteral("PMIC write @ %1 failed: %2").arg(fmtHexByte(addr), errnoHint(rc)),
                  true, rc);
        return false;
    }
    lastPmicSettings_ = cfg;
    setStatus(QStringLiteral("PMIC @ %1 updated (SWA=%2 mV, SWB=%3 mV, SWC=%4 mV).")
                  .arg(fmtHexByte(addr)).arg(cfg.swaMv).arg(cfg.swbMv).arg(cfg.swcMv),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::syncAllPmicRail(bool isSwb) {
    core::R8SmbusI2cTransport *smb = activeSmbusTransport();
    if (!smb) {
        setStatus(QStringLiteral("PMIC Sync All unavailable: no SMBus/I2C transport bound."), true, -ENODEV);
        return false;
    }
    std::vector<std::uint8_t> addrs;
    for (unsigned a = 0x90u; a <= 0x9Eu; a += 2u) {
        if (smb->probeAddress(static_cast<std::uint8_t>(a)) == core::R8BusProbeStatus::Hit) {
            addrs.push_back(static_cast<std::uint8_t>(a));
        }
    }
    if (addrs.empty()) {
        if (isComboAutoAddr(pmicAddrCombo_)) {
            setStatus(QStringLiteral("PMIC Sync All aborted: no PMIC devices responded on 0x90..0x9E."), true, -ENXIO);
            return false;
        }
        addrs.push_back(comboAddrByte(pmicAddrCombo_, 0x90u));
    }

    const unsigned targetMv = static_cast<unsigned>(isSwb ? pmicSwbSpin_->value() : pmicSwaSpin_->value());
    const bool renHack = pmicRenHackCheck_->isChecked();
    if (!confirmWrite(
            QStringLiteral("Confirm Sync All PMIC Rail"),
            QStringLiteral("Sync %1 to %2 mV across %3 PMIC address(es)?")
                .arg(isSwb ? QStringLiteral("SWB") : QStringLiteral("SWA"))
                .arg(targetMv)
                .arg(static_cast<qulonglong>(addrs.size())))) {
        setStatus(QStringLiteral("PMIC Sync All cancelled by user."), false, -ECANCELED);
        return false;
    }

    const int rc = core::syncAllPmicRailVoltage(
        *smb, addrs, isSwb, targetMv, renHack, core::S06ExecutionPolicy::SafeHardwareWrite);
    if (rc != 0) {
        setStatus(QStringLiteral("PMIC Sync All failed: %1").arg(errnoHint(rc)), true, rc);
        return false;
    }
    setStatus(QStringLiteral("Synced %1 = %2 mV across %3 PMIC(s).")
                  .arg(isSwb ? QStringLiteral("SWB") : QStringLiteral("SWA"))
                  .arg(targetMv)
                  .arg(static_cast<qulonglong>(addrs.size())),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::executePmicMaxoutLive() {
    if (!pmicMaxoutConfirmCheck_->isChecked()) {
        setStatus(QStringLiteral("PMIC Maxout blocked: check 'Allow Maxout Protections' first (-EPERM)."),
                  true, -EPERM);
        return false;
    }
    if (isComboAutoAddr(pmicAddrCombo_)) {
        setStatus(QStringLiteral("PMIC Maxout requires an explicit target address (click Discover PMICs or select 0x90..0x9E)."),
                  true, -EINVAL);
        return false;
    }
    core::R8SmbusI2cTransport *smb = activeSmbusTransport();
    if (!smb) {
        setStatus(QStringLiteral("PMIC Maxout unavailable: no SMBus/I2C transport bound."), true, -ENODEV);
        return false;
    }
    const std::uint8_t addr = comboAddrByte(pmicAddrCombo_, 0x90u);
    if (!confirmWrite(
            QStringLiteral("Confirm PMIC Maxout All Limits"),
            QStringLiteral("Write 10 protection-override registers on PMIC %1?\nThis relaxes current/voltage protection limits.")
                .arg(fmtHexByte(addr)))) {
        setStatus(QStringLiteral("PMIC Maxout @ %1 cancelled by user.").arg(fmtHexByte(addr)),
                  false, -ECANCELED);
        return false;
    }

    const int rc = core::executePmicMaxoutAllLimits(
        *smb, addr, true, core::S06ExecutionPolicy::SafeHardwareWrite);
    if (rc != 0) {
        setStatus(QStringLiteral("PMIC Maxout @ %1 failed: %2").arg(fmtHexByte(addr), errnoHint(rc)),
                  true, rc);
        return false;
    }
    setStatus(QStringLiteral("PMIC Maxout (10 registers) applied @ %1.").arg(fmtHexByte(addr)), false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::applyEcPmic2Live() {
    const bool allowReset = allowColdResetCheck_->isChecked();
    const bool reqReset = requestColdResetCheck_->isChecked();
    if (reqReset && !allowReset) {
        requestColdResetCheck_->setChecked(false);
        setStatus(QStringLiteral("EC_PMIC2 cold reset blocked (-EPERM): 'Allow Cold Reset (0xCF9)' must be explicitly checked."),
                  true, -EPERM);
        return false;
    }

    if (!ctx_.transports.ec || !ctx_.transports.lowLevel) {
        setStatus(QStringLiteral("EC_PMIC2 apply unavailable: requires live EC and LowLevel transports."),
                  true, -ENODEV);
        return false;
    }

    std::uint8_t enableMask = 0u;
    if (!parseHexByte(ecEnableMaskEdit_->text(), enableMask)) {
        setStatus(QStringLiteral("Invalid EC_PMIC2 Enable Mask hex byte: %1").arg(ecEnableMaskEdit_->text()),
                  true, -EINVAL);
        return false;
    }

    core::EcPmic2ApplyRequest req;
    req.slot = static_cast<std::uint8_t>(ecSlotSpin_->value());
    req.highVMode = ecHighVCheck_->isChecked();
    req.renHack = ecRenHackCheck_->isChecked();
    req.renHackVdroop = ecRenVdroopCheck_->isChecked();
    req.enableMask = enableMask;
    req.swaMv = static_cast<unsigned>(pmicSwaSpin_->value());
    req.swbMv = static_cast<unsigned>(pmicSwbSpin_->value());
    req.swcMv = static_cast<unsigned>(pmicSwcSpin_->value());
    req.v18Mv = pmicV18Combo_->currentData().toUInt();
    req.v10Mv = pmicV10Combo_->currentData().toUInt();
    req.fswAKhz = pmicFswACombo_->currentData().toUInt();
    req.fswBKhz = pmicFswBCombo_->currentData().toUInt();
    req.fswCKhz = pmicFswCCombo_->currentData().toUInt();
    req.ocpA = ecOcpSpin_->value();
    req.triggerPwrgd = ecPwrgdCheck_->isChecked();
    req.triggerPlRst = ecPlRstCheck_->isChecked();

    const QString summary = QStringLiteral("Write EC_PMIC2 Bank 1 slot %1 (SWA=%2 mV, SWB=%3 mV, SWC=%4 mV, OCP=%5 A, mask=%6).")
                                .arg(static_cast<unsigned>(req.slot))
                                .arg(req.swaMv).arg(req.swbMv).arg(req.swcMv)
                                .arg(QString::number(req.ocpA, 'f', 3), fmtHexByte(req.enableMask));

    if (reqReset) {
        const bool doubleOk = confirmColdResetDouble(summary);
        requestColdResetCheck_->setChecked(false);
        if (!doubleOk) {
            setStatus(QStringLiteral("EC_PMIC2 write + 0xCF9 cold reset cancelled (double confirmation not completed)."),
                      false, -ECANCELED);
            return false;
        }
        req.requestHardResetCf9 = true;
        req.allowHardReset = true;
        req.hardResetConfirmed = true;
    } else {
        if (!confirmWrite(QStringLiteral("Confirm EC_PMIC2 Bank 1 Write"), summary)) {
            setStatus(QStringLiteral("EC_PMIC2 write cancelled by user."), false, -ECANCELED);
            return false;
        }
        req.requestHardResetCf9 = false;
        req.allowHardReset = false;
        req.hardResetConfirmed = false;
    }

    core::EcPmic2ApplyReport rep;
    const int rc = core::applyEcPmic2(*ctx_.transports.ec, *ctx_.transports.lowLevel,
                                      req, core::S06ExecutionPolicy::SafeHardwareWrite, &rep);
    if (rc != 0) {
        setStatus(QStringLiteral("EC_PMIC2 apply failed: %1").arg(errnoHint(rc)), true, rc);
        return false;
    }

    setStatus(rep.hardResetExecuted
                  ? QStringLiteral("EC_PMIC2 Bank 1 applied and 0xCF9 cold reset (0x0E) issued.")
                  : QStringLiteral("EC_PMIC2 Bank 1 applied (no cold reset issued)."),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::clearEcPmic2VbootLive() {
    if (!ctx_.transports.ec) {
        setStatus(QStringLiteral("EC_PMIC2 Clear Vboot unavailable: no EC transport bound."), true, -ENODEV);
        return false;
    }
    if (!confirmWrite(QStringLiteral("Confirm Clear EC_PMIC2 Vboot Done"),
                      QStringLiteral("Clear EC[1, 0x70] bit 7 (Vboot Done)?"))) {
        setStatus(QStringLiteral("Clear Vboot Done cancelled by user."), false, -ECANCELED);
        return false;
    }
    const int rc = core::clearEcPmic2VbootDone(*ctx_.transports.ec);
    if (rc != 0) {
        setStatus(QStringLiteral("Clear Vboot Done failed: %1").arg(errnoHint(rc)), true, rc);
        return false;
    }
    setStatus(QStringLiteral("EC_PMIC2 Vboot Done bit cleared."), false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::detectEcPmic2RenHackLive() {
    if (!ctx_.transports.ec) {
        setStatus(QStringLiteral("EC_PMIC2 Detect Ren Hack unavailable: no EC transport bound."), true, -ENODEV);
        return false;
    }
    bool active = false;
    const int rc = core::detectEcPmic2RenHack(*ctx_.transports.ec, 8u, active);
    if (rc != 0) {
        setStatus(QStringLiteral("Detect Ren Hack failed: %1").arg(errnoHint(rc)), true, rc);
        return false;
    }
    pmicRenHackCheck_->setChecked(active);
    setStatus(QStringLiteral("EC_PMIC2 Renesas High-V Hack detected: %1.")
                  .arg(active ? QStringLiteral("ACTIVE") : QStringLiteral("INACTIVE")),
              false, 0);
    return true;
}

// ============================================================================
// 3. PMIC Raw (`pmic-raw`)
// ============================================================================

bool R9D10Ddr5MemPanel::readPmicRawLive() {
    core::R8SmbusI2cTransport *smb = activeSmbusTransport();
    if (!smb) {
        setStatus(QStringLiteral("PMIC raw read unavailable: no SMBus/I2C transport bound."), true, -ENODEV);
        return false;
    }
    const bool autoAddr = isComboAutoAddr(pmicRawAddrCombo_);
    std::uint8_t addr = comboAddrByte(pmicRawAddrCombo_, 0x90u);
    std::vector<std::uint8_t> detectedAddrs;
    if (autoAddr) {
        detectedAddrs = probeEvenAddressRange(*smb, 0x90u, 0x9Eu);
        if (detectedAddrs.empty()) {
            const QString msg = isIntelSprEmrGnrServerHostGui(ctx_.transports)
                ? (QStringLiteral("No DDR5 PMIC devices responded on 0x90..0x9E. ") +
                   QString::fromLatin1(kSprServerI3cLockedDiagnostic))
                : QStringLiteral("No DDR5 PMIC devices responded on 0x90..0x9E.");
            setStatus(msg, true, -ENXIO);
            return false;
        }
        addr = detectedAddrs.front();
    }
    const std::size_t count = static_cast<std::size_t>(pmicRawCountSpin_->value());
    const int rc = pmicRawCtrl_.refreshRegisters(*smb, addr, count);
    if (rc != 0) {
        setStatus(QStringLiteral("PMIC raw read @ %1 failed: %2").arg(fmtHexByte(addr), errnoHint(rc)),
                  true, rc);
        return false;
    }
    populatePmicRawTable(pmicRawCtrl_.cachedRegisters());
    const QString detectedSuffix =
        detectedAddrs.empty()
            ? QString()
            : QStringLiteral(" [detected: %1]").arg(joinHexAddrs(detectedAddrs));
    setStatus(QStringLiteral("Read %1 raw PMIC registers @ %2%3.")
                  .arg(static_cast<qulonglong>(pmicRawCtrl_.cachedRegisters().size()))
                  .arg(fmtHexByte(addr), detectedSuffix),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::writePmicRawLive() {
    if (isComboAutoAddr(pmicRawAddrCombo_)) {
        setStatus(QStringLiteral("PMIC raw write requires an explicit target address (click Discover PMICs or select 0x90..0x9E)."),
                  true, -EINVAL);
        return false;
    }
    core::R8SmbusI2cTransport *smb = activeSmbusTransport();
    if (!smb) {
        setStatus(QStringLiteral("PMIC raw write unavailable: no SMBus/I2C transport bound."), true, -ENODEV);
        return false;
    }
    std::uint8_t reg = 0u;
    std::uint8_t val = 0u;
    if (!parseHexByte(pmicRawRegEdit_->text(), reg) || !parseHexByte(pmicRawValEdit_->text(), val)) {
        setStatus(QStringLiteral("Invalid PMIC raw register or value hex byte."), true, -EINVAL);
        return false;
    }
    const std::uint8_t addr = comboAddrByte(pmicRawAddrCombo_, 0x90u);
    if (!confirmWrite(
            QStringLiteral("Confirm Raw PMIC Register Write"),
            QStringLiteral("Write PMIC %1 register %2 = %3?")
                .arg(fmtHexByte(addr), fmtHexByte(reg), fmtHexByte(val)))) {
        setStatus(QStringLiteral("PMIC raw write cancelled by user."), false, -ECANCELED);
        return false;
    }
    const int rc = pmicRawCtrl_.writeRawRegister(*smb, addr, reg, val);
    if (rc != 0) {
        setStatus(QStringLiteral("PMIC raw write failed: %1").arg(errnoHint(rc)), true, rc);
        return false;
    }
    if (!pmicRawCtrl_.cachedRegisters().empty()) {
        populatePmicRawTable(pmicRawCtrl_.cachedRegisters());
    }
    setStatus(QStringLiteral("Wrote PMIC %1[%2] = %3.")
                  .arg(fmtHexByte(addr), fmtHexByte(reg), fmtHexByte(val)),
              false, 0);
    return true;
}

// ============================================================================
// 4. DDR5 CKD (`ckd-read`, `ckd-write`)
// ============================================================================

bool R9D10Ddr5MemPanel::discoverCkdLive() {
    core::R8SmbusI2cTransport *smb = activeSmbusTransport();
    if (!smb) {
        setStatus(QStringLiteral("CKD discovery unavailable: no SMBus/I2C transport bound."), true, -ENODEV);
        return false;
    }
    const std::vector<std::uint8_t> spdAddrs = {
        0xA0u, 0xA2u, 0xA4u, 0xA6u, 0xA8u, 0xAAu, 0xACu, 0xAEu
    };
    const std::vector<std::uint8_t> found = core::discoverDdr5CkdAddresses(*smb, spdAddrs);
    if (found.empty()) {
        const QString msg = isIntelSprEmrGnrServerHostGui(ctx_.transports)
            ? (QStringLiteral("No DDR5 CKD devices responded on 0xB0..0xBE. ") +
               QString::fromLatin1(kSprServerI3cLockedDiagnostic))
            : QStringLiteral("No DDR5 CKD devices responded on 0xB0..0xBE.");
        setStatus(msg, false, 0);
        return true;
    }
    ckdAddrCombo_->clear();
    QStringList names;
    for (std::size_t i = 0; i < found.size(); ++i) {
        const QString h = fmtHexByte(found[i]);
        ckdAddrCombo_->addItem(h, QVariant(static_cast<unsigned>(found[i])));
        names.push_back(h);
    }
    setStatus(QStringLiteral("Discovered %1 CKD device(s): %2.")
                  .arg(static_cast<qulonglong>(found.size()))
                  .arg(names.join(QStringLiteral(", "))),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::readCkdLive() {
    core::R8SmbusI2cTransport *smb = activeSmbusTransport();
    if (!smb) {
        setStatus(QStringLiteral("CKD read unavailable: no SMBus/I2C transport bound."), true, -ENODEV);
        return false;
    }
    const std::uint8_t addr = comboAddrByte(ckdAddrCombo_, 0xB0u);
    std::array<std::uint8_t, 25> regs;
    regs.fill(0u);
    const int rc = core::readDdr5CkdRegs(*smb, addr, regs);
    if (rc != 0) {
        setStatus(QStringLiteral("CKD read @ %1 failed: %2").arg(fmtHexByte(addr), errnoHint(rc)),
                  true, rc);
        return false;
    }
    lastCkdRegs_ = regs;
    populateCkdTable(regs);
    setStatus(QStringLiteral("Read all 25 DDR5 CKD registers @ %1.").arg(fmtHexByte(addr)), false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::writeCkdLive() {
    core::R8SmbusI2cTransport *smb = activeSmbusTransport();
    if (!smb) {
        setStatus(QStringLiteral("CKD write unavailable: no SMBus/I2C transport bound."), true, -ENODEV);
        return false;
    }
    std::array<std::uint8_t, 25> regs;
    regs.fill(0u);
    for (std::size_t i = 0; i < core::kDdr5CkdRegCount; ++i) {
        const QTableWidgetItem *item = ckdTable_->item(static_cast<int>(i), 1);
        std::uint8_t parsed = 0u;
        if (!item || !parseHexByte(item->text(), parsed)) {
            setStatus(QStringLiteral("Invalid CKD hex byte at row %1 (%2).")
                          .arg(static_cast<qulonglong>(i))
                          .arg(fmtHexByte(core::kDdr5CkdRegOffsets[i])),
                      true, -EINVAL);
            return false;
        }
        regs[i] = parsed;
    }
    const std::uint8_t addr = comboAddrByte(ckdAddrCombo_, 0xB0u);
    if (!confirmWrite(
            QStringLiteral("Confirm DDR5 CKD Write"),
            QStringLiteral("Write all 25 CKD configuration registers to %1?").arg(fmtHexByte(addr)))) {
        setStatus(QStringLiteral("CKD write @ %1 cancelled by user.").arg(fmtHexByte(addr)),
                  false, -ECANCELED);
        return false;
    }
    const int rc = core::writeDdr5CkdRegs(*smb, addr, regs);
    if (rc != 0) {
        setStatus(QStringLiteral("CKD write @ %1 failed: %2").arg(fmtHexByte(addr), errnoHint(rc)),
                  true, rc);
        return false;
    }
    lastCkdRegs_ = regs;
    populateCkdTable(regs);
    setStatus(QStringLiteral("Wrote all 25 DDR5 CKD registers @ %1.").arg(fmtHexByte(addr)), false, 0);
    return true;
}

// ============================================================================
// 5. DDR5 RCD & DFE Errors (`rcd-read`, `rcd-write`, `rcd-errors`)
// ============================================================================

bool R9D10Ddr5MemPanel::discoverRcdLive() {
    QString refusal;
    core::R8SmbusI2cTransport *smb = activeRcdSmbusTransport(refusal);
    if (!smb) {
        setStatus(refusal.isEmpty()
                      ? QStringLiteral("RCD discovery unavailable: no SMBus/I2C transport bound.")
                      : refusal,
                  true, -ENODEV);
        return false;
    }
    const std::vector<std::uint8_t> found =
        core::discoverDdr5RcdAddresses(*smb, core::S06ExecutionPolicy::SafeHardwareWrite);
    if (found.empty()) {
        const QString msg = isIntelSprEmrGnrServerHostGui(ctx_.transports)
            ? (QStringLiteral("No DDR5 RCD devices responded on 0xB0..0xBE. ") +
               QString::fromLatin1(kSprServerI3cLockedDiagnostic))
            : QStringLiteral("No DDR5 RCD devices responded on 0xB0..0xBE.");
        setStatus(msg, false, 0);
        return true;
    }
    rcdAddrCombo_->clear();
    QStringList names;
    for (std::size_t i = 0; i < found.size(); ++i) {
        const QString h = fmtHexByte(found[i]);
        rcdAddrCombo_->addItem(h, QVariant(static_cast<unsigned>(found[i])));
        names.push_back(h);
    }
    setStatus(QStringLiteral("Discovered %1 RCD device(s): %2.")
                  .arg(static_cast<qulonglong>(found.size()))
                  .arg(names.join(QStringLiteral(", "))),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::readRcdLive() {
    QString refusal;
    core::R8SmbusI2cTransport *smb = activeRcdSmbusTransport(refusal);
    if (!smb) {
        setStatus(refusal.isEmpty()
                      ? QStringLiteral("RCD snapshot read unavailable: no SMBus/I2C transport bound.")
                      : refusal,
                  true, -ENODEV);
        return false;
    }
    const std::uint8_t addr = comboAddrByte(rcdAddrCombo_, 0xB0u);
    core::Ddr5RcdSnapshot snap;
    const int rc = rcdCoord_.runWorkingThreadRead(*smb, addr, snap);
    if (rc != 0) {
        setStatus(QStringLiteral("RCD 576B read @ %1 failed: %2").arg(fmtHexByte(addr), errnoHint(rc)),
                  true, rc);
        return false;
    }
    lastRcdSnap_ = snap;
    rcdDumpView_->setPlainText(QString::fromStdString(core::formatRcdDumpText(addr, snap)));
    setStatus(QStringLiteral("Read full 576-byte JESD82-511 RCD snapshot @ %1.").arg(fmtHexByte(addr)),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::writeRcdLive() {
    QString refusal;
    core::R8SmbusI2cTransport *smb = activeRcdSmbusTransport(refusal);
    if (!smb) {
        setStatus(refusal.isEmpty()
                      ? QStringLiteral("RCD snapshot write unavailable: no SMBus/I2C transport bound.")
                      : refusal,
                  true, -ENODEV);
        return false;
    }
    const std::uint8_t addr = comboAddrByte(rcdAddrCombo_, 0xB0u);
    if (!confirmWrite(
            QStringLiteral("Confirm DDR5 RCD 576B Snapshot Write"),
            QStringLiteral("Write 576-byte JESD82-511 snapshot to RCD %1?\nRW04 Command Space is forced to 0x00 during bulk write.")
                .arg(fmtHexByte(addr)))) {
        setStatus(QStringLiteral("RCD snapshot write @ %1 cancelled by user.").arg(fmtHexByte(addr)),
                  false, -ECANCELED);
        return false;
    }
    const int rc = rcdCoord_.runWritingThreadWrite(
        *smb, addr, lastRcdSnap_, core::S06ExecutionPolicy::SafeHardwareWrite);
    if (rc != 0) {
        setStatus(QStringLiteral("RCD snapshot write @ %1 failed: %2").arg(fmtHexByte(addr), errnoHint(rc)),
                  true, rc);
        return false;
    }
    setStatus(QStringLiteral("Wrote 576-byte RCD snapshot @ %1 (RW04=0x00 guard enforced).").arg(fmtHexByte(addr)),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::readRcdDwordLive() {
    QString refusal;
    core::R8SmbusI2cTransport *smb = activeRcdSmbusTransport(refusal);
    if (!smb) {
        setStatus(refusal.isEmpty()
                      ? QStringLiteral("RCD DWORD read unavailable: no SMBus/I2C transport bound.")
                      : refusal,
                  true, -ENODEV);
        return false;
    }
    std::uint8_t reg = 0u;
    if (!parseHexByte(rcdRegEdit_->text(), reg)) {
        setStatus(QStringLiteral("Invalid RCD register hex byte: %1").arg(rcdRegEdit_->text()),
                  true, -EINVAL);
        return false;
    }
    const std::uint8_t addr = comboAddrByte(rcdAddrCombo_, 0xB0u);
    const std::uint8_t ch = static_cast<std::uint8_t>(rcdChCombo_->currentData().toUInt());
    const std::uint8_t page = static_cast<std::uint8_t>(rcdPageSpin_->value());
    std::array<std::uint8_t, 4> dw;
    dw.fill(0u);
    const int rc = core::readRcdDword(*smb, addr, ch, page, reg, dw);
    if (rc != 0) {
        setStatus(QStringLiteral("RCD DWORD read failed: %1").arg(errnoHint(rc)), true, rc);
        return false;
    }
    QStringList parts;
    for (std::size_t i = 0; i < 4u; ++i) {
        parts.push_back(QStringLiteral("%1").arg(static_cast<unsigned>(dw[i]), 2, 16, QLatin1Char('0')).toUpper());
    }
    rcdDwordEdit_->setText(parts.join(QLatin1Char(' ')));
    setStatus(QStringLiteral("RCD %1 Ch%2 PG%3[%4] = %5.")
                  .arg(fmtHexByte(addr))
                  .arg(ch == 0u ? QStringLiteral("A") : QStringLiteral("B"))
                  .arg(static_cast<unsigned>(page))
                  .arg(fmtHexByte(reg), rcdDwordEdit_->text()),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::writeRcdDwordLive() {
    QString refusal;
    core::R8SmbusI2cTransport *smb = activeRcdSmbusTransport(refusal);
    if (!smb) {
        setStatus(refusal.isEmpty()
                      ? QStringLiteral("RCD DWORD write unavailable: no SMBus/I2C transport bound.")
                      : refusal,
                  true, -ENODEV);
        return false;
    }
    std::uint8_t reg = 0u;
    if (!parseHexByte(rcdRegEdit_->text(), reg)) {
        setStatus(QStringLiteral("Invalid RCD register hex byte: %1").arg(rcdRegEdit_->text()),
                  true, -EINVAL);
        return false;
    }
    std::vector<std::uint8_t> bytes;
    QString parseErr;
    if (!parseHexByteStream(rcdDwordEdit_->text(), bytes, parseErr) || bytes.size() != 4u) {
        setStatus(QStringLiteral("RCD DWORD write requires exactly 4 hex bytes (H14 guard)."),
                  true, -EINVAL);
        return false;
    }
    const std::uint8_t addr = comboAddrByte(rcdAddrCombo_, 0xB0u);
    const std::uint8_t ch = static_cast<std::uint8_t>(rcdChCombo_->currentData().toUInt());
    const std::uint8_t page = static_cast<std::uint8_t>(rcdPageSpin_->value());
    if (!confirmWrite(
            QStringLiteral("Confirm DDR5 RCD DWORD Write"),
            QStringLiteral("Write 4 bytes (%1) to RCD %2 Ch%3 PG%4[%5]?")
                .arg(rcdDwordEdit_->text(), fmtHexByte(addr),
                     ch == 0u ? QStringLiteral("A") : QStringLiteral("B"))
                .arg(static_cast<unsigned>(page))
                .arg(fmtHexByte(reg)))) {
        setStatus(QStringLiteral("RCD DWORD write cancelled by user."), false, -ECANCELED);
        return false;
    }
    const int rc = core::writeRcdDword(
        *smb, addr, ch, page, reg, bytes.data(), bytes.size(),
        core::S06ExecutionPolicy::SafeHardwareWrite);
    if (rc != 0) {
        setStatus(QStringLiteral("RCD DWORD write failed: %1").arg(errnoHint(rc)), true, rc);
        return false;
    }
    setStatus(QStringLiteral("Wrote RCD DWORD @ %1 Ch%2 PG%3[%4].")
                  .arg(fmtHexByte(addr), ch == 0u ? QStringLiteral("A") : QStringLiteral("B"))
                  .arg(static_cast<unsigned>(page))
                  .arg(fmtHexByte(reg)),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::executeRcdCommandLive() {
    QString refusal;
    core::R8SmbusI2cTransport *smb = activeRcdSmbusTransport(refusal);
    if (!smb) {
        setStatus(refusal.isEmpty()
                      ? QStringLiteral("RCD RW04 command unavailable: no SMBus/I2C transport bound.")
                      : refusal,
                  true, -ENODEV);
        return false;
    }
    std::uint8_t cmd = 0u;
    if (!parseHexByte(rcdCmdEdit_->text(), cmd)) {
        setStatus(QStringLiteral("Invalid RCD RW04 command hex byte: %1").arg(rcdCmdEdit_->text()),
                  true, -EINVAL);
        return false;
    }
    const std::uint8_t addr = comboAddrByte(rcdAddrCombo_, 0xB0u);
    if (!confirmWrite(
            QStringLiteral("Confirm DDR5 RCD RW04 Command"),
            QStringLiteral("Execute RCD Command Space RW04 = %1 on device %2?")
                .arg(fmtHexByte(cmd), fmtHexByte(addr)))) {
        setStatus(QStringLiteral("RCD RW04 command cancelled by user."), false, -ECANCELED);
        return false;
    }
    const int rc = core::executeRcdCommand(*smb, addr, cmd);
    if (rc != 0) {
        setStatus(QStringLiteral("RCD RW04 command failed: %1").arg(errnoHint(rc)), true, rc);
        return false;
    }
    setStatus(QStringLiteral("Executed RCD RW04 command %1 on %2.").arg(fmtHexByte(cmd), fmtHexByte(addr)),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::pollRcdErrorsLive() {
    QString refusal;
    core::R8SmbusI2cTransport *smb = activeRcdSmbusTransport(refusal);
    if (!smb) {
        setStatus(refusal.isEmpty()
                      ? QStringLiteral("RCD DFE error poll unavailable: no SMBus/I2C transport bound.")
                      : refusal,
                  true, -ENODEV);
        return false;
    }
    const std::uint8_t addr = comboAddrByte(rcdAddrCombo_, 0xB0u);
    const int rc = rcdCoord_.runErrorThreadPoll(*smb, addr);
    if (rc != 0) {
        setStatus(QStringLiteral("RCD DFE error poll @ %1 failed: %2").arg(fmtHexByte(addr), errnoHint(rc)),
                  true, rc);
        return false;
    }
    populateRcdErrorsTable(rcdCoord_.lastChAErrors(), rcdCoord_.lastChBErrors());
    setStatus(QStringLiteral("Polled RCD DFE error counters (ChA/ChB 8 pins) @ %1.").arg(fmtHexByte(addr)),
              false, 0);
    return true;
}

// ============================================================================
// 6. DIMM Flex (`dimm-flex`)
// ============================================================================

bool R9D10Ddr5MemPanel::readDimmFlexLive() {
    if (!ctx_.transports.ec) {
        setStatus(QStringLiteral("DIMM Flex read unavailable: no EC transport bound."), true, -ENODEV);
        return false;
    }
    QString guardDetail;
    const int guardRc = guardDimmFlexLiveHostGui(ctx_.transports, false, guardDetail);
    if (guardRc != 0) {
        setStatus(guardDetail, true, guardRc);
        return false;
    }
    const int genIdx = flexGenCombo_->currentData().toInt();
    const core::DimmFlexGen gen = (genIdx == 0) ? core::DimmFlexGen::AdlFlex1
                                                : (genIdx == 1) ? core::DimmFlexGen::ArlFlex2
                                                                : core::DimmFlexGen::NvlFlex3;
    const std::string board = flexBoardEdit_->text().toStdString();
    core::DimmFlexStatus st;
    const int rc = core::readDimmFlexStatus(*ctx_.transports.ec, gen, board, st);
    if (rc != 0) {
        setStatus(QStringLiteral("DIMM Flex status read failed: %1").arg(errnoHint(rc)), true, rc);
        return false;
    }
    lastFlexStatus_ = st;
    flexEnableCheck_->setChecked(st.enabled);
    flexL1Spin_->setValue(static_cast<int>(st.thresholdL1C));
    flexL2Spin_->setValue(static_cast<int>(st.thresholdL2C));
    const std::uint8_t tempReg = core::dimmFlexTempEcReg(gen, board);
    populateFlexTableFromStatus(st, tempReg);
    setStatus(QStringLiteral("DIMM Flex read OK (Temp=%1 C, Level=%2, L1=%3 C, L2=%4 C).")
                  .arg(static_cast<unsigned>(st.temperatureC))
                  .arg(static_cast<unsigned>(st.activeLevel))
                  .arg(static_cast<unsigned>(st.thresholdL1C))
                  .arg(static_cast<unsigned>(st.thresholdL2C)),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::applyDimmFlexLive() {
    if (!ctx_.transports.ec) {
        setStatus(QStringLiteral("DIMM Flex apply unavailable: no EC transport bound."), true, -ENODEV);
        return false;
    }
    const bool enable = flexEnableCheck_->isChecked();
    const std::uint8_t l1 = static_cast<std::uint8_t>(flexL1Spin_->value());
    const std::uint8_t l2 = static_cast<std::uint8_t>(flexL2Spin_->value());
    if (!confirmWrite(
            QStringLiteral("Confirm DIMM Flex EC Write"),
            QStringLiteral("Apply DIMM Flex enable=%1, L1=%2 C, L2=%3 C to EC Bank 1 (0xC1/0xC6/0xC7)?")
                .arg(enable ? QStringLiteral("true") : QStringLiteral("false"))
                .arg(static_cast<unsigned>(l1))
                .arg(static_cast<unsigned>(l2)))) {
        setStatus(QStringLiteral("DIMM Flex write cancelled by user."), false, -ECANCELED);
        return false;
    }
    QString guardDetail;
    const int guardRc = guardDimmFlexLiveHostGui(ctx_.transports, true, guardDetail);
    if (guardRc != 0) {
        setStatus(guardDetail, true, guardRc);
        return false;
    }
    int rc = core::setDimmFlexEnable(*ctx_.transports.ec, enable);
    if (rc == 0) {
        rc = core::setDimmFlexThresholds(*ctx_.transports.ec, l1, l2);
    }
    if (rc != 0) {
        setStatus(QStringLiteral("DIMM Flex write failed: %1").arg(errnoHint(rc)), true, rc);
        return false;
    }
    setStatus(QStringLiteral("Applied DIMM Flex enable=%1, L1=%2 C, L2=%3 C.")
                  .arg(enable ? QStringLiteral("1") : QStringLiteral("0"))
                  .arg(static_cast<unsigned>(l1))
                  .arg(static_cast<unsigned>(l2)),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::decodeDimmFlexCsvText(const QString &csv) {
    std::vector<std::uint32_t> timings;
    const int rc = core::decodeDimmFlexProfileCsv(csv.toStdString(), timings);
    if (rc != 0) {
        setStatus(QStringLiteral("Invalid DIMM Flex CSV profile: %1").arg(errnoHint(rc)), true, rc);
        return false;
    }
    flexTable_->setRowCount(0);
    for (std::size_t i = 0; i < timings.size(); ++i) {
        appendKvRow(flexTable_,
                    QStringLiteral("Timing[%1]").arg(static_cast<qulonglong>(i)),
                    QString::number(timings[i]),
                    QStringLiteral("CSV .sav entry"));
    }
    setStatus(QStringLiteral("Decoded %1 DIMM Flex CSV timing entries.")
                  .arg(static_cast<qulonglong>(timings.size())),
              false, 0);
    return true;
}

QString R9D10Ddr5MemPanel::encodeDimmFlexCsvFromTable() const {
    std::vector<std::uint32_t> vals;
    for (int r = 0; r < flexTable_->rowCount(); ++r) {
        const QTableWidgetItem *key = flexTable_->item(r, 0);
        const QTableWidgetItem *val = flexTable_->item(r, 1);
        if (!key || !val || !key->text().startsWith(QStringLiteral("Timing["))) continue;
        bool ok = false;
        const qulonglong v = val->text().toULongLong(&ok, 10);
        if (ok && v <= 0xFFFFFFFFULL) {
            vals.push_back(static_cast<std::uint32_t>(v));
        }
    }
    return QString::fromStdString(core::encodeDimmFlexProfileCsv(vals));
}

// ============================================================================
// 7. Memory Timings (`memtime`)
// ============================================================================

bool R9D10Ddr5MemPanel::resolveMchbarLive() {
    if (!ctx_.transports.lowLevel) {
        setStatus(QStringLiteral("MCHBAR resolve unavailable: no LowLevel bus bound."), true, -ENODEV);
        return false;
    }
    const int sel = memtimeGenCombo_->currentData().toInt();
    std::uint32_t pciId = 0u;
    if (sel == 4 || !isIntelHostPlatform(ctx_.transports, &pciId)) {
        setStatus(QStringLiteral("Intel MCHBAR timing read refused on non-Intel host; use Auto or AMD UMC."),
                  true, -ENODEV);
        return false;
    }
    if (sel == 5 || isIntelSprEmrHostGui(ctx_.transports) || isIntelServerHedtPciGui(pciId)) {
        setStatus(QStringLiteral("Client MCHBAR resolve refused on Xeon SPR-WS/EMR; use Auto or SPR-WS/EMR IMC Topology (-ENODEV)."),
                  true, -ENODEV);
        return false;
    }
    const bool isNvl = (sel == 0 || sel == 3);
    std::uint64_t bar = 0u;
    const int rc = core::resolveIntelMchbar(*ctx_.transports.lowLevel, isNvl, bar);
    if (rc != 0) {
        setStatus(QStringLiteral("resolveIntelMchbar failed: %1").arg(errnoHint(rc)), true, rc);
        return false;
    }
    memtimeBarEdit_->setText(fmtHexU64(bar));
    appendKvRow(memtimeTable_, QStringLiteral("Resolved MCHBAR"), fmtHexU64(bar),
                isNvl ? QStringLiteral("PCI 0:0:0 0x48+0x4C (64-bit NVL)")
                      : QStringLiteral("PCI 0:0:0 0x48 (32-bit)"));
    setStatus(QStringLiteral("Resolved MCHBAR = %1.").arg(fmtHexU64(bar)), false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::readSprImcTopologyLive() {
    if (!ctx_.transports.lowLevel) {
        setStatus(QStringLiteral("SPR IMC topology read unavailable: no LowLevel bus bound."), true, -ENODEV);
        return false;
    }
    std::uint32_t pciId = 0u;
    if (!isIntelHostPlatform(ctx_.transports, &pciId)) {
        setStatus(QStringLiteral("SPR-WS/EMR IMC topology read refused on non-Intel host (-ENODEV)."),
                  true, -ENODEV);
        return false;
    }
    if (hasLiveCpuidLeaf1Gui(ctx_.transports) && !isIntelSprEmrHostGui(ctx_.transports)) {
        setStatus(QStringLiteral("SPR-WS/EMR IMC topology read refused on non-SPR/EMR Intel generation (-ENODEV)."),
                  true, -ENODEV);
        return false;
    }
    core::SprImcTopology topo;
    const int rc = core::readSprImcTopology(*ctx_.transports.lowLevel, topo);
    if (rc != 0) {
        setStatus(QStringLiteral("SPR IMC topology read failed: %1").arg(errnoHint(rc)), true, rc);
        return false;
    }
    lastSprImcTopology_ = topo;
    populateSprImcTopologyTable(memtimeTable_, topo);
    QStringList rankParts;
    for (std::size_t i = 0; i < topo.populatedDimms.size(); ++i) {
        const core::SprImcDimmSlot &d = topo.populatedDimms[i];
        rankParts.push_back(QStringLiteral("MC%1:%2R")
                                .arg(static_cast<unsigned>(d.mc))
                                .arg(static_cast<unsigned>(d.ranks)));
    }
    setStatus(QStringLiteral("SPR-WS/EMR IMC topology OK (MMIO=%1, %2 populated DIMM(s)%3, ECC=%4; timings unsupported).")
                  .arg(fmtHexU64(topo.mmioBase))
                  .arg(static_cast<qulonglong>(topo.populatedDimms.size()))
                  .arg(rankParts.isEmpty() ? QString() : QStringLiteral(" [") + rankParts.join(QStringLiteral(", ")) + QStringLiteral("]"))
                  .arg(topo.eccEnabled ? QStringLiteral("Enabled") : QStringLiteral("Disabled")),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::readAmdUmcLive() {
    if (!ctx_.transports.lowLevel) {
        setStatus(QStringLiteral("AMD UMC timing read unavailable: no LowLevel bus bound."), true, -ENODEV);
        return false;
    }
    core::AmdUmcMemtimeOptions opts;
    const int bankSel = umcBankCombo_ ? umcBankCombo_->currentData().toInt() : -1;
    if (bankSel >= 0 && bankSel <= 22) {
        opts.explicitBank = true;
        opts.bank = static_cast<unsigned>(bankSel);
    }
    const int slotSel = umcRefreshSlotCombo_ ? umcRefreshSlotCombo_->currentData().toInt() : -1;
    if (slotSel >= 0 && slotSel <= 15) {
        opts.explicitRefreshSlot = true;
        opts.refreshSlot = static_cast<unsigned>(slotSel);
    }
    const core::AmdUmcMemtimeSnapshot umc = core::readAmdUmcMemtime(*ctx_.transports.lowLevel, opts);
    if (umc.error != 0) {
        const QString msg = (umc.error == -ENODEV)
                                ? QStringLiteral("AMD UMC timing read refused on non-AMD host (-ENODEV).")
                                : (umc.error == -ENODATA)
                                      ? QStringLiteral("No active AMD UMC memory channels detected (-ENODATA).")
                                      : QStringLiteral("AMD UMC timing read failed: %1").arg(errnoHint(umc.error));
        setStatus(msg, true, umc.error);
        return false;
    }
    populateAmdUmcMemtimeTable(memtimeTable_, umc);
    setStatus(QStringLiteral("AMD UMC timings read OK (bank %1, slot %2, %3 MT/s, CL%4-%5-%6-%7, %8 active bank(s)).")
                  .arg(umc.primaryBank).arg(umc.refreshSlot)
                  .arg(umc.mtS).arg(umc.tcl).arg(umc.trcdrd).arg(umc.trp).arg(umc.tras)
                  .arg(static_cast<qulonglong>(umc.banks.size())),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::readMemFreqAndOdtLive() {
    if (!ctx_.transports.lowLevel) {
        setStatus(QStringLiteral("Memory frequency read unavailable: no LowLevel bus bound."), true, -ENODEV);
        return false;
    }
    const int sel = memtimeGenCombo_->currentData().toInt();
    const bool useAmdUmc = (sel == 4) || (sel == 3 && isAmdHostPlatform(ctx_.transports));
    if (useAmdUmc) {
        return readAmdUmcLive();
    }
    if (sel == 5) {
        return readSprImcTopologyLive();
    }
    std::uint32_t pciId = 0u;
    if (!isIntelHostPlatform(ctx_.transports, &pciId)) {
        setStatus(QStringLiteral("Intel MCHBAR timing read refused on non-Intel host; use Auto or AMD UMC."),
                  true, -ENODEV);
        return false;
    }
    const bool hasLeaf1 = hasLiveCpuidLeaf1Gui(ctx_.transports);
    const bool isSprEmr = isIntelSprEmrHostGui(ctx_.transports);
    const bool isServerHedt = isIntelServerHedtPciGui(pciId);
    if (sel == 3 && (isSprEmr || (isServerHedt && !hasLeaf1))) {
        return readSprImcTopologyLive();
    }
    if ((sel == 0 || sel == 1) && (isSprEmr || isServerHedt)) {
        setStatus(QStringLiteral("Client MCHBAR timing read refused on Xeon SPR-WS/EMR; use Auto or SPR-WS/EMR IMC Topology (-ENODEV)."),
                  true, -ENODEV);
        return false;
    }
    if (sel == 2 && isSprEmr) {
        setStatus(QStringLiteral("GNR-SP timing read refused on Xeon SPR-WS/EMR; use Auto or SPR-WS/EMR IMC Topology (-ENODEV)."),
                  true, -ENODEV);
        return false;
    }
    std::uint64_t mchbar = 0u;
    if (!parseHexStrictU64(memtimeBarEdit_->text(), 0xFFFFFFFFFFFFFFFFULL, mchbar) || mchbar == 0u) {
        setStatus(QStringLiteral("Invalid non-zero MCHBAR hex address."), true, -EINVAL);
        return false;
    }
    const bool isNvl = (sel == 0 || sel == 3);
    std::uint32_t freqWord = 0u;
    int rc = core::readIntelMemoryFreqReg(*ctx_.transports.lowLevel, mchbar, freqWord);
    std::uint64_t e088 = 0u;
    if (rc == 0) {
        rc = core::r8MmioRead(*ctx_.transports.lowLevel, mchbar, 0xE088u, 4, e088);
    }
    if (rc != 0) {
        setStatus(QStringLiteral("Memory freq/ODT MMIO read failed: %1").arg(errnoHint(rc)), true, rc);
        return false;
    }
    const std::uint32_t e088Lo = static_cast<std::uint32_t>(e088 & 0xFFFFFFFFULL);
    const bool odtEn = core::decodeOdtMatrixEnabled(e088Lo, isNvl);
    const bool gdmEn = core::decodeNvlGeardownEnabled(e088Lo);

    memtimeTable_->setRowCount(0);
    appendKvRow(memtimeTable_, QStringLiteral("MCHBAR+0x13D98 Freq Reg"), fmtHexU32(freqWord),
                QString::number(freqWord));
    appendKvRow(memtimeTable_, QStringLiteral("MCHBAR+0xE088"), fmtHexU32(e088Lo),
                isNvl ? QStringLiteral("NVL bit8 ODT / bit0 GDM") : QStringLiteral("ARL bit24 ODT"));
    appendKvRow(memtimeTable_, QStringLiteral("ODT Matrix"),
                odtEn ? QStringLiteral("Enabled") : QStringLiteral("Disabled"),
                isNvl ? QStringLiteral("NVL") : QStringLiteral("ARL"));
    appendKvRow(memtimeTable_, QStringLiteral("NVL Geardown Mode"),
                gdmEn ? QStringLiteral("Enabled") : QStringLiteral("Disabled"),
                QStringLiteral("bit 0"));
    setStatus(QStringLiteral("Read freq=%1, ODT Matrix=%2.")
                  .arg(fmtHexU32(freqWord), odtEn ? QStringLiteral("Enabled") : QStringLiteral("Disabled")),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::readSagvPointLive() {
    if (!ctx_.transports.lowLevel) {
        setStatus(QStringLiteral("SAGV read unavailable: no LowLevel bus bound."), true, -ENODEV);
        return false;
    }
    const int sel = memtimeGenCombo_->currentData().toInt();
    std::uint32_t pciId = 0u;
    if (sel == 4 || !isIntelHostPlatform(ctx_.transports, &pciId)) {
        setStatus(QStringLiteral("Intel MCHBAR timing read refused on non-Intel host; use Auto or AMD UMC."),
                  true, -ENODEV);
        return false;
    }
    if (sel == 5 || isIntelSprEmrHostGui(ctx_.transports) || isIntelServerHedtPciGui(pciId)) {
        setStatus(QStringLiteral("Client SAGV read refused on Xeon SPR-WS/EMR (-ENODEV)."),
                  true, -ENODEV);
        return false;
    }
    std::uint64_t mchbar = 0u;
    if (!parseHexStrictU64(memtimeBarEdit_->text(), 0xFFFFFFFFFFFFFFFFULL, mchbar) || mchbar == 0u) {
        setStatus(QStringLiteral("Invalid non-zero MCHBAR hex address."), true, -EINVAL);
        return false;
    }
    core::NvlSagvConfig cfg;
    cfg.mchbar = mchbar;
    std::uint8_t pt = 0u;
    const int rc = core::readDynamicFreqSagv(
        *ctx_.transports.lowLevel, cfg, core::S06ExecutionPolicy::SafeHardwareWrite, pt);
    if (rc != 0) {
        setStatus(QStringLiteral("SAGV point read failed: %1").arg(errnoHint(rc)), true, rc);
        return false;
    }
    if (pt <= 3u) sagvPointSpin_->setValue(static_cast<int>(pt));
    appendKvRow(memtimeTable_, QStringLiteral("Active SAGV Point"),
                QString::number(static_cast<unsigned>(pt)),
                QStringLiteral("MCHBAR+0x5DA4 cmd 0x22 (H01 safe)"));
    setStatus(QStringLiteral("Active SAGV point = %1.").arg(static_cast<unsigned>(pt)), false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::writeSagvPointLive() {
    const int sel = memtimeGenCombo_->currentData().toInt();
    if (sel == 2) {
        setStatus(QStringLiteral("GNR-SP memory timings are read-only in S06 (-EOPNOTSUPP)."),
                  true, -EOPNOTSUPP);
        return false;
    }
    if (sel == 4) {
        setStatus(QStringLiteral("AMD UMC memory timings are read-only (-EOPNOTSUPP)."),
                  true, -EOPNOTSUPP);
        return false;
    }
    if (sel == 5) {
        setStatus(QStringLiteral("SPR-WS/EMR IMC memory timings are read-only (topology only) (-EOPNOTSUPP)."),
                  true, -EOPNOTSUPP);
        return false;
    }
    if (!ctx_.transports.lowLevel) {
        setStatus(QStringLiteral("SAGV write unavailable: no LowLevel bus bound."), true, -ENODEV);
        return false;
    }
    std::uint32_t pciId = 0u;
    if (!isIntelHostPlatform(ctx_.transports, &pciId)) {
        setStatus(QStringLiteral("Intel MCHBAR timing read refused on non-Intel host; use Auto or AMD UMC."),
                  true, -ENODEV);
        return false;
    }
    if (isIntelSprEmrHostGui(ctx_.transports) || isIntelServerHedtPciGui(pciId)) {
        setStatus(QStringLiteral("Client SAGV write refused on Xeon SPR-WS/EMR (-ENODEV)."),
                  true, -ENODEV);
        return false;
    }
    std::uint64_t mchbar = 0u;
    if (!parseHexStrictU64(memtimeBarEdit_->text(), 0xFFFFFFFFFFFFFFFFULL, mchbar) || mchbar == 0u) {
        setStatus(QStringLiteral("Invalid non-zero MCHBAR hex address."), true, -EINVAL);
        return false;
    }
    const std::uint8_t pt = static_cast<std::uint8_t>(sagvPointSpin_->value());
    if (!confirmWrite(
            QStringLiteral("Confirm SAGV Point Switch"),
            QStringLiteral("Switch dynamic frequency SAGV point to %1 via MCHBAR %2 + 0x5DA4?")
                .arg(static_cast<unsigned>(pt))
                .arg(fmtHexU64(mchbar)))) {
        setStatus(QStringLiteral("SAGV switch cancelled by user."), false, -ECANCELED);
        return false;
    }
    core::NvlSagvConfig cfg;
    cfg.mchbar = mchbar;
    const int rc = core::writeDynamicFreqSagv(
        *ctx_.transports.lowLevel, cfg, core::S06ExecutionPolicy::SafeHardwareWrite, pt);
    if (rc != 0) {
        setStatus(QStringLiteral("SAGV switch failed: %1").arg(errnoHint(rc)), true, rc);
        return false;
    }
    appendKvRow(memtimeTable_, QStringLiteral("Set SAGV Point"),
                QString::number(static_cast<unsigned>(pt)),
                QStringLiteral("MCHBAR+0x5DA4 cmd 0x122"));
    setStatus(QStringLiteral("Switched SAGV point to %1.").arg(static_cast<unsigned>(pt)), false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::readNvlTimingLive() {
    if (!ctx_.transports.lowLevel) {
        setStatus(QStringLiteral("Timing mailbox read unavailable: no LowLevel bus bound."), true, -ENODEV);
        return false;
    }
    const int sel = memtimeGenCombo_->currentData().toInt();
    std::uint32_t pciId = 0u;
    if (sel == 4 || !isIntelHostPlatform(ctx_.transports, &pciId)) {
        setStatus(QStringLiteral("Intel MCHBAR timing read refused on non-Intel host; use Auto or AMD UMC."),
                  true, -ENODEV);
        return false;
    }
    if (sel == 5 || isIntelSprEmrHostGui(ctx_.transports) || isIntelServerHedtPciGui(pciId)) {
        setStatus(QStringLiteral("Client timing mailbox read refused on Xeon SPR-WS/EMR (-ENODEV)."),
                  true, -ENODEV);
        return false;
    }
    std::uint64_t mchbar = 0u;
    if (!parseHexStrictU64(memtimeBarEdit_->text(), 0xFFFFFFFFFFFFFFFFULL, mchbar) || mchbar == 0u) {
        setStatus(QStringLiteral("Invalid non-zero MCHBAR hex address."), true, -EINVAL);
        return false;
    }
    std::uint8_t reg = 0u;
    std::uint8_t target = 0u;
    std::uint64_t mask = 0u;
    if (!parseHexByte(timingRegEdit_->text(), reg) ||
        !parseHexByte(timingTargetEdit_->text(), target) ||
        !parseHexStrictU64(timingMaskEdit_->text(), 0xFFFFFFFFFFFFFFFFULL, mask) ||
        mask == 0u) {
        setStatus(QStringLiteral("Invalid timing mailbox reg/target/mask."), true, -EINVAL);
        return false;
    }
    core::NvlSagvConfig cfg;
    cfg.mchbar = mchbar;
    std::uint32_t rawVal = 0u;
    bool switched = false;
    const int rc = core::readNvlTimingMailbox(
        *ctx_.transports.lowLevel, cfg, reg, target, timingShiftSpin_->value(), mask,
        core::S06ExecutionPolicy::SafeHardwareWrite, rawVal, &switched);
    if (rc != 0) {
        setStatus(QStringLiteral("NVL timing mailbox read failed: %1").arg(errnoHint(rc)), true, rc);
        return false;
    }
    const unsigned uiIdx = static_cast<unsigned>(timingUiIdxSpin_->value());
    const std::string formatted = core::formatNvlTimingValue(uiIdx, rawVal, true);
    appendKvRow(memtimeTable_,
                QStringLiteral("NVL Timing idx=%1 (reg=%2)").arg(uiIdx).arg(fmtHexByte(reg)),
                QString::fromStdString(formatted),
                QStringLiteral("raw=%1, sagvSwitched=%2")
                    .arg(rawVal)
                    .arg(switched ? QStringLiteral("yes") : QStringLiteral("no")));
    setStatus(QStringLiteral("Read NVL timing idx=%1 -> display=%2 (raw=%3).")
                  .arg(uiIdx)
                  .arg(QString::fromStdString(formatted))
                  .arg(rawVal),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::writeTimingLive() {
    const int sel = memtimeGenCombo_->currentData().toInt();
    if (sel == 2) {
        setStatus(QStringLiteral("GNR-SP memory timings are read-only in S06 (-EOPNOTSUPP)."),
                  true, -EOPNOTSUPP);
        return false;
    }
    if (sel == 4) {
        setStatus(QStringLiteral("AMD UMC memory timings are read-only (-EOPNOTSUPP)."),
                  true, -EOPNOTSUPP);
        return false;
    }
    if (sel == 5) {
        setStatus(QStringLiteral("SPR-WS/EMR IMC memory timings are read-only (topology only) (-EOPNOTSUPP)."),
                  true, -EOPNOTSUPP);
        return false;
    }
    if (!ctx_.transports.lowLevel) {
        setStatus(QStringLiteral("Timing mailbox write unavailable: no LowLevel bus bound."), true, -ENODEV);
        return false;
    }
    std::uint32_t pciId = 0u;
    if (!isIntelHostPlatform(ctx_.transports, &pciId)) {
        setStatus(QStringLiteral("Intel MCHBAR timing read refused on non-Intel host; use Auto or AMD UMC."),
                  true, -ENODEV);
        return false;
    }
    if (isIntelSprEmrHostGui(ctx_.transports) || isIntelServerHedtPciGui(pciId)) {
        setStatus(QStringLiteral("Client timing mailbox write refused on Xeon SPR-WS/EMR (-ENODEV)."),
                  true, -ENODEV);
        return false;
    }
    std::uint8_t reg = 0u;
    std::uint8_t target = 0u;
    std::uint64_t mask = 0u;
    if (!parseHexByte(timingRegEdit_->text(), reg) ||
        !parseHexByte(timingTargetEdit_->text(), target) ||
        !parseHexStrictU64(timingMaskEdit_->text(), 0xFFFFFFFFULL, mask) ||
        mask == 0u) {
        setStatus(QStringLiteral("Invalid timing mailbox reg/target/mask."), true, -EINVAL);
        return false;
    }
    const bool isNvl = (sel == 0 || sel == 3);
    const unsigned uiIdx = static_cast<unsigned>(timingUiIdxSpin_->value());
    const std::uint32_t val = static_cast<std::uint32_t>(timingValSpin_->value());
    if (!confirmWrite(
            QStringLiteral("Confirm OC Mailbox Timing Write"),
            QStringLiteral("Write MSR 0x150 timing idx=%1 reg=%2 target=%3 value=%4 (%5)?")
                .arg(uiIdx).arg(fmtHexByte(reg), fmtHexByte(target)).arg(val)
                .arg(isNvl ? QStringLiteral("NVL") : QStringLiteral("ARL")))) {
        setStatus(QStringLiteral("Timing mailbox write cancelled by user."), false, -ECANCELED);
        return false;
    }
    bool skipped = false;
    const bool geardown = timingGeardownCheck_ && timingGeardownCheck_->isChecked();
    const int rc = core::writeTimingMailbox(
        *ctx_.transports.lowLevel, isNvl, uiIdx, reg, target,
        timingShiftSpin_->value(), mask, val,
        core::S06ExecutionPolicy::SafeHardwareWrite, skipped, 100u, geardown);
    if (rc != 0) {
        setStatus(QStringLiteral("Timing mailbox write failed: %1").arg(errnoHint(rc)), true, rc);
        return false;
    }
    appendKvRow(memtimeTable_,
                QStringLiteral("Write Timing idx=%1").arg(uiIdx),
                skipped ? QStringLiteral("SKIPPED (NVL 0x3D tRPPB guard)") : QString::number(val),
                QStringLiteral("reg=%1 target=%2").arg(fmtHexByte(reg), fmtHexByte(target)));
    setStatus(skipped
                  ? QStringLiteral("NVL timing idx=0x3D (tRPPB) skipped safely per R8 Delta #4.")
                  : QStringLiteral("Wrote timing idx=%1 value=%2 via MSR 0x150.").arg(uiIdx).arg(val),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::writeSplitTrdpdenLive() {
    const int sel = memtimeGenCombo_->currentData().toInt();
    if (sel == 2) {
        setStatus(QStringLiteral("GNR-SP memory timings are read-only in S06 (-EOPNOTSUPP)."),
                  true, -EOPNOTSUPP);
        return false;
    }
    if (sel == 4) {
        setStatus(QStringLiteral("AMD UMC memory timings are read-only (-EOPNOTSUPP)."),
                  true, -EOPNOTSUPP);
        return false;
    }
    if (sel == 5) {
        setStatus(QStringLiteral("SPR-WS/EMR IMC memory timings are read-only (topology only) (-EOPNOTSUPP)."),
                  true, -EOPNOTSUPP);
        return false;
    }
    if (!ctx_.transports.lowLevel) {
        setStatus(QStringLiteral("Split tRDPDEN write unavailable: no LowLevel bus bound."), true, -ENODEV);
        return false;
    }
    std::uint32_t pciId = 0u;
    if (!isIntelHostPlatform(ctx_.transports, &pciId)) {
        setStatus(QStringLiteral("Intel MCHBAR timing read refused on non-Intel host; use Auto or AMD UMC."),
                  true, -ENODEV);
        return false;
    }
    if (isIntelSprEmrHostGui(ctx_.transports) || isIntelServerHedtPciGui(pciId)) {
        setStatus(QStringLiteral("Client split tRDPDEN write refused on Xeon SPR-WS/EMR (-ENODEV)."),
                  true, -ENODEV);
        return false;
    }
    std::uint8_t target = 0u;
    if (!parseHexByte(timingTargetEdit_->text(), target)) {
        setStatus(QStringLiteral("Invalid tRDPDEN target hex byte."), true, -EINVAL);
        return false;
    }
    const bool isNvl = (sel == 0 || sel == 3);
    const bool geardown = timingGeardownCheck_ && timingGeardownCheck_->isChecked();
    const std::uint32_t combined = static_cast<std::uint32_t>(timingValSpin_->value());
    if (!confirmWrite(
            QStringLiteral("Confirm Split tRDPDEN Write (0x21)"),
            QStringLiteral("Write split tRDPDEN value %1 across regs %2[31:27] / %3[4:0]?")
                .arg(combined)
                .arg(fmtHexByte(core::kTrdpdenLoReg), fmtHexByte(core::kTrdpdenHiReg)))) {
        setStatus(QStringLiteral("Split tRDPDEN write cancelled by user."), false, -ECANCELED);
        return false;
    }
    const int rc = core::writeSplitTrdpdenMailbox(
        *ctx_.transports.lowLevel, isNvl,
        core::kTrdpdenLoReg, target, core::kTrdpdenLoShift, core::kTrdpdenLoMask,
        core::kTrdpdenHiReg, target, core::kTrdpdenHiShift, core::kTrdpdenHiMask,
        core::kTrdpdenHiValShift, combined, core::S06ExecutionPolicy::SafeHardwareWrite,
        100u, geardown);
    if (rc != 0) {
        setStatus(QStringLiteral("Split tRDPDEN write failed: %1").arg(errnoHint(rc)), true, rc);
        return false;
    }
    appendKvRow(memtimeTable_, QStringLiteral("Split tRDPDEN (0x21)"),
                QString::number(combined),
                QStringLiteral("lo=%1[31:27] hi=%2[4:0]")
                    .arg(fmtHexByte(core::kTrdpdenLoReg), fmtHexByte(core::kTrdpdenHiReg)));
    setStatus(QStringLiteral("Wrote split tRDPDEN = %1 via MSR 0x150.").arg(combined), false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::computeGnrActualTimingOffline() {
    const std::string field = gnrFieldCombo_->currentText().toStdString();
    const std::uint64_t raw = static_cast<std::uint64_t>(gnrRawSpin_->value());
    const int cr = gnrCrSpin_->value();
    const std::uint64_t actual = core::computeGnrActualTiming(field, raw, cr);
    appendKvRow(memtimeTable_,
                QStringLiteral("GNR %1 (raw=%2, CR=%3)")
                    .arg(QString::fromStdString(field))
                    .arg(static_cast<qulonglong>(raw))
                    .arg(cr),
                QString::number(static_cast<qulonglong>(actual)),
                QStringLiteral("GNR_SP_MEM_CFG::get_actual_timing"));
    setStatus(QStringLiteral("GNR-SP actual %1 = %2 (raw=%3, CR=%4).")
                  .arg(QString::fromStdString(field))
                  .arg(static_cast<qulonglong>(actual))
                  .arg(static_cast<qulonglong>(raw))
                  .arg(cr),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::readGnrTrainingLive() {
    if (!ctx_.transports.lowLevel) {
        setStatus(QStringLiteral("GNR training read unavailable: no LowLevel bus bound."), true, -ENODEV);
        return false;
    }
    const int sel = memtimeGenCombo_->currentData().toInt();
    if (sel == 4 || !isIntelHostPlatform(ctx_.transports)) {
        setStatus(QStringLiteral("Intel MCHBAR timing read refused on non-Intel host; use Auto or AMD UMC."),
                  true, -ENODEV);
        return false;
    }
    if (sel == 5 || isIntelSprEmrHostGui(ctx_.transports)) {
        setStatus(QStringLiteral("GNR-SP training read refused on Xeon SPR-WS/EMR (-ENODEV)."),
                  true, -ENODEV);
        return false;
    }
    std::uint64_t mcBar = 0u;
    if (!parseHexStrictU64(memtimeBarEdit_->text(), 0xFFFFFFFFFFFFFFFFULL, mcBar) || mcBar == 0u) {
        setStatus(QStringLiteral("Invalid non-zero MC BAR hex address."), true, -EINVAL);
        return false;
    }
    core::GnrChannelTrainingRegs regs;
    const int rc = core::readGnrChannelTrainingRegs(*ctx_.transports.lowLevel, mcBar, regs);
    if (rc != 0) {
        setStatus(QStringLiteral("GNR training register read failed: %1").arg(errnoHint(rc)), true, rc);
        return false;
    }
    lastGnrTraining_ = regs;
    memtimeTable_->setRowCount(0);
    for (std::size_t i = 0; i < 4u; ++i) {
        const unsigned rtlOff = static_cast<unsigned>(0x3F10u + 4u * i);
        const unsigned iolOff = static_cast<unsigned>(0x3F30u + 4u * i);
        const unsigned iocompOff = static_cast<unsigned>(0x3F40u + 4u * i);
        appendKvRow(memtimeTable_, QStringLiteral("RTL[%1]").arg(static_cast<qulonglong>(i)),
                    fmtHexU32(regs.rtl[i]),
                    QStringLiteral("MC+0x") + QStringLiteral("%1").arg(rtlOff, 4, 16, QLatin1Char('0')).toUpper());
        appendKvRow(memtimeTable_, QStringLiteral("IOL[%1]").arg(static_cast<qulonglong>(i)),
                    fmtHexU32(regs.iol[i]),
                    QStringLiteral("MC+0x") + QStringLiteral("%1").arg(iolOff, 4, 16, QLatin1Char('0')).toUpper());
        appendKvRow(memtimeTable_, QStringLiteral("IOCOMP[%1]").arg(static_cast<qulonglong>(i)),
                    fmtHexU32(regs.iocomp[i]),
                    QStringLiteral("MC+0x") + QStringLiteral("%1").arg(iocompOff, 4, 16, QLatin1Char('0')).toUpper());
    }
    setStatus(QStringLiteral("Read GNR-SP RTL/IOL/IOCOMP channel training registers @ %1.")
                  .arg(fmtHexU64(mcBar)),
              false, 0);
    return true;
}

// ============================================================================
// 8. DRAM Tuners & Offline Capture (`dram-tuners`)
// ============================================================================

bool R9D10Ddr5MemPanel::normalizeTunerPathOffline() {
    std::string norm;
    const int rc = core::normalizeDramTunerPathChecked(
        tunerPathEdit_->text().toStdString(),
        core::S06ExecutionPolicy::SafeHardwareWrite,
        norm);
    if (rc != 0) {
        tunerPathResult_->setText(QStringLiteral("REJECTED (%1)").arg(errnoHint(rc)));
        setStatus(QStringLiteral("DRAM tuner path rejected by H17 safety guard (%1).").arg(errnoHint(rc)),
                  true, rc);
        return false;
    }
    tunerPathResult_->setText(QString::fromStdString(norm));
    setStatus(QStringLiteral("Normalized safe DRAM tuner path: %1").arg(QString::fromStdString(norm)),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::parseMrcDefinesOffline() {
    std::vector<core::MrcRegDefineEntry> entries;
    const int rc = core::parseMrcRegDefines(tunerDefinesEdit_->toPlainText().toStdString(), entries);
    if (rc != 0) {
        setStatus(QStringLiteral("MRC #define parse failed: %1").arg(errnoHint(rc)), true, rc);
        return false;
    }
    lastMrcDefines_ = entries;
    tunerTable_->setRowCount(static_cast<int>(entries.size()));
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const int r = static_cast<int>(i);
        tunerTable_->setItem(r, 0, new QTableWidgetItem(QString::fromStdString(entries[i].name)));
        tunerTable_->setItem(r, 1, new QTableWidgetItem(fmtHexU64(entries[i].value)));
        tunerTable_->setItem(r, 2, new QTableWidgetItem(QString::number(static_cast<qulonglong>(entries[i].value))));
    }
    setStatus(QStringLiteral("Parsed %1 MRC register #define entries.")
                  .arg(static_cast<qulonglong>(entries.size())),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::loadMrcDefinesFromFile(const QString &path) {
    QString text;
    QString err;
    if (!r9ReadBoundedUtf8File(path, text, 1024u * 1024u, &err)) {
        setStatus(QStringLiteral("Failed to load MRC file: %1").arg(err), true, -EIO);
        return false;
    }
    tunerDefinesEdit_->setPlainText(text);
    return parseMrcDefinesOffline();
}

bool R9D10Ddr5MemPanel::decodeOfflineCaptureJson(const QString &jsonText) {
    using namespace core::capture_json;
    const std::string stdText = jsonText.toStdString();
    try {
        const Json root = Parser(stdText, core::BoardPanelCaptureMaxBytes).parse();
        check(root.kind == Json::Object, "Expected JSON object at root");

        // Convenience offline SPD hex JSON envelope
        if (root.has("spd_hex") && root.at("spd_hex").kind == Json::String) {
            return decodeSpdHexText(QString::fromStdString(root.at("spd_hex").text));
        }

        if (root.has("schema")) {
            check(uint(root.at("schema"), 1u) == 1u, "Unsupported capture schema version");
        }
        const std::string board = root.has("board") ? root.at("board").text : std::string("global");
        check(root.has("action") && root.at("action").kind == Json::String, "Missing action string");
        const std::string action = root.at("action").text;
        check(root.has("inputs") && root.at("inputs").kind == Json::Object, "Missing inputs object");
        const Json &inputs = root.at("inputs");

        std::map<std::string, std::string> edits;
        const std::map<std::string, std::string> *editsPtr = nullptr;
        if (root.has("edits")) {
            const Json &ed = root.at("edits");
            check(ed.kind == Json::Object, "Expected edits to be a JSON object");
            for (std::map<std::string, Json>::const_iterator it = ed.members.begin();
                 it != ed.members.end(); ++it) {
                check(it->second.kind == Json::String, "Expected edit values to be strings");
                edits[it->first] = it->second.text;
            }
            if (!edits.empty()) editsPtr = &edits;
        }

        const core::PanelAction *act = core::findPanelActionInTable(core::r84S06Actions(), board, action);
        if (!act || !act->decode) {
            setStatus(QStringLiteral("Unknown S06 capture action: %1 / %2")
                          .arg(QString::fromStdString(board), QString::fromStdString(action)),
                      true, -ENOENT);
            return false;
        }

        core::BoardPanelResult res;
        res.board = board;
        res.action = action;
        act->decode(inputs, res, editsPtr);
        lastCaptureResult_ = res;

        captureTable_->setRowCount(static_cast<int>(res.fields.size()));
        for (std::size_t i = 0; i < res.fields.size(); ++i) {
            const int r = static_cast<int>(i);
            captureTable_->setItem(r, 0, new QTableWidgetItem(QString::fromStdString(res.fields[i].control)));
            captureTable_->setItem(r, 1, new QTableWidgetItem(QString::fromStdString(res.fields[i].label)));
            captureTable_->setItem(r, 2, new QTableWidgetItem(QString::fromStdString(res.fields[i].raw)));
            captureTable_->setItem(r, 3, new QTableWidgetItem(QString::fromStdString(res.fields[i].display)));
        }
        setStatus(QStringLiteral("Decoded offline S06 capture %1/%2 (%3 fields).")
                      .arg(QString::fromStdString(board), QString::fromStdString(action))
                      .arg(static_cast<qulonglong>(res.fields.size())),
                  false, 0);
        return true;
    } catch (const std::exception &ex) {
        setStatus(QStringLiteral("Offline capture JSON error: %1").arg(QString::fromUtf8(ex.what())),
                  true, -EINVAL);
        return false;
    }
}

bool R9D10Ddr5MemPanel::loadOfflineCaptureFromFile(const QString &path) {
    QString text;
    QString err;
    if (!r9ReadBoundedUtf8File(path, text, core::BoardPanelCaptureMaxBytes, &err)) {
        setStatus(QStringLiteral("Failed to load capture JSON: %1").arg(err), true, -EIO);
        return false;
    }
    captureJsonEdit_->setPlainText(text);
    return decodeOfflineCaptureJson(text);
}

bool R9D10Ddr5MemPanel::exportActiveTableJson(const QString &directPath) {
    const QTableWidget *tbl = activeExportTable();
    const QString json = r9ExportTableToJson(tbl);
    QString err;
    if (!r9SaveTextFileOrPrompt(this, QStringLiteral("Export D10 Table as JSON"),
                                QStringLiteral("JSON (*.json);;All Files (*)"),
                                json, directPath, suppressDialogs_, &err)) {
        if (!err.isEmpty()) {
            setStatus(QStringLiteral("JSON export failed: %1").arg(err), true, -EIO);
        }
        return false;
    }
    setStatus(QStringLiteral("Exported D10 table JSON (%1 rows).")
                  .arg(tbl ? tbl->rowCount() : 0),
              false, 0);
    return true;
}

bool R9D10Ddr5MemPanel::exportActiveTableCsv(const QString &directPath) {
    const QTableWidget *tbl = activeExportTable();
    const QString csv = r9ExportTableToCsv(tbl);
    QString err;
    if (!r9SaveTextFileOrPrompt(this, QStringLiteral("Export D10 Table as CSV"),
                                QStringLiteral("CSV (*.csv);;All Files (*)"),
                                csv, directPath, suppressDialogs_, &err)) {
        if (!err.isEmpty()) {
            setStatus(QStringLiteral("CSV export failed: %1").arg(err), true, -EIO);
        }
        return false;
    }
    setStatus(QStringLiteral("Exported D10 table CSV (%1 rows).")
                  .arg(tbl ? tbl->rowCount() : 0),
              false, 0);
    return true;
}

// ============================================================================
// Private Slots
// ============================================================================

void R9D10Ddr5MemPanel::onSpdReadClicked() { (void)readSpdLive(); }
void R9D10Ddr5MemPanel::onSpdWriteClicked() { (void)writeSpdLive(); }
void R9D10Ddr5MemPanel::onSpdDecodeClicked() { (void)decodeSpdHexText(spdHexEdit_->toPlainText()); }

void R9D10Ddr5MemPanel::onSpdLoadFileClicked() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) return;
    const QString path = QFileDialog::getOpenFileName(
        this, QStringLiteral("Load DDR5 SPD File"), QString(),
        QStringLiteral("SPD Files (*.bin *.rom *.hex *.txt);;All Files (*)"));
    if (!path.isEmpty()) (void)loadSpdFromFile(path);
}

void R9D10Ddr5MemPanel::onSpdExportClicked() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) return;
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("Export 0x450 DDR5 SPD Bin"), QStringLiteral("ddr5_spd.bin"),
        QStringLiteral("Bin (*.bin);;All Files (*)"));
    if (!path.isEmpty()) (void)exportSpdBinToFile(path);
}

void R9D10Ddr5MemPanel::onPmicReadClicked() { (void)readPmicLive(); }
void R9D10Ddr5MemPanel::onPmicWriteClicked() { (void)applyPmicLive(); }
void R9D10Ddr5MemPanel::onPmicSyncSwaClicked() { (void)syncAllPmicRail(false); }
void R9D10Ddr5MemPanel::onPmicSyncSwbClicked() { (void)syncAllPmicRail(true); }
void R9D10Ddr5MemPanel::onPmicMaxoutClicked() { (void)executePmicMaxoutLive(); }

void R9D10Ddr5MemPanel::onPmicAutoPollToggled(bool checked) {
    if (checked) {
        pmicPollTimer_->start();
    } else {
        pmicPollTimer_->stop();
    }
}

void R9D10Ddr5MemPanel::onPmicPollTimeout() {
    if (!readPmicLive()) {
        pmicPollTimer_->stop();
        if (pmicAutoPollCheck_) pmicAutoPollCheck_->setChecked(false);
    }
}

void R9D10Ddr5MemPanel::onAllowColdResetToggled(bool checked) {
    if (!requestColdResetCheck_) return;
    requestColdResetCheck_->setEnabled(checked);
    if (!checked) {
        requestColdResetCheck_->setChecked(false);
    }
}

void R9D10Ddr5MemPanel::onEcPmic2ApplyClicked() { (void)applyEcPmic2Live(); }
void R9D10Ddr5MemPanel::onEcClearVbootClicked() { (void)clearEcPmic2VbootLive(); }
void R9D10Ddr5MemPanel::onEcDetectRenHackClicked() { (void)detectEcPmic2RenHackLive(); }

void R9D10Ddr5MemPanel::onPmicRawReadClicked() { (void)readPmicRawLive(); }
void R9D10Ddr5MemPanel::onPmicRawWriteClicked() { (void)writePmicRawLive(); }

void R9D10Ddr5MemPanel::onCkdDiscoverClicked() { (void)discoverCkdLive(); }
void R9D10Ddr5MemPanel::onCkdReadClicked() { (void)readCkdLive(); }
void R9D10Ddr5MemPanel::onCkdWriteClicked() { (void)writeCkdLive(); }

void R9D10Ddr5MemPanel::onRcdDiscoverClicked() { (void)discoverRcdLive(); }
void R9D10Ddr5MemPanel::onRcdReadClicked() { (void)readRcdLive(); }
void R9D10Ddr5MemPanel::onRcdWriteClicked() { (void)writeRcdLive(); }
void R9D10Ddr5MemPanel::onRcdDwordReadClicked() { (void)readRcdDwordLive(); }
void R9D10Ddr5MemPanel::onRcdDwordWriteClicked() { (void)writeRcdDwordLive(); }
void R9D10Ddr5MemPanel::onRcdExecCmdClicked() { (void)executeRcdCommandLive(); }
void R9D10Ddr5MemPanel::onRcdErrorsClicked() { (void)pollRcdErrorsLive(); }

void R9D10Ddr5MemPanel::onRcdAutoPollToggled(bool checked) {
    if (checked) {
        rcdErrPollTimer_->start();
    } else {
        rcdErrPollTimer_->stop();
    }
}

void R9D10Ddr5MemPanel::onRcdPollTimeout() {
    if (!pollRcdErrorsLive()) {
        rcdErrPollTimer_->stop();
        if (rcdAutoPollCheck_) rcdAutoPollCheck_->setChecked(false);
    }
}

void R9D10Ddr5MemPanel::onFlexReadClicked() { (void)readDimmFlexLive(); }
void R9D10Ddr5MemPanel::onFlexApplyClicked() { (void)applyDimmFlexLive(); }
void R9D10Ddr5MemPanel::onFlexCsvDecodeClicked() { (void)decodeDimmFlexCsvText(flexCsvEdit_->text()); }

void R9D10Ddr5MemPanel::onFlexCsvEncodeClicked() {
    const QString csv = encodeDimmFlexCsvFromTable();
    flexCsvEdit_->setText(csv);
    setStatus(QStringLiteral("Encoded DIMM Flex CSV profile: %1").arg(csv), false, 0);
}

void R9D10Ddr5MemPanel::onMemtimeResolveBarClicked() { (void)resolveMchbarLive(); }
void R9D10Ddr5MemPanel::onMemtimeReadFreqClicked() { (void)readMemFreqAndOdtLive(); }
void R9D10Ddr5MemPanel::onSagvReadClicked() { (void)readSagvPointLive(); }
void R9D10Ddr5MemPanel::onSagvWriteClicked() { (void)writeSagvPointLive(); }
void R9D10Ddr5MemPanel::onTimingReadClicked() { (void)readNvlTimingLive(); }
void R9D10Ddr5MemPanel::onTimingWriteClicked() { (void)writeTimingLive(); }
void R9D10Ddr5MemPanel::onTrdpdenWriteClicked() { (void)writeSplitTrdpdenLive(); }
void R9D10Ddr5MemPanel::onGnrCalcClicked() { (void)computeGnrActualTimingOffline(); }
void R9D10Ddr5MemPanel::onGnrTrainReadClicked() { (void)readGnrTrainingLive(); }

void R9D10Ddr5MemPanel::onTunerNormalizeClicked() { (void)normalizeTunerPathOffline(); }
void R9D10Ddr5MemPanel::onTunerParseClicked() { (void)parseMrcDefinesOffline(); }

void R9D10Ddr5MemPanel::onTunerLoadFileClicked() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) return;
    const QString path = QFileDialog::getOpenFileName(
        this, QStringLiteral("Load MRC Register Define File"), QString(),
        QStringLiteral("Text/Header (*.txt *.h);;All Files (*)"));
    if (!path.isEmpty()) (void)loadMrcDefinesFromFile(path);
}

void R9D10Ddr5MemPanel::onCaptureDecodeClicked() {
    (void)decodeOfflineCaptureJson(captureJsonEdit_->toPlainText());
}

void R9D10Ddr5MemPanel::onLoadCaptureFileClicked() {
    if (suppressDialogs_ || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS")) return;
    const QString path = QFileDialog::getOpenFileName(
        this, QStringLiteral("Load Offline S06 Capture JSON"), QString(),
        QStringLiteral("JSON (*.json);;All Files (*)"));
    if (!path.isEmpty()) {
        subTabs_->setCurrentIndex(7);
        (void)loadOfflineCaptureFromFile(path);
    }
}

void R9D10Ddr5MemPanel::onExportJsonClicked() { (void)exportActiveTableJson(); }
void R9D10Ddr5MemPanel::onExportCsvClicked() { (void)exportActiveTableCsv(); }

} } // namespace octool::gui
