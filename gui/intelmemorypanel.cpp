// SPDX-License-Identifier: GPL-2.0-only
#include "intelmemorypanel.h"
#include "core/r4_z790_a.h"
#include "core/r4_z790_b.h"
#include "core/r5_z790_a.h"
#include "core/r6_z790_a.h"
#include "core/r7_z790_a.h"
#include "platform/linux_inventory_native.h"
#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QFile>
#include <QFileDialog>
#include <QFutureWatcher>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSaveFile>
#include <QTableWidget>
#include <QVBoxLayout>
#include <QtConcurrent>
#include <cerrno>
#include <utility>

using namespace octool::core;
IntelMemoryPanel::IntelMemoryPanel(std::shared_ptr<HardwareAccess> access, QWidget *parent, unsigned cpu)
    : QWidget(parent), access_(std::move(access)), cancelled_(std::make_shared<std::atomic<bool>>(false)) {
    setObjectName("intelMemory"); auto *layout = new QVBoxLayout(this);
    auto *heading = new QLabel("Intel memory timings and thermal categories · Raptor Lake-S\n"
        "Read one controller channel or open a saved snapshot, including original ADL mailbox and MMIO timing traces. Supported hardware: CPU 06_B7 and host bridge 8086:A700. "
        "DDR4 uses channel 0; DDR5 uses channel 0 or 1. Controller/channel indices are not motherboard DIMM labels.", this);
    heading->setWordWrap(true); layout->addWidget(heading);
    auto *target = new QHBoxLayout;
    target->addWidget(new QLabel("Logical CPU",this)); cpu_ = new QLineEdit(QString::number(cpu),this);
    cpu_->setObjectName("imcCpu"); cpu_->setMaximumWidth(100); target->addWidget(cpu_);
    target->addWidget(new QLabel("Controller",this)); controller_ = new QComboBox(this); controller_->addItems({"0","1"});
    controller_->setObjectName("imcController"); target->addWidget(controller_);
    target->addWidget(new QLabel("Channel",this)); channel_ = new QComboBox(this); channel_->addItems({"0","1"});
    channel_->setObjectName("imcChannel"); target->addWidget(channel_); target->addStretch(); layout->addLayout(target);
    auto *buttons = new QHBoxLayout;
    auto *readButton = new QPushButton("Read once",this); readButton->setObjectName("imcRead"); buttons->addWidget(readButton);
    auto *open = new QPushButton("Open snapshot…",this); open->setObjectName("imcOpen"); buttons->addWidget(open);
    copy_ = new QPushButton("Copy snapshot",this); copy_->setObjectName("imcCopy"); copy_->setEnabled(false); buttons->addWidget(copy_);
    save_ = new QPushButton("Save snapshot…",this); save_->setObjectName("imcSave"); save_->setEnabled(false); buttons->addWidget(save_);
    layout->addLayout(buttons);
    context_ = new QLabel("No timing snapshot loaded.",this); context_->setObjectName("imcContext"); context_->setWordWrap(true); layout->addWidget(context_);
    table_ = new QTableWidget(0,6,this); table_->setObjectName("imcTable");
    table_->setHorizontalHeaderLabels({"Field","Value","Unit","Offset","Bits","Register (hex)"});
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers); table_->verticalHeader()->hide();
    table_->verticalHeader()->setDefaultSectionSize(25);
    table_->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    table_->horizontalHeader()->setStretchLastSection(true); layout->addWidget(table_,1);
    status_ = new QLabel("Ready. No controller registers have been read.",this); status_->setObjectName("imcStatus"); status_->setWordWrap(true); layout->addWidget(status_);
    connect(readButton,&QPushButton::clicked,this,[this] { read(); });
    connect(open,&QPushButton::clicked,this,[this] {
        const auto path = QFileDialog::getOpenFileName(this,"Open Intel memory snapshot",{},"JSON snapshot (*.json)"); if (path.isEmpty()) return;
        std::vector<std::uint8_t> bytes;
        const auto error = octool::platform::readBoundedFile(QFile::encodeName(path).toStdString(),bytes,65536);
        if (error) { clear(); status_->setText(QString("Snapshot could not be read (%1). Select a regular JSON file up to 64 KiB.").arg(error)); return; }
        loadCapture(QByteArray(reinterpret_cast<const char *>(bytes.data()),int(bytes.size())));
    });
    connect(copy_,&QPushButton::clicked,this,[this] { if (!capture_.isEmpty()) QApplication::clipboard()->setText(QString::fromUtf8(capture_)); });
    connect(save_,&QPushButton::clicked,this,[this] {
        if (capture_.isEmpty()) return;
        const auto path = QFileDialog::getSaveFileName(this,"Save Intel memory snapshot","octool-intel-memory.json","JSON snapshot (*.json)"); if (path.isEmpty()) return;
        QSaveFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(capture_) != capture_.size() || !file.commit()) status_->setText("Snapshot could not be saved: " + file.errorString());
        else status_->setText("Snapshot saved: " + path);
    });
    auto changed = [this] { clear(); status_->setText("Target changed. Read or open a new snapshot."); };
    connect(cpu_,&QLineEdit::textChanged,this,changed);
    connect(controller_,QOverload<int>::of(&QComboBox::currentIndexChanged),this,changed);
    connect(channel_,QOverload<int>::of(&QComboBox::currentIndexChanged),this,changed);
}
IntelMemoryPanel::~IntelMemoryPanel() { cancelled_->store(true); }
void IntelMemoryPanel::clear() {
    ++generation_; table_->setRowCount(0); capture_.clear(); copy_->setEnabled(false); save_->setEnabled(false);
    context_->setText("No timing snapshot loaded.");
}
QByteArray IntelMemoryPanel::captureBytes() const { return capture_; }
void IntelMemoryPanel::presentAdlTimings(const IntelMemorySnapshot &s) {
    const bool compare = s.version == 2;
    QStringList headers = {"Field", "Display value", "Encoded", compare ? "Index / offset" : "Mailbox index", "Bits", "Trace status", compare ? "Raw word (hex)" : "Last reply (hex)"};
    if (compare) headers << "Original source";
    table_->setColumnCount(headers.size());
    table_->setHorizontalHeaderLabels(headers);
    const auto &fields = intelAdlTimingFields(s.version);
    table_->setRowCount(int(s.values.size()));
    for (unsigned i = 0; i < fields.size(); ++i) {
        const auto &f = fields[i];
        const auto &v = s.values[i];
        const auto &result = s.adlResults[i];
        QString status = "Confirmed in trace";
        if (compare && i == 2 && s.adlTppdPreviousRowIncomplete) status = "Sequence unconfirmed · preceding mailbox row incomplete";
        else if (v.error == -ENODEV) status = "No selected mailbox row";
        else if (v.error == -ENODATA) status = result.hasReply ? "Incomplete trace · last payload" : "Missing reply";
        else if (v.error == -ETIMEDOUT) status = "Unconfirmed · busy at poll limit";
        else if (v.error && result.originalDisplayReached) status = "Unconfirmed · completion code " + hexValue((result.lastReply >> 32) & 0xff,1);
        else if (v.error) status = "Read failed";
        const bool formatted = s.version == adl_primary::Version ? result.originalDisplayReached : result.hasReply;
        QStringList columns = {QString::fromLatin1(f.name), formatted ? QString::number(v.encoded + f.displayBias) : QString("—"),
            result.hasReply ? QString::number(v.encoded) : QString("—"), hexValue(f.index, 1), QString("%1:%2").arg(f.high).arg(f.low),
            status, result.hasReply ? hexValue(result.lastReply, 8) : QString("—")};
        if (compare) columns << "intel_adl_memtime::timings_adl3";
        for (int col = 0; col < columns.size(); ++col) table_->setItem(int(i), col, new QTableWidgetItem(columns[col]));
    }
    if (compare) {
        const auto &mmio = s.adl.tppdMmio;
        const auto &result = s.adlResults[3];
        const QString display = result.hasReply ? QString::number(s.values[3].encoded) : QString("—");
        QString status = "Missing read";
        QString raw = "—";
        if (mmio.state == IntelAdlTimingMmio::Read) { status = "Confirmed in trace"; raw = hexValue(mmio.raw,4); }
        else if (mmio.state == IntelAdlTimingMmio::MappingFailed) status = "Unconfirmed · mapping failed, accessor returned zero";
        else if (mmio.state == IntelAdlTimingMmio::ReadError) status = "Read failed";
        else if (mmio.state == IntelAdlTimingMmio::KmodResult) {
            if (mmio.completionReads.empty()) status = "Kmod · no completion recorded";
            else if (!mmio.kmodCompleted()) status = "Kmod · pending at " + hexValue(mmio.completionReads.back(),8);
            else if (!result.hasReply) status = "Kmod · completed, result unknown";
            else {
                status = "Kmod · completed";
                raw = hexValue(result.lastReply,4);
            }
            if (mmio.requestStatus == IntelAdlTimingMmio::Error) status += " · request error (unconfirmed)";
            else if (mmio.requestStatus == IntelAdlTimingMmio::Ok) status += " · request OK";
        }
        const QStringList columns = {"tPPD", display, display, hexValue(s.adlTppdOffset,4), "23:20", status,
            raw, "intel_memtime::timings_adl"};
        for (int col = 0; col < columns.size(); ++col) table_->setItem(3, col, new QTableWidgetItem(columns[col]));
    }
    const QString target = s.adlTargetId ? QString("controller %1 / channel %2 · mailbox target %3").arg(s.target.controller).arg(s.target.channel).arg(s.adlTargetId) : QString("no mailbox target");
    const QString row = s.adl.hasSelection ? QString::number(s.adl.selectedRow) : QString("—");
    auto context = QString("Original ADL timings · row %1 · %2 · RTL presence mask %3").arg(row).arg(target).arg(hexValue(s.adlPresenceMask,1));
    if (compare) context += QString(" · tPPD display comparison: %1").arg(QString::fromLatin1(intelAdlTppdComparison(s)));
    context_->setText(context);
    status_->setText(compare ? "Two offline timing windows. Each tPPD retains its original source and read status. The comparison uses the displayed numbers. Physical timing units are unverified." :
        "Offline mailbox trace. The original formats the last payload after completion or the poll limit. Incomplete traces show the last captured value. Physical timing units are unverified.");
}
void IntelMemoryPanel::presentAdlMmioRows(const IntelMemorySnapshot &s) {
    const bool refresh = s.version == adl_refresh::Version;
    table_->setColumnCount(7);
    table_->setHorizontalHeaderLabels({"Field","Buffered value",refresh ? "Original text" : "Published value",
        "Offset","Bits","Accessor return","Trace status"});
    const auto &fields = adl_mmio::fields(s.version);
    const bool paired = (s.version == adl_reset::Version && s.adl.hasTrefsbrdSources) ||
                        (refresh && s.adl.hasTrefiSources);
    table_->setRowCount(int(fields.size()) + (paired ? 2 : 0));
    for (unsigned i = 0; i < fields.size(); ++i) {
        const auto &field = fields[i];
        const auto &r = s.adlResults[i];
        const QString value = r.hasReply ? QString::number(s.values[i].encoded) : QString("—");
        const QString state = QString::fromLatin1(adl_mmio::rowStatus(s,i)).replace('_',' ');
        const QStringList cells = {QString::fromLatin1(field.name),value,s.adl.mmioSetTextObserved ? value : QString("—"),
            hexValue(s.adlTppdOffset - 0xe000 + field.offset,4),QString("%1:%2").arg(field.high).arg(field.low),
            r.hasReply ? hexValue(r.lastReply,4) : QString("—"),state};
        for (int col = 0; col < cells.size(); ++col) table_->setItem(int(i),col,new QTableWidgetItem(cells[col]));
        if (s.version == adl_self_refresh::Version && r.originalDisplayReached && r.hasReply)
            table_->item(int(i), 2)->setToolTip(QString::fromStdString(adl_self_refresh::originalLine(field, s.values[i].encoded)));
    }
    QString context = QString("intel_memtime::timings_adl · controller %1 / channel 0 · %2 of %3 MMIO calls recorded")
        .arg(s.adlTppdOffset == 0xe000 ? 0 : 1).arg(unsigned(s.adl.mmioRows.size())).arg(unsigned(fields.size()));
    if (paired) {
        const QString name = refresh ? "tREFi" : "trefsbrd";
        const QString mailbox = refresh ? "Mailbox 0x01" : "Mailbox 0x08";
        const auto offset = s.adlTppdOffset + (refresh ? 0x43cu : 8u);
        for (unsigned source = 0; source < 2; ++source) {
            const auto i = fields.size() + source;
            const auto &r = s.adlResults[i];
            const auto &decoded = s.values[i];
            const QString value = adl_reset::trefsbrdBuffered(r, source == 1) ? QString::number(decoded.encoded) : QString("—");
            const QStringList cells{name + (source ? " (ADL Times)" : " (MMIO)"), value,
                r.originalDisplayReached ? value : QString("—"), source ? mailbox : hexValue(offset, 4),
                refresh ? "17:0" : "31:24", r.hasReply ? hexValue(r.lastReply, source ? 8 : 4) : QString("—"),
                !r.hasReply ? "No payload" : decoded.error ? "Unconfirmed reply" : "Confirmed reply"};
            for (int col = 0; col < cells.size(); ++col) table_->setItem(int(i), col, new QTableWidgetItem(cells[col]));
        }
        context += " · " + name + " comparison " + QString::fromLatin1(adl_reset::comparison(s)).replace('_', ' ');
        if (refresh && s.adl.hasSelection) context += " · ADL Times formatter: 44 formatted rows, 41 stored labels";
    }
    context_->setText(context);
    status_->setText(s.adl.mmioSetTextObserved ? "The capture records the final text update." :
        refresh && s.adl.followingMmio.state != IntelAdlTimingMmio::Missing
            ? "The following E440 tXSDLL read is recorded. The final text update is unobserved." :
        s.version == adl_reset::Version && s.adl.followingMmio.state != IntelAdlTimingMmio::Missing
            ? "The sixth MMIO read is recorded. The final text update is unobserved." :
        s.adl.mmioCaptureTimedOut ? "The capture timed out in the completion poll. Earlier buffered values are shown." :
        "The final text update is unobserved. The buffer column shows values from the captured calls.");
}
void IntelMemoryPanel::present(const IntelMemorySnapshot &s) {
    capture_ = QByteArray::fromStdString(intelMemoryJson(s)); copy_->setEnabled(true); save_->setEnabled(true);
    if (s.adlMailbox) { presentAdlTimings(s); return; }
    if (s.adlMmioGroup) { presentAdlMmioRows(s); return; }
    table_->setColumnCount(6);
    table_->setHorizontalHeaderLabels({"Field","Value","Unit","Offset","Bits","Register (hex)"});
    const auto &fields = intelMemoryFields(s.version); table_->setRowCount(int(fields.size()));
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const auto &f = fields[i]; const auto &v = s.values[i]; std::uint64_t raw = 0;
        for (const auto &r : s.registers) if (r.offset == f.offset) raw = r.raw;
        auto unit = QString::fromLatin1(intelMemoryUnit(s,f));
        if (unit == "encoded") unit = "Encoded";
        if (unit == "MC_DCLK") unit = "MC DCLK";
        if (unit == "1024_DCLK") unit = "1024 DCLK";
        if (unit == "tREFI_count") unit = "tREFI count";
        const bool pinMask = unit == "odt_pin_mask";
        if (pinMask) unit = "ODT pin mask";
        const auto *temperature = intelMemoryTemperature(f,v);
        if (temperature) unit = "Stored category";
        const auto value = temperature ? QString("%1 / %2x refresh required").arg(temperature->label).arg(temperature->requiredRefreshMultiplier) :
            v.error == -ENODEV ? QString("Rank absent") : v.error == -ENODATA ? QString("Reserved code") :
            v.error ? QString("Not used") : pinMask ? hexValue(v.encoded,1) : QString::number(v.encoded);
        const QStringList values = {QString::fromLatin1(f.name),value,
            v.error ? "—" : unit,hexValue(f.offset,4),
            QString("%1:%2").arg(f.high).arg(f.low),hexValue(raw,8)};
        for (int col = 0; col < values.size(); ++col) table_->setItem(int(i),col,new QTableWidgetItem(values[col]));
    }
    context_->setText(QString("%1 · controller %2 / channel %3 · rank mask %4 · Gear2 %5 / Gear4 %6 · command-stretch encoding %7 · snapshot v%8")
        .arg(s.dramType ? "DDR5" : "DDR4").arg(s.target.controller).arg(s.target.channel).arg(hexValue(s.rankMask,1))
        .arg(s.gear2 ? "on" : "off").arg(s.gear4 ? "on" : "off").arg(s.commandStretch).arg(s.version));
    status_->setText((s.offline ? QString("Offline snapshot; capture origin unverified. ") : QString("Two matching register reads completed; the capture is not atomic. ")) +
        (s.noGear2Divide || s.noGear4Divide ? "Gear parameter overrides are active; tCK fields retain their register encoding. " : "Programmed timing values; units are shown per field. ") +
        (s.version == 1 ? "Legacy v1: RTL and power-down timings were not captured. " : "RTL uses QCLK; tCSL and tCSH use MC DCLK. ") +
        (s.version < 3 ? "Refresh policy, self-refresh and ZQ fields were not captured. " :
            "tREFIx9 uses 1024 DCLK; tZQCAL uses 2*tCK unless overridden. Self-refresh delays without documented units remain encoded. ") +
        (s.version < 4 ? "DDRIO low-power fields were not captured. " :
            "DDRIO flags permit power-mode indications; they do not report the current power state. ") +
        (s.version < 5 ? "ODT matrix and write-data delays were not captured. " :
            "Stored ODT masks select pins 3:0; matrix activation is unverified. DDR5 uses non-target ODT. "
            "Write-delay add/subtract counts use DCLK; the 1QCLK flag is a Gear2 option. No effective tCWL or IOL is derived. ") +
        (s.version < 6 ? "DDR4 temperature categories were not captured. " :
            "DDR4 MPR categories are stored values: freshness is unverified. Refresh requirements do not report the active rate. ") +
        "tWRPRE is the write-command-to-precharge interval. No settings were changed.");
}
bool IntelMemoryPanel::loadCapture(const QByteArray &bytes) {
    if (busy_) return false;
    clear(); const auto snapshot = parseIntelMemoryCapture(bytes.toStdString());
    if (snapshot.error || !snapshot.valid) { status_->setText("Invalid Intel memory snapshot: " + QString::fromStdString(snapshot.detail)); return false; }
    present(snapshot); return true;
}
void IntelMemoryPanel::read() {
    if (busy_) return;
    clear(); quint64 cpu = 0;
    if (!parseNumber(cpu_->text(),10,UINT32_MAX,cpu)) { status_->setText("Invalid logical CPU. No hardware access performed."); return; }
    IntelMemoryTarget target; target.cpu = unsigned(cpu); target.controller = unsigned(controller_->currentIndex()); target.channel = unsigned(channel_->currentIndex());
    const auto generation = generation_; busy_ = true; setEnabled(false); status_->setText("Reading the selected memory controller channel…");
    auto *watcher = new QFutureWatcher<IntelMemorySnapshot>(this);
    connect(watcher,&QFutureWatcher<IntelMemorySnapshot>::finished,this,[this,watcher,generation] {
        const auto result = watcher->result(); busy_ = false; setEnabled(true);
        if (generation != generation_) status_->setText("Target changed during the read; result discarded.");
        else if (result.error || !result.valid) status_->setText(QString("Read failed (%1). No timing result published.").arg(result.error));
        else present(result);
        watcher->deleteLater();
    });
    const auto access = access_; const auto cancelled = cancelled_;
    watcher->setFuture(QtConcurrent::run([access,cancelled,target] {
        IntelMemorySnapshot result;
        const auto error = access->transaction([&](HardwareSession &s) { result = readIntelMemory(s,target); return result.error; },10000,cancelled.get());
        if (error) result.error = error;
        return result;
    }));
}
