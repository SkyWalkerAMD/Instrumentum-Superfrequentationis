// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "access.h"
#include "core/r9_live_transport.h"
#include "core/r9_parity_catalog.h"
#ifdef __linux__
#include "platform/linux_r9_devices.h"
#endif

#include <QColor>
#include <QFile>
#include <QFileDialog>
#include <QFont>
#include <QFontMetrics>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMessageBox>
#include <QPaintEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QPointF>
#include <QRectF>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QVector>
#include <QWidget>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <utility>

namespace octool { namespace gui {

using R9ConfirmHook = std::function<bool(const QString &title, const QString &message)>;

// Shared live context passed to all R9 GUI panels (D01..D13).
// Holds HardwareAccess, the unified R9LiveTransportBundle, initial CPU, and
// headless dialog-suppression control for offscreen/Xvfb testing.
struct R9PanelLiveContext {
    std::shared_ptr<HardwareAccess> access;
    core::R9LiveTransportBundle transports;
    unsigned initialCpu = 0;
    bool suppressDialogs = false;

    bool hasLiveHardware() const {
        return static_cast<bool>(access) && transports.hasLowLevel();
    }
    bool hasEc() const { return static_cast<bool>(transports.ec); }
    bool hasEcSmbus() const { return static_cast<bool>(transports.ecSmbus); }
    bool hasMbSmb() const { return static_cast<bool>(transports.mbSmb); }
    bool hasNvlI2c() const { return static_cast<bool>(transports.nvlI2c); }
    bool hasSerial() const { return static_cast<bool>(transports.serial); }
    bool hasCryo() const { return static_cast<bool>(transports.cryo); }
    bool hasWhea() const { return static_cast<bool>(transports.whea); }
    bool hasIgcl() const { return static_cast<bool>(transports.igcl); }
    bool hasI2cDev() const { return static_cast<bool>(transports.i2cDev); }
    bool hasI3cUart() const { return static_cast<bool>(transports.i3cUart); }
    bool hasAffinity() const { return static_cast<bool>(transports.affinityBackend); }
};

// Unified runtime dialog suppression check honoring both local flag and env var.
inline bool r9DialogsSuppressed(bool suppressDialogs) {
    return suppressDialogs || qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS");
}

// Builds an R9PanelLiveContext from HardwareAccess with ZERO hardware I/O or
// device open()/ioctl()/dlopen() syscalls during construction.
inline R9PanelLiveContext makeR9PanelLiveContext(
    const std::shared_ptr<HardwareAccess> &access,
    unsigned initialCpu = 0,
    bool suppressDialogs = false,
    const core::R9LiveTransportConfig &cfg = core::R9LiveTransportConfig(),
    bool attachOsDevices = true) {
    R9PanelLiveContext ctx;
    ctx.access = access;
    ctx.initialCpu = initialCpu;
    ctx.suppressDialogs = r9DialogsSuppressed(suppressDialogs);

    if (access) {
        std::shared_ptr<HardwareAccess> captured = access;
        core::R9CallbackLowLevelBus::ExecFn execFn =
            [captured](const core::Request &req) -> core::Reply {
                return captured->execute(req);
            };
        core::R9CallbackLowLevelBus::CpuIdFn cpuidFn =
            [captured](unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf) -> core::CpuIdReply {
                return captured->cpuid(cpu, leaf, subleaf);
            };
        ctx.transports = core::makeR9LiveTransportBundle(
            std::move(execFn), std::move(cpuidFn),
            core::R9CallbackLowLevelBus::CheckpointFn(), cfg);
    }

#ifdef __linux__
    if (attachOsDevices) {
        octool::platform::attachLinuxR9Devices(ctx.transports);
    }
#else
    (void)attachOsDevices;
#endif
    return ctx;
}

// Explicit write confirmation dialog gate with headless test hook.
inline bool r9ConfirmHardwareWrite(QWidget *parent,
                                   const QString &title,
                                   const QString &details,
                                   bool suppressDialogs = false,
                                   bool defaultWhenSuppressed = true,
                                   const R9ConfirmHook &hook = R9ConfirmHook()) {
    if (hook) {
        return hook(title, details);
    }
    if (r9DialogsSuppressed(suppressDialogs)) {
        return defaultWhenSuppressed;
    }
    const QMessageBox::StandardButton reply = QMessageBox::warning(
        parent,
        title,
        details,
        QMessageBox::Yes | QMessageBox::No,
        QMessageBox::No);
    return reply == QMessageBox::Yes;
}

// Shared status banner helpers.
inline QLabel *r9MakeStatusBanner(QWidget *parent,
                                  const QString &objectName,
                                  const QString &initialText = QString()) {
    auto *label = new QLabel(initialText, parent);
    label->setObjectName(objectName);
    label->setWordWrap(true);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    label->setFrameShape(QFrame::StyledPanel);
    label->setMargin(6);
    return label;
}

inline void r9SetStatusBanner(QLabel *banner, const QString &text, bool isError = false) {
    if (!banner) return;
    banner->setText(text);
    if (isError) {
        banner->setStyleSheet(
            QStringLiteral("QLabel { background: #3a1616; color: #ffd4d4; border: 1px solid #a03030; }"));
    } else {
        banner->setStyleSheet(
            QStringLiteral("QLabel { background: #162a1d; color: #d6f5e0; border: 1px solid #2e6b44; }"));
    }
}

// Pure QtCore/QtWidgets CSV & JSON table exporters.
inline QString r9CsvEscapeCell(const QString &value) {
    if (!value.contains(QLatin1Char(',')) &&
        !value.contains(QLatin1Char('"')) &&
        !value.contains(QLatin1Char('\n')) &&
        !value.contains(QLatin1Char('\r'))) {
        return value;
    }
    QString escaped = value;
    escaped.replace(QLatin1Char('"'), QStringLiteral("\"\""));
    return QLatin1Char('"') + escaped + QLatin1Char('"');
}

inline QString r9ExportTableToCsv(const QTableWidget *table) {
    if (!table) return QString();
    QStringList lines;
    const int cols = table->columnCount();
    const int rows = table->rowCount();

    QStringList headerCells;
    headerCells.reserve(cols);
    for (int c = 0; c < cols; ++c) {
        const QTableWidgetItem *hdr = table->horizontalHeaderItem(c);
        headerCells.push_back(r9CsvEscapeCell(hdr ? hdr->text() : QString::number(c)));
    }
    lines.push_back(headerCells.join(QLatin1Char(',')));

    for (int r = 0; r < rows; ++r) {
        QStringList cells;
        cells.reserve(cols);
        for (int c = 0; c < cols; ++c) {
            const QTableWidgetItem *item = table->item(r, c);
            cells.push_back(r9CsvEscapeCell(item ? item->text() : QString()));
        }
        lines.push_back(cells.join(QLatin1Char(',')));
    }
    return lines.join(QLatin1Char('\n')) + QLatin1Char('\n');
}

inline QString r9ExportTableToJson(const QTableWidget *table) {
    if (!table) return QStringLiteral("[]\n");
    const int cols = table->columnCount();
    const int rows = table->rowCount();
    QStringList headers;
    headers.reserve(cols);
    for (int c = 0; c < cols; ++c) {
        const QTableWidgetItem *hdr = table->horizontalHeaderItem(c);
        headers.push_back(hdr && !hdr->text().isEmpty() ? hdr->text() : QString::number(c));
    }
    QJsonArray arr;
    for (int r = 0; r < rows; ++r) {
        QJsonObject obj;
        for (int c = 0; c < cols; ++c) {
            const QTableWidgetItem *item = table->item(r, c);
            obj.insert(headers.at(c), item ? item->text() : QString());
        }
        arr.append(obj);
    }
    return QString::fromUtf8(QJsonDocument(arr).toJson(QJsonDocument::Indented));
}

inline bool r9SaveTextFileOrPrompt(QWidget *parent,
                                   const QString &dialogTitle,
                                   const QString &filter,
                                   const QString &content,
                                   const QString &directPath = QString(),
                                   bool suppressDialogs = false,
                                   QString *errorOut = nullptr) {
    if (errorOut) errorOut->clear();
    QString path = directPath;
    if (path.isEmpty()) {
        if (r9DialogsSuppressed(suppressDialogs)) {
            if (errorOut) *errorOut = QStringLiteral("No output path provided while dialogs are suppressed");
            return false;
        }
        path = QFileDialog::getSaveFileName(parent, dialogTitle, QString(), filter);
        if (path.isEmpty()) return false;
    }
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (errorOut) *errorOut = file.errorString();
        return false;
    }
    const QByteArray utf8 = content.toUtf8();
    const qint64 written = file.write(utf8);
    file.close();
    if (written != utf8.size()) {
        if (errorOut) *errorOut = QStringLiteral("Short write");
        return false;
    }
    return true;
}

inline bool r9ReadBoundedUtf8File(const QString &path,
                                   QString &out,
                                   std::size_t maxBytes = 4u * 1024u * 1024u,
                                   QString *errorOut = nullptr) {
    out.clear();
    if (errorOut) errorOut->clear();
    if (path.isEmpty()) {
        if (errorOut) *errorOut = QStringLiteral("Empty file path");
        return false;
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (errorOut) *errorOut = file.errorString();
        return false;
    }
    const qint64 sz = file.size();
    if (sz > static_cast<qint64>(maxBytes)) {
        if (errorOut) *errorOut = QStringLiteral("File exceeds maximum allowed size");
        return false;
    }
    const QByteArray bytes = file.read(static_cast<qint64>(maxBytes) + 1);
    if (static_cast<std::size_t>(bytes.size()) > maxBytes) {
        if (errorOut) *errorOut = QStringLiteral("File exceeds maximum allowed size");
        return false;
    }
    out = QString::fromUtf8(bytes);
    return true;
}

// Lightweight header-only QPainter 2D line/curve plot widget (ZERO QtCharts!).
class R9SimpleCurveWidget : public QWidget {
    Q_OBJECT
public:
    struct Series {
        QString name;
        QColor color;
        QVector<QPointF> points;
        bool visible;

        Series(const QString &n = QString(),
               const QColor &c = QColor(0x4f, 0xc3, 0xf7),
               const QVector<QPointF> &pts = QVector<QPointF>(),
               bool vis = true)
            : name(n), color(c), points(pts), visible(vis) {}
    };

    explicit R9SimpleCurveWidget(QWidget *parent = nullptr)
        : QWidget(parent),
          autoBounds_(true),
          fixedMinX_(0.0),
          fixedMaxX_(1.0),
          fixedMinY_(0.0),
          fixedMaxY_(1.0),
          paintCount_(0) {
        setMinimumSize(320, 180);
    }

    void setTitle(const QString &title) {
        title_ = title;
        update();
    }
    void setAxisLabels(const QString &xLabel, const QString &yLabel) {
        xLabel_ = xLabel;
        yLabel_ = yLabel;
        update();
    }
    void clearSeries() {
        series_.clear();
        update();
    }
    void addSeries(const Series &s) {
        series_.push_back(s);
        update();
    }
    void setSeries(const QVector<Series> &all) {
        series_ = all;
        update();
    }
    void setAutoBounds(bool enabled) {
        autoBounds_ = enabled;
        update();
    }
    void setFixedBounds(double minX, double maxX, double minY, double maxY) {
        autoBounds_ = false;
        fixedMinX_ = minX;
        fixedMaxX_ = maxX;
        fixedMinY_ = minY;
        fixedMaxY_ = maxY;
        update();
    }

    int seriesCount() const { return series_.size(); }
    std::uint64_t paintCount() const { return paintCount_; }
    QSize sizeHint() const override { return QSize(560, 260); }

protected:
    void paintEvent(QPaintEvent *event) override {
        (void)event;
        ++paintCount_;

        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.fillRect(rect(), QColor(0x18, 0x1b, 0x22));

        const int padLeft = 60;
        const int padRight = 20;
        const int padTop = title_.isEmpty() ? 18 : 34;
        const int padBottom = 40;
        const QRectF plotRect(
            static_cast<double>(padLeft),
            static_cast<double>(padTop),
            std::max(20.0, static_cast<double>(width() - padLeft - padRight)),
            std::max(20.0, static_cast<double>(height() - padTop - padBottom)));

        if (!title_.isEmpty()) {
            QFont titleFont = font();
            titleFont.setBold(true);
            p.setFont(titleFont);
            p.setPen(QColor(0xe8, 0xec, 0xf2));
            p.drawText(QRectF(0.0, 4.0, static_cast<double>(width()), 24.0),
                       Qt::AlignHCenter | Qt::AlignVCenter, title_);
            p.setFont(font());
        }

        double minX = fixedMinX_;
        double maxX = fixedMaxX_;
        double minY = fixedMinY_;
        double maxY = fixedMaxY_;
        bool hasPoints = false;

        if (autoBounds_) {
            minX = std::numeric_limits<double>::max();
            maxX = std::numeric_limits<double>::lowest();
            minY = std::numeric_limits<double>::max();
            maxY = std::numeric_limits<double>::lowest();
            for (int i = 0; i < series_.size(); ++i) {
                if (!series_[i].visible) continue;
                const QVector<QPointF> &pts = series_[i].points;
                for (int j = 0; j < pts.size(); ++j) {
                    const double px = pts[j].x();
                    const double py = pts[j].y();
                    if (!std::isfinite(px) || !std::isfinite(py)) continue;
                    if (px < minX) minX = px;
                    if (px > maxX) maxX = px;
                    if (py < minY) minY = py;
                    if (py > maxY) maxY = py;
                    hasPoints = true;
                }
            }
            if (!hasPoints) {
                minX = 0.0; maxX = 1.0; minY = 0.0; maxY = 1.0;
            }
        } else {
            for (int i = 0; i < series_.size(); ++i) {
                if (series_[i].visible && !series_[i].points.isEmpty()) {
                    hasPoints = true;
                    break;
                }
            }
        }

        if (maxX - minX < 1e-9) {
            minX -= 0.5;
            maxX += 0.5;
        }
        if (maxY - minY < 1e-9) {
            minY -= 0.5;
            maxY += 0.5;
        }

        // Draw grid and axis ticks (4 intervals / 5 ticks)
        p.setPen(QPen(QColor(0x2f, 0x35, 0x42), 1.0));
        p.drawRect(plotRect);
        for (int i = 0; i <= 4; ++i) {
            const double t = static_cast<double>(i) / 4.0;
            const double gx = plotRect.left() + t * plotRect.width();
            const double gy = plotRect.bottom() - t * plotRect.height();
            if (i > 0 && i < 4) {
                p.setPen(QPen(QColor(0x28, 0x2e, 0x3a), 1.0, Qt::DashLine));
                p.drawLine(QPointF(gx, plotRect.top()), QPointF(gx, plotRect.bottom()));
                p.drawLine(QPointF(plotRect.left(), gy), QPointF(plotRect.right(), gy));
            }
            p.setPen(QColor(0xb0, 0xb8, 0xc4));
            const QString xTick = QString::number(minX + t * (maxX - minX), 'g', 4);
            const QString yTick = QString::number(minY + t * (maxY - minY), 'g', 4);
            p.drawText(QRectF(gx - 28.0, plotRect.bottom() + 2.0, 56.0, 16.0),
                       Qt::AlignHCenter | Qt::AlignTop, xTick);
            p.drawText(QRectF(2.0, gy - 8.0, static_cast<double>(padLeft) - 6.0, 16.0),
                       Qt::AlignRight | Qt::AlignVCenter, yTick);
        }

        if (!xLabel_.isEmpty()) {
            p.setPen(QColor(0xc8, 0xd0, 0xdc));
            p.drawText(QRectF(plotRect.left(), static_cast<double>(height() - 18),
                              plotRect.width(), 16.0),
                       Qt::AlignHCenter | Qt::AlignVCenter, xLabel_);
        }
        if (!yLabel_.isEmpty()) {
            p.save();
            p.setPen(QColor(0xc8, 0xd0, 0xdc));
            p.translate(12.0, plotRect.center().y());
            p.rotate(-90.0);
            p.drawText(QRectF(-plotRect.height() * 0.5, -10.0, plotRect.height(), 16.0),
                       Qt::AlignHCenter | Qt::AlignVCenter, yLabel_);
            p.restore();
        }

        if (!hasPoints) {
            p.setPen(QColor(0x88, 0x92, 0xa2));
            p.drawText(plotRect, Qt::AlignCenter, QStringLiteral("No data"));
            return;
        }

        auto mapPoint = [&](const QPointF &pt) -> QPointF {
            const double nx = (pt.x() - minX) / (maxX - minX);
            const double ny = (pt.y() - minY) / (maxY - minY);
            return QPointF(plotRect.left() + nx * plotRect.width(),
                           plotRect.bottom() - ny * plotRect.height());
        };

        p.save();
        p.setClipRect(plotRect.adjusted(-1.0, -1.0, 1.0, 1.0));
        for (int i = 0; i < series_.size(); ++i) {
            const Series &s = series_[i];
            if (!s.visible || s.points.isEmpty()) continue;
            p.setPen(QPen(s.color, 2.0));
            QPainterPath path;
            bool started = false;
            for (int j = 0; j < s.points.size(); ++j) {
                if (!std::isfinite(s.points[j].x()) || !std::isfinite(s.points[j].y())) {
                    started = false;
                    continue;
                }
                const QPointF mapped = mapPoint(s.points[j]);
                if (!started) {
                    path.moveTo(mapped);
                    started = true;
                } else {
                    path.lineTo(mapped);
                }
            }
            p.drawPath(path);
            p.setBrush(s.color);
            for (int j = 0; j < s.points.size(); ++j) {
                if (!std::isfinite(s.points[j].x()) || !std::isfinite(s.points[j].y())) continue;
                p.drawEllipse(mapPoint(s.points[j]), 2.5, 2.5);
            }
        }
        p.restore();

        // Compact top-right legend
        const QFontMetrics fm(font());
        double legendY = plotRect.top() + 6.0;
        for (int i = 0; i < series_.size(); ++i) {
            if (!series_[i].visible || series_[i].name.isEmpty()) continue;
            const int textW = fm.boundingRect(series_[i].name).width();
            const double lx = plotRect.right() - static_cast<double>(textW) - 24.0;
            if (lx > plotRect.left() + 8.0 && legendY + 14.0 < plotRect.bottom()) {
                p.fillRect(QRectF(lx, legendY + 3.0, 10.0, 8.0), series_[i].color);
                p.setPen(QColor(0xe0, 0xe6, 0xf0));
                p.drawText(QRectF(lx + 14.0, legendY, static_cast<double>(textW) + 6.0, 14.0),
                           Qt::AlignLeft | Qt::AlignVCenter, series_[i].name);
                legendY += 16.0;
            }
        }
    }

private:
    QString title_;
    QString xLabel_;
    QString yLabel_;
    QVector<Series> series_;
    bool autoBounds_;
    double fixedMinX_;
    double fixedMaxX_;
    double fixedMinY_;
    double fixedMaxY_;
    std::uint64_t paintCount_;
};

} } // namespace octool::gui
