// SPDX-License-Identifier: GPL-2.0-only
#include "platformpanels.h"
#include "core/amd_smu.h"
#include "core/amd_curve.h"
#include "core/amd_topology.h"
#include "core/amd_granite_core_status.h"
#include "core/amd_granite_mapping.h"
#include "core/r4_x870e_a.h"
#include "core/r4_x870e_b.h"
#include "core/r7_x870e_d.h"
#include "core/board_panel.h"
#include "core/r5_w890_a.h"
#include "core/r6_w790_a.h"
#include "core/r6_z790_b.h"
#include "core/tr5_first_apply.h"
#include "core/spd.h"
#include "platform/linux_inventory.h"
#include "platform/linux_inventory_native.h"
#include "platform/system_info.h"
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDateTime>
#include <QFile>
#include <QFileDialog>
#include <QFontDatabase>
#include <QFormLayout>
#include <QFutureWatcher>
#include <QGridLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStandardItemModel>
#include <QTableWidget>
#include <QTabWidget>
#include <QTextDocument>
#include <QVBoxLayout>
#include <QtConcurrent>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <utility>

namespace {
QString failure(int error) {
    return QString("Failed (%1): %2").arg(error).arg(QString::fromLocal8Bit(std::strerror(-error)));
}
QString formatSmuVersion(std::uint32_t version) {
    return QString("%1.%2.%3").arg((version >> 16) & 0xffu)
        .arg((version >> 8) & 0xffu).arg(version & 0xffu);
}
QString hobLookupDetails(const std::vector<std::uint8_t> &bytes) {
    const auto lookups = octool::core::inspectGraniteHobLookups(bytes);
    return lookups.error ? QString() : "\n" + QString::fromStdString(octool::core::graniteHobLookupsSummary(lookups));
}
QLabel *description(const QString &text, QVBoxLayout *layout, QWidget *parent) {
    auto *label = new QLabel(text, parent); label->setWordWrap(true); label->setTextFormat(Qt::PlainText);
    layout->addWidget(label); return label;
}
QTableWidget *table(const QStringList &headers, QWidget *parent, QVBoxLayout *layout) {
    auto *t = new QTableWidget(0, headers.size(), parent); t->setHorizontalHeaderLabels(headers);
    t->setEditTriggers(QAbstractItemView::NoEditTriggers); t->verticalHeader()->hide();
    t->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    t->horizontalHeader()->setStretchLastSection(true); layout->addWidget(t, 1); return t;
}
void append(QTableWidget *t, const QStringList &cells) {
    const int row = t->rowCount(); t->insertRow(row);
    for (int col = 0; col < cells.size(); ++col) t->setItem(row, col, new QTableWidgetItem(cells[col]));
}
void copyButton(QWidget *parent, QHBoxLayout *buttons, QTableWidget *t, QLabel *status) {
    auto *copy = new QPushButton("Copy snapshot", parent); buttons->addWidget(copy);
    QObject::connect(copy, &QPushButton::clicked, parent, [t, status] {
        QString text = status->text()+"\n";
        for (int col = 0; col < t->columnCount(); ++col) text += t->horizontalHeaderItem(col)->text() + (col+1 == t->columnCount() ? "\n" : "\t");
        for (int row = 0; row < t->rowCount(); ++row)
            for (int col = 0; col < t->columnCount(); ++col) text += (t->item(row, col) ? t->item(row, col)->text() : "") + (col+1 == t->columnCount() ? "\n" : "\t");
        QApplication::clipboard()->setText(text);
    });
}
QLineEdit *edit(const char *name, const QString &value, QWidget *parent) {
    auto *e = new QLineEdit(value, parent); e->setObjectName(name); return e;
}
}
IntelControlsPanel::IntelControlsPanel(std::shared_ptr<HardwareAccess> access, QWidget *parent, unsigned cpu)
    : QWidget(parent), access_(std::move(access)), cancelled_(std::make_shared<std::atomic<bool>>(false)) {
    setObjectName("intelControls"); auto *layout = new QVBoxLayout(this);
    description("Intel Controls · package power limits and hardware performance requests\n"
        "HWP levels are performance indices, not MHz. BIOS locks and OS power management may restrict or overwrite changes. "
        "Package HWP edits change shared hints for the physical package containing the selected CPU; selection flags remain unchanged. "
        "Package and PECI rows are stored hints; selection flags are sampled separately. PECI override blocks the affected edit. "
        "HWP history records events since reset or clear; it does not show current performance. "
        "Maximum non-turbo ratio is a fixed platform value. Package events show current status and history since the last reset or clear. "
        "Energy counters wrap; joules are counter readings, not watts or lifetime totals. DRAM telemetry requires BIOS RAPL mode 0. "
        "PL4 is a peak power limit on 06_B7; zero is shown as raw configuration and cannot be requested. "
        "Core/cache, V/F points, turbo groups and Ring/LLC have separate tabs.", layout, this);
    auto *buttons = new QHBoxLayout; buttons->addWidget(new QLabel("Logical CPU", this));
    cpu_ = edit("intelCpu", QString::number(cpu), this); buttons->addWidget(cpu_);
    auto *read = new QPushButton("Read once", this); read->setObjectName("intelRead"); buttons->addWidget(read);
    layout->addLayout(buttons);
    table_ = table({"Control", "Value", "Unit", "MSR", "Raw (hex)", "State"}, this, layout); table_->setObjectName("intelTable");
    auto *modify = new QHBoxLayout; field_ = new QComboBox(this); field_->setObjectName("intelField"); modify->addWidget(field_, 2);
    value_ = edit("intelValue", "", this); value_->setPlaceholderText("New value"); modify->addWidget(value_);
    auto *write = new QPushButton("Apply selected…", this); write->setObjectName("intelApply"); modify->addWidget(write); layout->addLayout(modify);
    status_ = description("Ready. Read a snapshot before changing a control.", layout, this); status_->setObjectName("intelStatus");
    copyButton(this, buttons, table_, status_);
    connect(cpu_, &QLineEdit::textChanged, this, [this] { invalidate(); status_->setText("CPU changed. Read again."); });
    connect(read, &QPushButton::clicked, this, [this] { refresh(); });
    connect(write, &QPushButton::clicked, this, [this] { apply(); });
}
IntelControlsPanel::~IntelControlsPanel() { cancelled_->store(true); }
void IntelControlsPanel::invalidate() { ++revision_; snapshot_ = {}; table_->setRowCount(0); field_->clear(); value_->clear(); }
void IntelControlsPanel::present(const octool::core::IntelSnapshot &snapshot) {
    invalidate(); snapshot_ = snapshot;
    for (const auto &r : snapshot.readings) {
        QString value=r.decoded ? QString::number(r.value, 'g', 12) : "—";
        if (r.decoded && r.msr==0x1b1 && r.unit=="0 / 1")
            value=QString::fromStdString(r.name).endsWith(" history") ? (r.value?"Recorded":"Not recorded") : (r.value?"Active":"Inactive");
        if (r.decoded && r.msr==0x777 && r.unit=="0 / 1") value=r.value?"Recorded":"Not recorded";
        append(table_, {QString::fromStdString(r.name), value, QString::fromStdString(r.unit),
            hexValue(r.msr, 4), r.error ? "—" : hexValue(r.raw, 8), r.error ? failure(r.error) : r.editable && !snapshot.error ? "Editable" : "Read only / locked"});
        if (r.editable && !snapshot.error) field_->addItem(QString::fromStdString(r.name)+" ("+QString::fromStdString(r.unit)+")", int(r.field));
    }
    const auto &id = snapshot.identity;
    status_->setText(snapshot.error ? failure(snapshot.error) : QString("CPU %1 · family %2h / model %3h / stepping %4 · %5. %6")
        .arg(snapshot.cpu).arg(id.family, 0, 16).arg(id.model, 0, 16).arg(id.stepping)
        .arg(QDateTime::currentDateTime().toString(Qt::ISODate))
        .arg(snapshot.rapl ? "RAPL profile recognized." : "No verified RAPL profile for this CPU; no package limit access."));
}
void IntelControlsPanel::refresh() {
    invalidate();
    quint64 cpu = 0; if (!parseNumber(cpu_->text(), 10, UINT32_MAX, cpu)) { status_->setText("Invalid logical CPU."); return; }
    setEnabled(false); status_->setText("Reading controls…"); const auto revision=revision_;
    auto *watcher = new QFutureWatcher<octool::core::IntelSnapshot>(this);
    connect(watcher, &QFutureWatcher<octool::core::IntelSnapshot>::finished, this, [this, watcher, revision] {
        if (revision==revision_) present(watcher->result());
        else { invalidate(); status_->setText("CPU changed during the read; result discarded. Read again."); }
        setEnabled(true); watcher->deleteLater();
    });
    auto access = access_; auto cancelled = cancelled_;
    watcher->setFuture(QtConcurrent::run([access, cancelled, cpu] {
        octool::core::IntelSnapshot result;
        const int e = access->transaction([&](octool::core::HardwareSession &s) { result = octool::core::readIntelControls(s, unsigned(cpu)); return result.error; }, 10000, cancelled.get());
        if (e) result.error = e;
        return result;
    }));
}
void IntelControlsPanel::apply() {
    bool ok = false; const double value = value_->text().toDouble(&ok);
    if (!ok || field_->currentIndex() < 0) { status_->setText("Read a snapshot and enter a valid value."); return; }
    const auto field = octool::core::IntelField(field_->currentData().toInt()); const auto snapshot = snapshot_;
    const auto preparedRevision=revision_;
    QString confirmation=QString("CPU %1: set %2 to %3?\nPower and time values round down to the register encoding. An HWP window of 0 lets hardware choose. A fresh comparison precedes the write.")
        .arg(snapshot.cpu).arg(field_->currentText()).arg(value, 0, 'g', 12);
    if (octool::core::isIntelHwpPackageField(field)) confirmation += "\nThis changes a shared package hint and can affect other logical CPUs using package control. The value is checked against the selected CPU's capabilities; selection flags are preserved.";
    if (QMessageBox::question(this, "Apply Intel control", confirmation, QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Yes) return;
    if (preparedRevision!=revision_) { status_->setText("CPU changed. Read again before applying a control."); return; }
    invalidate(); setEnabled(false); status_->setText("Checking, applying and reading back…"); const auto revision=revision_;
    auto *watcher = new QFutureWatcher<octool::core::IntelControlUpdate>(this);
    connect(watcher, &QFutureWatcher<octool::core::IntelControlUpdate>::finished, this, [this, watcher, revision, snapshot] {
        const auto r = watcher->result(); setEnabled(true);
        if (revision!=revision_) {
            invalidate(); status_->setText(QString("CPU changed during the operation for CPU %1; result discarded. ").arg(snapshot.cpu)+
                (r.writeAttempted?"A settings write was attempted. Read the original CPU again.":"No settings write was attempted."));
        } else if (!r.error && r.verified) {
            present(r.after);
            status_->setText(QString("CPU %1: %2 Full register readback verified; configured value %3. OS power management may later change it.")
                .arg(r.after.cpu).arg(r.unchanged ? "Already set; no write needed." : "Applied.")
                .arg(r.readbackValue, 0, 'g', 12));
        } else {
            invalidate();
            status_->setText(failure(r.error ? r.error : -EIO) + " Read a new snapshot." +
                (r.writeAttempted ? " The write may have taken effect; readback was not verified. No retry or rollback was attempted." : " No write was attempted."));
        }
        watcher->deleteLater();
    });
    auto access = access_; auto cancelled = cancelled_;
    watcher->setFuture(QtConcurrent::run([access, cancelled, snapshot, field, value] {
        octool::core::IntelControlUpdate result;
        const int e = access->transaction([&](octool::core::HardwareSession &s) { result = octool::core::applyIntelControl(s, snapshot, field, value); return result.error; }, 10000, cancelled.get());
        if (e) result.error = e;
        return result;
    }));
}
AmdTuningPanel::AmdTuningPanel(std::shared_ptr<HardwareAccess> access, QWidget *parent, unsigned cpu)
    : QWidget(parent), access_(std::move(access)), cancelled_(std::make_shared<std::atomic<bool>>(false)) {
    setObjectName("amdTuning"); auto *layout = new QVBoxLayout(this);
    description("AMD tuning · firmware commands and per-core / CCD curve controls\n"
        "Probe checks CPU family and the selected PCI device without sending a command. "
        "Arguments are firmware encodings in hex; physical units and board-specific presets are still being verified. "
        "Shimada control names come from the original program, with no target-machine validation yet.", layout, this);
    auto *form = new QFormLayout;
    cpu_ = edit("smuCpu", QString::number(cpu), this); form->addRow("Logical CPU (decimal)", cpu_);
    auto *bdf = new QHBoxLayout; bus_ = edit("smuBus", "00", this); device_ = edit("smuDevice", "00", this); function_ = edit("smuFunction", "0", this);
    for (auto *e : {bus_, device_, function_}) bdf->addWidget(e);
    form->addRow("PCI domain 0000 · bus / device / function (hex)", bdf);
    profile_ = new QComboBox(this); profile_->setObjectName("smuProfile");
    profile_->addItem("Shimada · AMD 1022:153a", int(octool::core::SmuProfile::Shimada));
    profile_->addItem("Phoenix · AMD 1022:14e8 · query only", int(octool::core::SmuProfile::Phoenix));
    profile_->addItem("GPT · AMD 1022:1122 · query only", int(octool::core::SmuProfile::Gpt));
    profile_->addItem("Granite Ridge · PBO · SMU 98.84.0 (read-only 98.87.0)", int(octool::core::SmuProfile::GraniteRidge));
    form->addRow("Platform", profile_);
    command_ = new QComboBox(this); command_->setObjectName("smuCommand");
    auto commands = [this] {
        command_->clear();
        if (profile_->currentData().toInt() == int(octool::core::SmuProfile::GraniteRidge)) {
            command_->addItem("Get SMU version (02 · read-only)", 2);
            command_->addItem("Test message (01 · read-only)", 1);
            command_->addItem("Get PM table version (05 · read-only)", 5);
            return;
        }
        command_->addItem("Get SMU version (02)", 2); command_->addItem("Test message (01)", 1);
        if (profile_->currentData().toInt() != int(octool::core::SmuProfile::Shimada)) return;
        const std::pair<const char *, int> list[] = {{"Enable OC",0x24},{"Disable OC",0x25},{"All-core frequency",0x26},
            {"Per-core frequency",0x27},{"OC VID",0x28},{"Boost limit frequency",0x29},{"All-core boost limit",0x2b},
            {"OC capability",0x2c},{"FIT scalar",0x2f},{"Per-core PSM margin",0x35},{"All-core PSM margin",0x36},
            {"CPPC supported registers",0x39},{"CPPC nominal frequency",0x3a},{"TDC limit",0x3c},{"EDC limit",0x3d},
            {"PPT limit",0x3e},{"TjMax",0x3f},{"CPPC lowest frequency",0x40}};
        for (const auto &c : list) command_->addItem(QString::fromLatin1(c.first)+" ("+QString::number(c.second,16)+")", c.second);
    };
    commands(); connect(profile_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, commands);
    form->addRow("Command", command_);
    auto *frequency = new QHBoxLayout;
    auto *ccd = edit("smuCcd", "0", this), *core = edit("smuCore", "0", this), *mhz = edit("smuMhz", "", this);
    const std::pair<const char *, QLineEdit *> freqItems[] = {
        {"CCD", ccd}, {"Core in CCD", core}, {"MHz", mhz}
    };
    for (const auto &item : freqItems) {
        frequency->addWidget(new QLabel(item.first,this)); frequency->addWidget(item.second);
    }
    auto *encode = new QPushButton("Prepare frequency",this); encode->setObjectName("smuEncodeFrequency"); frequency->addWidget(encode);
    form->addRow("Shimada frequency (decimal firmware indices)",frequency);
    auto *curve = new QHBoxLayout;
    curveCcd_ = edit("curveCcd", "", this); curveCore_ = edit("curveCore", "", this);
    curveCcd_->setPlaceholderText("CCD 0..15"); curveCore_->setPlaceholderText("Cores: 0 or 0,2,7");
    curve->addWidget(curveCcd_); curve->addWidget(curveCore_);
    auto *readCurveButton = new QPushButton("Read curve", this); readCurveButton->setObjectName("curveRead");
    curve->addWidget(readCurveButton);
    form->addRow("Shimada curve (decimal firmware indices)", curve);
    connect(readCurveButton, &QPushButton::clicked, this, [this] { readCurve(); });
    auto *curveEdit = new QHBoxLayout;
    curveMargin_ = edit("curveMargin", "", this); curveMargin_->setPlaceholderText("CO count -50..50");
    curveEdit->addWidget(curveMargin_);
    auto *applyCurveButton = new QPushButton("Apply curve to selected cores…", this); applyCurveButton->setObjectName("curveApply");
    curveEdit->addWidget(applyCurveButton); form->addRow("Read selected cores first · counts, not mV", curveEdit);
    connect(applyCurveButton, &QPushButton::clicked, this, [this] { applyCurve(); });
    auto *allCurve = new QHBoxLayout;
    allCurveMargin_ = edit("allCurveMargin", "", this); allCurveMargin_->setPlaceholderText("CO count -50..50");
    connect(profile_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this] {
        allCurveMargin_->setPlaceholderText(profile_->currentData().toInt() == int(octool::core::SmuProfile::GraniteRidge) ?
            "CO count -50..30" : "CO count -50..50");
    });
    allCurve->addWidget(allCurveMargin_);
    auto *readAllCurveCaps = new QPushButton("Read capability", this); readAllCurveCaps->setObjectName("allCurveCapsRead"); allCurve->addWidget(readAllCurveCaps);
    allCurveApply_ = new QPushButton("Apply curve to all cores…", this); allCurveApply_->setObjectName("allCurveApply"); allCurve->addWidget(allCurveApply_);
    form->addRow("All-core curve · Shimada / Granite · acknowledgement only", allCurve);
    connect(readAllCurveCaps, &QPushButton::clicked, this, [this] { readPboCapabilities(); });
    connect(allCurveApply_, &QPushButton::clicked, this, [this] { applyAllCoreCurve(); });
    auto *query = new QHBoxLayout;
    pboQuery_ = new QComboBox(this); pboQuery_->setObjectName("pboQuery");
    pboQuery_->addItem("LN2 mode",int(octool::core::AmdPboQuery::Ln2Mode));
    pboQuery_->addItem("Per-core performance word",int(octool::core::AmdPboQuery::CorePerformance)); query->addWidget(pboQuery_);
    pboQueryIndex_ = edit("pboQueryIndex","",this); pboQueryIndex_->setPlaceholderText("Firmware index 0..127");
    pboQueryIndex_->setEnabled(false); query->addWidget(pboQueryIndex_);
    auto *readQuery = new QPushButton("Read firmware state",this); readQuery->setObjectName("pboQueryRead"); query->addWidget(readQuery);
    form->addRow("Shimada firmware query",query);
    connect(readQuery,&QPushButton::clicked,this,[this] { readPboQuery(); });
    connect(pboQuery_,QOverload<int>::of(&QComboBox::currentIndexChanged),this,[this] {
        pboQueryIndex_->setEnabled(pboQuery_->currentData().toInt()==int(octool::core::AmdPboQuery::CorePerformance));
        invalidateCurve(); status_->setText("Query changed. Read firmware state again.");
    });
    auto *power = new QHBoxLayout;
    powerAdjustment_ = edit("powerAdjustmentCounts","",this);
    powerAdjustment_->setPlaceholderText("Firmware counts -10..5; units unverified"); power->addWidget(powerAdjustment_);
    auto *readPower = new QPushButton("Read adjustment",this); readPower->setObjectName("powerAdjustmentRead"); power->addWidget(readPower);
    auto *applyPower = new QPushButton("Apply adjustment…",this); applyPower->setObjectName("powerAdjustmentApply"); power->addWidget(applyPower);
    form->addRow("Shared power adjustment · SMU 115.46.0",power);
    connect(readPower,&QPushButton::clicked,this,[this] { readPowerAdjustment(); });
    connect(applyPower,&QPushButton::clicked,this,[this] { applyPowerAdjustment(); });
    auto *scalar = new QHBoxLayout;
    pboScalar_ = edit("pboScalar", "", this); pboScalar_->setPlaceholderText("Integer multiplier 1..10");
    scalar->addWidget(pboScalar_);
    auto *readScalar = new QPushButton("Read scalar", this); readScalar->setObjectName("pboScalarRead"); scalar->addWidget(readScalar);
    pboScalarApply_ = new QPushButton("Apply scalar…", this); pboScalarApply_->setObjectName("pboScalarApply"); scalar->addWidget(pboScalarApply_);
    form->addRow("PBO scalar · Shimada / Granite 98.84.0 (98.87.0 read-only)", scalar);
    connect(readScalar, &QPushButton::clicked, this, [this] { readPboScalar(); });
    connect(pboScalarApply_, &QPushButton::clicked, this, [this] { applyPboScalar(); });
    auto *readShaper = new QPushButton("Read saved Curve Shaper offsets", this); readShaper->setObjectName("pboShaperRead");
    readShaper->setToolTip("Read 15 signed count offsets. Frequency and temperature anchors and combined applied counts remain unverified.");
    form->addRow("Curve Shaper · Granite 98.84.0 (98.87.0 read-only) · saved offsets", readShaper);
    connect(readShaper, &QPushButton::clicked, this, [this] { readCurveShaper(); });
    auto *shaperEdit=new QHBoxLayout;
    shaperTier_=new QComboBox(this);shaperTier_->setObjectName("pboShaperTier");shaperTier_->addItem("Select frequency tier",-1);
    for(int tier=0;tier<5;++tier)shaperTier_->addItem(QString("Firmware tier %1").arg(tier),tier);
    shaperEdit->addWidget(shaperTier_);
    for(unsigned point=0;point<3;++point) {
        shaperCounts_[point]=edit(qPrintable(QString("pboShaperCount%1").arg(point)),"",this);
        shaperCounts_[point]->setPlaceholderText(QString("Point %1: -50..30 counts").arg(point));shaperEdit->addWidget(shaperCounts_[point]);
    }
    shaperApply_=new QPushButton("Apply saved offsets…",this);shaperApply_->setObjectName("pboShaperApply");shaperEdit->addWidget(shaperApply_);
    form->addRow("Read full Shaper table first · one tier",shaperEdit);
    auto *offlineShaper = new QHBoxLayout;
    shaperFormat_ = new QComboBox(this);
    shaperFormat_->setObjectName("pboShaperFileFormat");
    shaperFormat_->setAccessibleName("Shaper file format");
    shaperFormat_->setToolTip("For SMU local memory, file byte zero must correspond to SMU local address zero.");
    shaperFormat_->addItem("Configuration / save area", false);
    shaperFormat_->addItem("SMU local memory (base 0)", true);
    offlineShaper->addWidget(shaperFormat_);
    auto *previewShaper = new QPushButton("Open Shaper file…", this);
    previewShaper->setObjectName("pboShaperPreview");
    offlineShaper->addWidget(previewShaper);
    auto *compareShaper = new QPushButton("Compare with MP5 table…", this);
    compareShaper->setObjectName("pboShaperMp5Compare");
    offlineShaper->addWidget(compareShaper);
    auto *compareHost = new QPushButton("Compare with host configuration…", this);
    compareHost->setObjectName("pboShaperHostCompare");
    compareHost->setEnabled(false);
    offlineShaper->addWidget(compareHost);
    connect(shaperFormat_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this, compareHost] {
        compareHost->setEnabled(shaperFormat_->currentData().toBool());
    });
    form->addRow("Granite 98.84.0 · offline preview", offlineShaper);
    auto chooseShaperFile = [this] {
        const QString title = shaperFormat_->currentData().toBool() ? "Open Granite SMU local memory starting at address zero" :
            "Open Granite Shaper configuration or SMU save area";
        return QFileDialog::getOpenFileName(this, title, QString(), "Shaper files (*.bin);;All files (*)");
    };
    connect(previewShaper, &QPushButton::clicked, this, [this, chooseShaperFile] {
        const auto path = chooseShaperFile();
        if (!path.isEmpty()) loadShaperConfiguration(path);
    });
    connect(compareShaper, &QPushButton::clicked, this, [this, chooseShaperFile] {
        const auto path = chooseShaperFile();
        if (path.isEmpty()) return;
        const auto mp5Path = QFileDialog::getOpenFileName(this, "Open 60-byte Granite MP5 receiver table",
            QString(), "MP5 receiver table (*.bin);;All files (*)");
        if (!mp5Path.isEmpty()) loadShaperConfiguration(path, mp5Path);
    });
    connect(compareHost, &QPushButton::clicked, this, [this, chooseShaperFile] {
        const auto smuPath = chooseShaperFile();
        if (smuPath.isEmpty()) return;
        const auto hostPath = QFileDialog::getOpenFileName(this, "Open Granite host upload or DXE configuration",
            QString(), "Shaper files (*.bin);;All files (*)");
        if (!hostPath.isEmpty()) loadShaperConfiguration(smuPath, QString(), hostPath);
    });
    connect(shaperApply_,&QPushButton::clicked,this,[this]{applyCurveShaper();});
    auto *fmax = new QHBoxLayout;
    pboFmax_ = edit("pboFmax", "", this); pboFmax_->setPlaceholderText("Requested ceiling in MHz"); fmax->addWidget(pboFmax_);
    auto *readFmax = new QPushButton("Read Fmax", this); readFmax->setObjectName("pboFmaxRead"); fmax->addWidget(readFmax);
    pboFmaxApply_ = new QPushButton("Apply Fmax…", this); pboFmaxApply_->setObjectName("pboFmaxApply"); fmax->addWidget(pboFmaxApply_);
    form->addRow("Fmax · Shimada / Granite Ridge", fmax);
    connect(readFmax, &QPushButton::clicked, this, [this] { readPboFmax(); });
    connect(pboFmaxApply_, &QPushButton::clicked, this, [this] { applyPboFmax(); });
    auto *limits = new QHBoxLayout;
    pboLimit_ = new QComboBox(this); pboLimit_->setObjectName("pboLimit");
    pboLimit_->addItem("PPT (W)", int(octool::core::AmdPboLimit::Ppt));
    pboLimit_->addItem("TDC (A)", int(octool::core::AmdPboLimit::Tdc));
    pboLimit_->addItem("EDC (A)", int(octool::core::AmdPboLimit::Edc));
    pboLimit_->addItem("Temperature (°C)", int(octool::core::AmdPboLimit::Temperature));
    limits->addWidget(pboLimit_);
    pboLimitValue_ = edit("pboLimitValue", "", this); pboLimitValue_->setPlaceholderText("Integer 1..2000 W"); limits->addWidget(pboLimitValue_);
    auto *caps = new QPushButton("Read PBO capability", this); caps->setObjectName("pboCapsRead"); limits->addWidget(caps);
    connect(caps, &QPushButton::clicked, this, [this] { readPboCapabilities(); });
    pboLimitApply_ = new QPushButton("Apply limit…", this); pboLimitApply_->setObjectName("pboLimitApply"); limits->addWidget(pboLimitApply_);
    form->addRow("PBO limits · Shimada / Granite 98.84.0 (98.87.0 read-only)", limits);
    connect(pboLimit_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this] {
        const auto kind = octool::core::AmdPboLimit(pboLimit_->currentData().toInt());
        pboLimitValue_->clear();
        pboLimitValue_->setPlaceholderText(QString("Integer 1..%1 %2").arg(octool::core::amdPboLimitMaximum(kind)).arg(octool::core::amdPboLimitUnit(kind)));
    });
    connect(pboLimitApply_, &QPushButton::clicked, this, [this] { applyPboLimit(); });
    auto *ocMode = new QHBoxLayout;
    ocMode_ = new QComboBox(this); ocMode_->setObjectName("ocMode");
    ocMode_->addItem("Disabled",0); ocMode_->addItem("Enabled",1); ocMode->addWidget(ocMode_);
    auto *ocRead = new QPushButton("Read OC capability",this); ocRead->setObjectName("ocCapsRead"); ocMode->addWidget(ocRead);
    ocModeApply_ = new QPushButton("Apply mode…",this); ocModeApply_->setObjectName("ocModeApply"); ocMode->addWidget(ocModeApply_);
    form->addRow("Requested manual OC mode · read first",ocMode);
    connect(ocRead,&QPushButton::clicked,this,[this]{readPboCapabilities();});
    connect(ocModeApply_,&QPushButton::clicked,this,[this]{applyOcMode();});
    auto *ocFrequency = new QHBoxLayout;
    ocFrequencyScope_ = new QComboBox(this); ocFrequencyScope_->setObjectName("ocFrequencyScope");
    ocFrequencyScope_->addItem("One firmware core",int(octool::core::AmdOcFrequencyScope::Core));
    ocFrequencyScope_->addItem("All cores",int(octool::core::AmdOcFrequencyScope::AllCores));
    ocFrequencyScope_->addItem("Selected cores in CCD",int(octool::core::AmdOcFrequencyScope::Cores)); ocFrequency->addWidget(ocFrequencyScope_);
    ocCcd_=edit("ocCcd","",this); ocCcd_->setPlaceholderText("CCD 0..15"); ocFrequency->addWidget(ocCcd_);
    ocCore_=edit("ocCore","",this); ocCore_->setPlaceholderText("Core 0..7"); ocFrequency->addWidget(ocCore_);
    ocMHz_=edit("ocMHz","",this); ocMHz_->setPlaceholderText("MHz"); ocFrequency->addWidget(ocMHz_);
    auto *ocFrequencyApply=new QPushButton("Apply frequency…",this); ocFrequencyApply->setObjectName("ocFrequencyApply"); ocFrequency->addWidget(ocFrequencyApply);
    form->addRow("Manual OC frequency · mode must be enabled",ocFrequency);
    connect(ocFrequencyScope_,QOverload<int>::of(&QComboBox::currentIndexChanged),this,[this]{
        const auto scope=octool::core::AmdOcFrequencyScope(ocFrequencyScope_->currentData().toInt());
        const bool indexed=scope!=octool::core::AmdOcFrequencyScope::AllCores;
        ocCore_->clear();if(!indexed)ocCcd_->clear();
        ocCore_->setPlaceholderText(scope==octool::core::AmdOcFrequencyScope::Cores?"Cores: 0,2,7":"Core 0..7");
        ocCcd_->setEnabled(indexed);ocCore_->setEnabled(indexed);
    });
    connect(ocFrequencyApply,&QPushButton::clicked,this,[this]{applyOcFrequency();});
    auto *rails = new QHBoxLayout;
    auto *rail0 = edit("pboRail0", "", this); rail0->setPlaceholderText("Rail 0 mV"); rails->addWidget(rail0);
    auto *rail1 = edit("pboRail1", "", this); rail1->setPlaceholderText("Rail 1 mV"); rails->addWidget(rail1);
    auto *encodeRails = new QPushButton("Preview encoding", this); encodeRails->setObjectName("pboRailsEncode"); rails->addWidget(encodeRails);
    form->addRow("Legacy rails · offline preview only", rails);
    connect(encodeRails, &QPushButton::clicked, this, [this, rail0, rail1] {
        quint64 a = 0, b = 0;
        if (!parseNumber(rail0->text(), 10, 2800, a) || !parseNumber(rail1->text(), 10, 2800, b)) {
            status_->setText("Enter both rail inputs. Nonzero values require 250..2800 mV in 5 mV steps; zero mirrors the other rail. Encoding only."); return;
        }
        const auto r = octool::core::encodeLegacyAmdPboRails(unsigned(a), unsigned(b));
        if (r.error) { status_->setText("Invalid rail encoding: use zero or 250..2800 mV in exact 5 mV steps. These are encoding limits, not recommended voltages."); return; }
        invalidateCurve();
        append(table_, {"Rail encoding", r.empty ? "Both zero: no command" : hexValue(r.argument, 4)});
        append(table_, {"Effective inputs (mV)", QString("%1 / %2").arg(r.rail0Millivolts).arg(r.rail1Millivolts)});
        append(table_, {"Zero input mirrored", r.mirrored ? "Yes" : "No"});
        status_->setText("Offline preview. No hardware access. Physical rail mapping and the dual-rail setting protocol remain unverified; sending is unavailable.");
    });
    auto *args = new QHBoxLayout;
    for (unsigned i = 0; i < 6; ++i) { args_[i] = edit(qPrintable(QString("smuArg%1").arg(i)), "0", this); args_[i]->setPlaceholderText(QString("Arg%1").arg(i)); args->addWidget(args_[i]); }
    form->addRow("Arg0 … Arg5 (32-bit hex)", args); layout->addLayout(form);
    auto *buttons = new QHBoxLayout;
    auto *probe = new QPushButton("Probe", this); probe->setObjectName("smuProbe"); buttons->addWidget(probe);
    auto *readOnly = new QPushButton("Read (read-only)", this); readOnly->setObjectName("smuRead"); buttons->addWidget(readOnly);
    auto *send = new QPushButton("Send command…", this); send->setObjectName("smuSend"); buttons->addWidget(send);
    layout->addLayout(buttons);
    auto updateSmuButtons = [this, probe, readOnly, send] {
        const auto profile = octool::core::SmuProfile(profile_->currentData().toInt());
        const bool bios = profile != octool::core::SmuProfile::GraniteRidge;
        probe->setEnabled(true);
        send->setEnabled(bios);
        const bool hasCmd = command_->currentIndex() >= 0;
        readOnly->setEnabled(hasCmd && octool::core::allowedSmuReadMessage(profile, command_->currentData().toUInt()));
    };
    updateSmuButtons();
    connect(profile_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, updateSmuButtons);
    connect(command_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, updateSmuButtons);
    auto *topology = new QPushButton("Read CPU topology",this); topology->setObjectName("smuTopology"); buttons->addWidget(topology);
    connect(topology,&QPushButton::clicked,this,[this] { readTopology(); });
    auto *topologyL3 = new QCheckBox("Include L3 cache",this); topologyL3->setObjectName("smuTopologyL3");
    topologyL3->setToolTip("Read the selected CPU's L3 capacity and cache sharing ID to distinguish CCDs. PM slot numbering remains separate.");
    buttons->addWidget(topologyL3);
    auto *catalogButtons=new QHBoxLayout;
    auto *catalog=new QPushButton("Read all available CPU topology",this); catalog->setObjectName("smuTopologyCatalog");
    catalog->setToolTip("Read CPUs allowed to this process, preserving OS and APIC IDs. Include L3 cache to compare CCD capacities.");
    catalogButtons->addWidget(catalog);
    topologyInstance_=edit("smuTopologyInstance",QString(),this);
    topologyInstance_->setAccessibleName("APOB instance");
    topologyInstance_->setPlaceholderText("APOB instance");
    topologyInstance_->setToolTip("Optional raw 32-bit APOB instance in decimal or 0x hexadecimal. Leave blank to open a file with one topology record.");
    topologyInstance_->setMaximumWidth(145);
    catalogButtons->addWidget(topologyInstance_);
    auto *record=new QPushButton("Open firmware topology file…",this); record->setObjectName("smuTopologyRecord");
    catalogButtons->addWidget(record);
    auto *descriptor = new QPushButton("Compare APOB descriptor HOB…", this);
    descriptor->setObjectName("smuTopologyDescriptor");
    catalogButtons->addWidget(descriptor);
    auto *compare=new QPushButton("Compare file with OS CPUs",this); compare->setObjectName("smuTopologyCompare");
    compare->setEnabled(false);
    compare->setToolTip("Open an APOB file first. Compare its reference APIC candidates with available OS CPUs using CPUID. Does not bind PM slots or prepare settings.");
    catalogButtons->addWidget(compare); catalogButtons->addStretch(); layout->addLayout(catalogButtons);
    connect(topologyInstance_,&QLineEdit::textChanged,this,[this,compare] {
        if(topologyRecord_.empty()) return;
        topologyRecord_.clear();
        compare->setEnabled(false);
        invalidateCurve();
        status_->setText("APOB instance changed. Reopen the topology file to use this selection.");
    });
    connect(compare,&QPushButton::clicked,this,[this] { compareTopologyRecord(); });
    connect(record,&QPushButton::clicked,this,[this] {
        const auto path=QFileDialog::getOpenFileName(this,"Open APOB record or container",QString(),"Binary files (*.bin);;All files (*)");
        if(!path.isEmpty()) loadTopologyRecord(path);
    });
    connect(descriptor, &QPushButton::clicked, this, [this] {
        const auto list = QFileDialog::getOpenFileName(this, "Open APOB descriptor HOB list", {}, "HOB lists (*.hoblist *.bin);;All files (*)");
        if (list.isEmpty()) return;
        const auto path = QFileDialog::getOpenFileName(this, "Open captured APOB container", {}, "APOB containers (*.apob *.bin);;All files (*)");
        if (!path.isEmpty()) loadTopologyRecord(path, list);
    });
    connect(catalog,&QPushButton::clicked,this,[this] { readTopologyCatalog(); });
    auto *coreStatusRow = new QHBoxLayout;
    auto *coreStatus = new QPushButton("Open firmware core status…", this);
    coreStatus->setObjectName("smuCoreStatusOpen");
    coreStatusInput_ = new QComboBox(this);
    coreStatusInput_->setObjectName("smuCoreStatusInput");
    coreStatusInput_->setAccessibleName("Core status input format");
    coreStatusInput_->addItem("Single HOB", false);
    coreStatusInput_->addItem("HOB list", true);
    coreStatusPmVersion_ = new QComboBox(this);
    coreStatusPmVersion_->setObjectName("smuCoreStatusPmVersion");
    coreStatusPmVersion_->setAccessibleName("Core status PM format");
    coreStatusPmVersion_->setToolTip("Select a PM version to show reference storage slots from the imported HOB.");
    coreStatusPmVersion_->addItem("HOB only", 0u);
    coreStatusPmVersion_->addItem("PM 0x620105", 0x620105u);
    coreStatusPmVersion_->addItem("PM 0x620205", 0x620205u);
    auto *openPmRow = new QPushButton("Compare HOB and PM table…", this);
    openPmRow->setObjectName("smuCoreStatusPmFile");
    coreStatusPmRowType_ = new QComboBox(this);
    coreStatusPmRowType_->setObjectName("smuCoreStatusPmRowType");
    coreStatusPmRowType_->setAccessibleName("PM row type");
    coreStatusPmRowType_->addItem("Per core", false);
    coreStatusPmRowType_->addItem("Per firmware target", true);
    coreStatusPmRowType_->setEnabled(false);
    coreStatusPmRow_ = new QSpinBox(this);
    coreStatusPmRow_->setObjectName("smuCoreStatusPmRow");
    coreStatusPmRow_->setAccessibleName("PM row index");
    coreStatusPmRow_->setPrefix("PM row ");
    coreStatusPmRow_->setRange(0, int(octool::core::GraniteHobPmRowCount) - 1);
    openPmRow->setEnabled(false);
    coreStatusPmRow_->setEnabled(false);
    coreStatusRow->addWidget(coreStatus);
    coreStatusRow->addWidget(coreStatusInput_);
    coreStatusRow->addWidget(coreStatusPmVersion_);
    coreStatusRow->addWidget(coreStatusPmRowType_);
    coreStatusRow->addWidget(coreStatusPmRow_);
    coreStatusRow->addWidget(openPmRow);
    coreStatusRow->addStretch();
    layout->addLayout(coreStatusRow);
    const auto selectHob = [this] {
        return coreStatusInput_->currentData().toBool()
            ? QFileDialog::getOpenFileName(this, "Open firmware HOB list", {}, "HOB lists (*.hoblist *.bin);;All files (*)")
            : QFileDialog::getOpenFileName(this, "Open reference core-status GUID HOB", {}, "Core-status records (*.hob *.bin);;All files (*)");
    };
    connect(coreStatus, &QPushButton::clicked, this, [this, selectHob] {
        const auto path = selectHob();
        if (!path.isEmpty()) loadCoreStatusRecord(path);
    });
    connect(openPmRow, &QPushButton::clicked, this, [this, selectHob] {
        const auto hob = selectHob();
        if (hob.isEmpty()) return;
        const auto pm = QFileDialog::getOpenFileName(this, "Open captured PM table", {}, "PM tables (*.pm *.bin);;All files (*)");
        if (!pm.isEmpty()) loadCoreStatusRecord(hob, pm);
    });
    table_ = table({"Item", "Result"}, this, layout); table_->setObjectName("smuTable");
    status_ = description("Ready. No hardware access has been performed.", layout, this); status_->setObjectName("smuStatus");
    copyButton(this, buttons, table_, status_);
    connect(shaperFormat_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this] {
        if (shaperSummary_.isEmpty() || !table_->rowCount()) return;
        const bool showingShaperSummary = status_->text() == shaperSummary_;
        invalidateCurve();
        if (showingShaperSummary) status_->setText("Shaper file format changed. Reopen the Shaper file.");
    });
    const auto resetCoreStatus = [this] {
        if (coreStatusSummary_.isEmpty()) return;
        const bool showingCoreStatusSummary = status_->text() == coreStatusSummary_;
        invalidateCurve();
        if (showingCoreStatusSummary) status_->setText("Format changed. Reopen the core-status file.");
    };
    connect(coreStatusInput_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, resetCoreStatus);
    connect(coreStatusPmVersion_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this, openPmRow, resetCoreStatus] {
        const bool hasVersion = coreStatusPmVersion_->currentData().toUInt() != 0;
        openPmRow->setEnabled(hasVersion);
        coreStatusPmRowType_->setEnabled(hasVersion);
        coreStatusPmRow_->setEnabled(hasVersion);
        resetCoreStatus();
    });
    connect(coreStatusPmRow_, QOverload<int>::of(&QSpinBox::valueChanged), this, [this] {
        if (!coreStatusPmBytes_.empty() && !coreStatusSummary_.isEmpty()) showCoreStatusRecord();
    });
    connect(coreStatusPmRowType_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this] {
        const QSignalBlocker blocker(coreStatusPmRow_);
        const bool target = coreStatusPmRowType_->currentData().toBool();
        coreStatusPmRow_->setMaximum(int(target ? octool::core::GraniteHobPmTargetRowCount
                                               : octool::core::GraniteHobPmRowCount) - 1);
        if (!coreStatusPmBytes_.empty() && !coreStatusSummary_.isEmpty()) showCoreStatusRecord();
    });
    connect(encode,&QPushButton::clicked,this,[this,ccd,core,mhz] {
        using namespace octool::core;
        quint64 ccdValue=0, coreValue=0, frequencyValue=0; std::uint32_t encoded=0;
        if (profile_->currentData().toInt()!=int(SmuProfile::Shimada) ||
            !parseNumber(ccd->text(),10,15,ccdValue) || !parseNumber(core->text(),10,7,coreValue) ||
            !parseNumber(mhz->text(),10,0xfffff,frequencyValue) ||
            encodeShimadaCoreFrequency(unsigned(ccdValue),unsigned(coreValue),unsigned(frequencyValue),encoded)) {
            status_->setText("Shimada only: CCD 0..15, core 0..7, MHz 1..1048575 (encoding limits). No command sent."); return;
        }
        command_->setCurrentIndex(command_->findData(0x27));
        args_[0]->setText(QString::number(encoded,16));
        for (unsigned i=1;i<6;++i) args_[i]->setText("0");
        table_->setRowCount(0);
        status_->setText("Frequency command prepared. CCD/core are firmware indices, not Linux CPU numbers; their presence is not verified. Review before sending.");
    });
    connect(probe, &QPushButton::clicked, this, [this] { submit(SmuAction::Probe); });
    connect(readOnly, &QPushButton::clicked, this, [this] { submit(SmuAction::Read); });
    connect(send, &QPushButton::clicked, this, [this] { submit(SmuAction::Send); });
    auto clear = [this] { invalidateCurve(); status_->setText("Inputs changed. Previous results cleared."); };
    for (auto *e : {cpu_, bus_, device_, function_, curveCcd_, curveCore_, pboQueryIndex_}) connect(e, &QLineEdit::textChanged, this, clear);
    connect(profile_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, clear);
}
AmdTuningPanel::~AmdTuningPanel() { cancelled_->store(true); }
void AmdTuningPanel::invalidateCurve() {
    ++curveRevision_; curveSnapshot_ = {}; pboSnapshot_ = {}; pboCaps_ = {}; powerSnapshot_ = {}; fmaxSnapshot_ = {}; shaperSnapshot_ = {};
    coreStatusSummary_.clear();
    coreStatusLookupSummary_.clear();
    coreStatusPmBytes_.clear();
    coreStatusRecord_ = {};
    coreStatusRecordOffset_ = -1;
    shaperSummary_.clear();
    if (shaperApply_) shaperApply_->setEnabled(true);
    if (allCurveApply_) allCurveApply_->setEnabled(true);
    if (pboFmaxApply_) pboFmaxApply_->setEnabled(true);
    if (pboLimitApply_) pboLimitApply_->setEnabled(true);
    if (ocModeApply_) ocModeApply_->setEnabled(true);
    if (pboScalarApply_) pboScalarApply_->setEnabled(true);
    table_->setRowCount(0); table_->setColumnCount(2); table_->setHorizontalHeaderLabels({"Item", "Result"});
}
bool AmdTuningPanel::loadShaperConfiguration(const QString &path, const QString &mp5Path, const QString &hostPath) {
    using namespace octool::core;
    if (!isEnabled()) return false;
    invalidateCurve();
    topologyRecord_.clear();
    findChild<QPushButton *>("smuTopologyCompare")->setEnabled(false);
    const bool compareHost = !hostPath.isEmpty();
    if (compareHost && !shaperFormat_->currentData().toBool()) {
        status_->setText("Choose SMU local memory (base 0) to compare a host configuration.");
        return false;
    }
    std::vector<std::uint8_t> bytes;
    const int error = octool::platform::readBoundedFile(path.toStdString(), bytes, GraniteShaperCaptureMaxBytes);
    if (error) {
        status_->setText("Cannot read Shaper file: " + failure(error));
        return false;
    }
    AmdCurveShaperPreview preview;
    if (shaperFormat_->currentData().toBool()) {
        preview = previewAmdCurveShaperLocal(bytes);
        if (preview.error) {
            status_->setText(QString("The SMU local memory file must start at address zero and contain at least %1 bytes.")
                .arg(GraniteShaperLocalMinimumBytes));
            return false;
        }
    } else {
        const bool saveArea = bytes.size() != GraniteShaperConfigurationBytes;
        preview = saveArea ? previewAmdCurveShaperSaveArea(bytes) : previewAmdCurveShaper(bytes);
        if (preview.error) {
            status_->setText(saveArea ? "The SMU save area needs a complete slot 5 within its written prefix." :
                "Open a 1428-byte Granite 98.84.0 configuration or a complete SMU save-area prefix.");
            return false;
        }
    }
    AmdCurveShaperComparison comparison;
    const bool compare = !mp5Path.isEmpty();
    if (compare) {
        std::vector<std::uint8_t> mp5;
        const int mp5Error = octool::platform::readBoundedFile(mp5Path.toStdString(), mp5, GraniteShaperMp5TableBytes);
        if (mp5Error) {
            status_->setText("Cannot read MP5 receiver table: " + failure(mp5Error));
            return false;
        }
        comparison = compareAmdCurveShaper(preview, mp5);
        if (comparison.error) {
            status_->setText("Expected a 60-byte MP5 receiver table with 15 signed byte counts encoded as floats.");
            return false;
        }
    }
    AmdCurveShaperHostComparison hostComparison;
    if (compareHost) {
        std::vector<std::uint8_t> host;
        const int hostError = octool::platform::readBoundedFile(QFile::encodeName(hostPath).toStdString(), host, GraniteShaperHostMaxBytes);
        if (hostError) {
            status_->setText("Cannot read host configuration: " + failure(hostError));
            return false;
        }
        hostComparison = compareAmdCurveShaperHost(host, bytes);
        if (hostComparison.error) {
            status_->setText("Expected a 0x594-byte host upload or a 0x598/0x59c-byte DXE allocation.");
            return false;
        }
    }
    QStringList headers{"Tier", "Point", compareHost ? "SMU baseline" : "Baseline",
        compareHost ? "SMU saved offset" : "Saved offset", "After clamp",
        preview.callbackGateValid ? "Predicted forwarded count" : "Forwarded count", "Signed byte wrapped"};
    if (compare) headers << "MP5 stored count" << "Comparison";
    if (compareHost) headers << "Host baseline" << "Host saved offset" << "Host comparison";
    table_->setColumnCount(int(headers.size()));
    table_->setHorizontalHeaderLabels(headers);
    for (unsigned tier = 0; tier < preview.tiers.size(); ++tier) {
        for (unsigned point = 0; point < preview.tiers[tier].size(); ++point) {
            const auto &row = preview.tiers[tier][point];
            QStringList cells{QString::number(tier), QString::number(point), QString::number(row.baseline),
                QString::number(row.saved), QString::number(row.normalized), QString::number(row.forwarded),
                row.wrapped ? "Yes" : "No"};
            if (compare) {
                const int count = comparison.mp5Counts[tier][point];
                cells << QString::number(count) << (count == row.forwarded ? "Matched" : "Different");
            }
            if (compareHost) {
                const auto &host = hostComparison.tiers[tier][point];
                const bool baselineMatches = host.hostBaseline == host.smuBaseline;
                const bool savedMatches = host.hostSaved == host.smuSaved;
                QStringList differences;
                if (!baselineMatches) differences << "Baseline differs";
                if (!savedMatches) differences << "Saved offset differs";
                cells << QString::number(host.hostBaseline) << QString::number(host.hostSaved)
                      << (differences.isEmpty() ? QString("Matched") : differences.join(", "));
            }
            append(table_, cells);
        }
    }
    QString source;
    if (preview.callbackGateValid) {
        source = QString("SMU local memory · gate at %1 = %2. If feature 8 is invoked with this byte, "
            "the callback %3 the Shaper rebuild branch. Callback execution is unverified.\n")
            .arg(hexValue(GraniteShaperLocalGateOffset, 2), hexValue(preview.callbackGate, 1),
                 preview.callbackGate == 0 ? "enters" : "skips");
    } else if (preview.saveAreaOffset) {
        source = QString("SMU save area, slot %1 at 0x%2. ")
            .arg(GraniteShaperSaveAreaSlot).arg(preview.saveAreaOffset, 0, 16);
        if (preview.savedFeatureMaskOffset)
            source += QString("Saved feature mask %1 at %2, bit 8 %3. ")
                .arg(hexValue(preview.savedFeatureMask, 8), hexValue(preview.savedFeatureMaskOffset, 4),
                     (preview.savedFeatureMask & 0x100u) ? "set" : "clear");
    }
    const QString detail = compare ? QString("Offline comparison: %1 of 15 points match the supplied MP5 receiver table. "
        "Capture identity, commit state and actual hardware effect are unverified.").arg(comparison.matchingPoints) :
        QString("Offline preview in counts. The file supplies the baseline and saved offsets. "
            "File origin, active settings and device application are unverified.");
    shaperSummary_ = source + detail + "\n" + QString::fromLatin1(graniteShaperBaselineReference());
    if (compare) {
        QStringList masks;
        for (const auto mask : comparison.tierMatchMasks) masks << QString::number(mask);
        shaperSummary_ += QString("\nMatched temperature columns (bits 0–2, tiers 0–4): %1. "
            "With one in-order send, unknown initial values and no intervening writes, "
            "0 to %2 complete tiers are consistent with this table.")
            .arg(masks.join(", ")).arg(comparison.maxCompletedPrefix);
    }
    if (compareHost)
        shaperSummary_ += QString("\nHost and SMU files: %1/15 baselines and %2/15 saved offsets match. "
            "The 0x594-byte upload prefix %3. Same-boot origin is unverified.")
            .arg(hostComparison.matchingBaselines).arg(hostComparison.matchingSavedOffsets)
            .arg(hostComparison.uploadPrefixMatches ? "matches" : "differs");
    status_->setText(shaperSummary_);
    return true;
}
void AmdTuningPanel::readCurveShaper() {
    using namespace octool::core;
    invalidateCurve();
    quint64 cpu=0,bus=0,device=0,function=0;
    if (profile_->currentData().toInt()!=int(SmuProfile::GraniteRidge) ||
        !parseNumber(cpu_->text(),10,UINT32_MAX,cpu) || !parseNumber(bus_->text(),16,0,bus) ||
        !parseNumber(device_->text(),16,0,device) || !parseNumber(function_->text(),16,0,function)) {
        status_->setText("Curve Shaper requires Granite Ridge at 0000:00:00.0 and a valid logical CPU. No query sent."); return;
    }
    SmuTarget target; target.cpu=unsigned(cpu); target.profile=SmuProfile::GraniteRidge;
    const auto revision=curveRevision_; setEnabled(false);
    status_->setText("Reading saved Curve Shaper offsets and checking firmware identity…");
    auto *watcher=new QFutureWatcher<AmdCurveShaper>(this);
    connect(watcher,&QFutureWatcher<AmdCurveShaper>::finished,this,[this,watcher,revision,target] {
        const auto r=watcher->result();
        if (revision!=curveRevision_) {
            status_->setText("Inputs changed while reading Curve Shaper. Result discarded; read again.");
        } else if (r.error || !r.valid || !r.rawValid || r.wordsRead!=5) {
            status_->setText(failure(r.error?r.error:-EIO)+QString(
                " Curve Shaper unavailable. Read requires SMU 98.84.0 / 98.87.0 (writes strictly SMU 98.84.0) and a complete, consistent five-word snapshot. "
                "SMU version %1; received %2 / 5 words; response %3. Saved offsets cleared.")
                .arg(r.firmwareValid?hexValue(r.firmwareVersion,4):"unavailable").arg(r.wordsRead).arg(hexValue(r.response,4)));
        } else {
            table_->setColumnCount(5);
            table_->setHorizontalHeaderLabels({"Firmware frequency tier", "Temperature point 0 (counts)",
                "Temperature point 1 (counts)", "Temperature point 2 (counts)", "Packed word (hex)"});
            for (unsigned tier=0;tier<5;++tier) {
                append(table_,{QString::number(tier),QString::number(r.counts[tier][0]),QString::number(r.counts[tier][1]),
                    QString::number(r.counts[tier][2]),hexValue(r.raw[tier],4)});
                for (int column=0;column<5;++column) table_->item(int(tier),column)->setToolTip(
                    "Firmware tier and temperature point indices. Saved signed count offsets; physical frequency and temperature anchors remain unverified.");
            }
            shaperSnapshot_=r;shaperTarget_=target;
            bool bounded=true;
            for(const auto &row:r.counts)for(int count:row)if(count < -50 || count > 30)bounded=false;
            const bool writeSupported = r.firmwareValid && isSupportedGraniteWriteSmuVersion(r.firmwareVersion);
            const bool editable = writeSupported && bounded && amdAllCoreCurveAvailable(r.capabilities.raw);
            if (shaperApply_) shaperApply_->setEnabled(writeSupported);
            const QString fwLabel = r.firmwareValid ? formatSmuVersion(r.firmwareVersion) : QString("unknown");
            // Only the dedicated Shaper editor receives this read snapshot.
            status_->setText(QString("CPU %1 · Granite Ridge SMU %2%3 (%4) · 15 saved signed count offsets · 5 / 5 words. "
                "Capability before %5 / after %6; identity checks matched.\n"
                "Frequency and temperature anchors, baseline + offset combined counts, and applied CO / voltage remain unverified. ")
                .arg(target.cpu).arg(fwLabel).arg(writeSupported ? "" : " (read-only)")
                .arg(hexValue(r.firmwareVersion,4)).arg(hexValue(r.capabilities.raw,4)).arg(hexValue(r.capabilitiesAfter.raw,4))+
                (!writeSupported ? "Read only. No write prepared: writes strictly require SMU 98.84.0 (0x00625400)." :
                 editable ? "Only Curve Shaper editing is prepared; other controls require their own read." :
                 bounded ? "Read only. No write prepared: PBO must be available and manual OC disabled." :
                 "Read only. No write prepared: an existing saved count is outside -50..30; a write could normalize other tiers."));
        }
        setEnabled(true); watcher->deleteLater();
    });
    const auto access=access_; const auto cancelled=cancelled_;
    watcher->setFuture(QtConcurrent::run([access,cancelled,target] {
        AmdCurveShaper out;
        const int error=access->transaction([&](HardwareSession &s) { out=readAmdCurveShaper(s,target); return out.error; },10000,cancelled.get());
        if (error) { out.error=error; out.valid=false; out.rawValid=false; }
        return out;
    }));
}
void AmdTuningPanel::applyCurveShaper() {
    using namespace octool::core;
    if(!shaperSnapshot_.valid || shaperSnapshot_.error || !shaperSnapshot_.rawValid) {
        status_->setText("Read the complete Curve Shaper table before editing its saved offsets.");return;
    }
    if (!shaperSnapshot_.firmwareValid || !isSupportedGraniteWriteSmuVersion(shaperSnapshot_.firmwareVersion)) {
        status_->setText(QString("Granite Ridge SMU %1 (read-only): Curve Shaper writes strictly require SMU 98.84.0 (0x00625400). No setting sent.")
            .arg(shaperSnapshot_.firmwareValid ? formatSmuVersion(shaperSnapshot_.firmwareVersion) : QString("unknown")));
        return;
    }
    if(!amdAllCoreCurveAvailable(shaperSnapshot_.capabilities.raw)) {
        status_->setText("Curve Shaper edits require PBO available and manual OC disabled. No setting sent.");return;
    }
    for(const auto &row:shaperSnapshot_.counts)for(int count:row)if(count < -50 || count > 30) {
        status_->setText("A saved count is outside -50..30. A write would normalize other tiers; editing is blocked. No setting sent.");return;
    }
    const int selected=shaperTier_->currentData().toInt();std::array<int,3> counts{};std::array<QString,3> inputs;
    if(selected<0 || selected>4) {status_->setText("Select a firmware frequency tier 0..4. No setting sent.");return;}
    for(unsigned point=0;point<3;++point) {
        inputs[point]=shaperCounts_[point]->text();bool ok=false;counts[point]=inputs[point].toInt(&ok,10);
        if(!ok || counts[point] < -50 || counts[point] > 30) {
            status_->setText("Enter three integer saved count offsets in -50..30. No setting sent.");return;
        }
    }
    std::uint32_t argument=0;
    if(encodeAmdCurveShaper(unsigned(selected),counts,argument)) {status_->setText("Invalid saved offset request. No setting sent.");return;}
    const auto before=shaperSnapshot_;const auto target=shaperTarget_;const auto prepared=curveRevision_;
    if(QMessageBox::question(this,"Apply saved Curve Shaper offsets",
        QString("Granite Ridge SMU 98.84.0 · CPU %1 · firmware tier %2\n"
                "New saved counts at points 0 / 1 / 2: %3 / %4 / %5\n"
                "The firmware broadcasts all five tiers, including unchanged tiers. All 15 prior offsets must remain within -50..30. "
                "The complete saved table and capabilities will be compared before one request, then all five saved words read back.\n"
                "Verification covers saved offsets only. Hidden baselines, MP5 application, physical frequency/temperature anchors and electrical effects remain unverified. "
                "Changing these offsets can affect stability. No automatic retry or rollback. Apply this tier?")
            .arg(target.cpu).arg(selected).arg(counts[0]).arg(counts[1]).arg(counts[2]),
        QMessageBox::Yes|QMessageBox::Cancel,QMessageBox::Cancel)!=QMessageBox::Yes) {
        shaperSnapshot_={};status_->setText("Curve Shaper edit cancelled. No setting sent. Read the table again before editing.");return;
    }
    bool changed=prepared!=curveRevision_ || selected!=shaperTier_->currentData().toInt();
    for(unsigned point=0;point<3;++point)changed=changed || inputs[point]!=shaperCounts_[point]->text();
    if(changed) {invalidateCurve();status_->setText("Inputs changed during confirmation. No setting sent. Read Curve Shaper again.");return;}
    auto requested=before.raw;requested[std::size_t(selected)]=argument;
    invalidateCurve();const auto revision=curveRevision_;setEnabled(false);
    status_->setText("Comparing the complete saved table and applying one Curve Shaper tier…");
    auto *watcher=new QFutureWatcher<AmdCurveShaperUpdate>(this);
    connect(watcher,&QFutureWatcher<AmdCurveShaperUpdate>::finished,this,[this,watcher,revision,target,selected,counts,requested] {
        const auto r=watcher->result();
        if(revision==curveRevision_) {
            table_->setColumnCount(5);
            table_->setHorizontalHeaderLabels({"Firmware frequency tier","Expected saved word","Readback saved word",
                "Readback counts 0 / 1 / 2","Stored word comparison"});
            for(unsigned tier=0;tier<5;++tier) {
                const bool valid=r.after.valid && r.after.rawValid && !r.after.error;
                append(table_,{QString::number(tier),hexValue(requested[tier],4),valid?hexValue(r.after.raw[tier],4):"Unavailable",
                    valid?QString("%1 / %2 / %3").arg(r.after.counts[tier][0]).arg(r.after.counts[tier][1]).arg(r.after.counts[tier][2]):"Unavailable",
                    valid?(r.after.raw[tier]==requested[tier]?"Matched":"Mismatch"):"Unverified"});
            }
        }
        const QString command=r.unchanged?"Unchanged; no setting sent":r.accepted?"Firmware accepted":
            r.writeAttempted?"Attempted; completion not confirmed":"Not sent";
        status_->setText(QString("CPU %1 · requested tier %2: %3 / %4 / %5 counts. Setting command: %6. "
            "Write attempted: %7; response %8; phase %9. Complete saved-table verification: %10.\n")
            .arg(target.cpu).arg(selected).arg(counts[0]).arg(counts[1]).arg(counts[2]).arg(command)
            .arg(r.writeAttempted?"yes":"no").arg(hexValue(r.response,4)).arg(amdPboPhaseName(r.phase))
            .arg(r.verified && !r.error?"Matched":"Not verified")+
            (r.error?failure(r.error)+" ":QString())+
            (revision!=curveRevision_?"Inputs changed; result table discarded. ":QString())+
            (r.writeAttempted?"All five tiers may have been forwarded. ":QString())+
            "Readback covers saved offsets only. Baselines, physical anchors, MP5 application and electrical effects remain unverified. "
            "No automatic retry or rollback. Read the table again before editing.");
        setEnabled(true);watcher->deleteLater();
    });
    const auto access=access_;const auto cancelled=cancelled_;
    watcher->setFuture(QtConcurrent::run([access,cancelled,target,before,selected,counts] {
        AmdCurveShaperUpdate out;
        const int error=access->transaction([&](HardwareSession &s) {
            out=setAmdCurveShaper(s,target,before.capabilities.raw,before.raw,unsigned(selected),counts);return out.error;
        },10000,cancelled.get());
        if(error) {out.error=error;out.verified=false;}
        return out;
    }));
}
void AmdTuningPanel::readPboFmax() {
    using namespace octool::core;
    invalidateCurve();
    quint64 cpu=0,bus=0,device=0,function=0;
    const auto profile = SmuProfile(profile_->currentData().toInt());
    if ((profile != SmuProfile::Shimada && profile != SmuProfile::GraniteRidge) ||
        !parseNumber(cpu_->text(),10,UINT32_MAX,cpu) || !parseNumber(bus_->text(),16,0,bus) ||
        !parseNumber(device_->text(),16,0,device) || !parseNumber(function_->text(),16,0,function)) {
        status_->setText("Select Shimada or Granite Ridge at 0000:00:00.0 and a valid logical CPU. No query sent."); return;
    }
    SmuTarget target; target.cpu=unsigned(cpu); target.profile=profile;
    const auto revision=curveRevision_; setEnabled(false); status_->setText("Reading firmware version and Fmax ceiling…");
    auto *watcher=new QFutureWatcher<AmdPboFmax>(this);
    connect(watcher,&QFutureWatcher<AmdPboFmax>::finished,this,[this,watcher,revision,target] {
        const auto r=watcher->result();
        if (revision!=curveRevision_) status_->setText("Inputs changed. Read Fmax again.");
        else {
            const bool granite = target.profile == SmuProfile::GraniteRidge;
            const bool graniteWrite = !granite || (r.firmwareValid && isSupportedGraniteWriteSmuVersion(r.firmwareVersion));
            append(table_,{"SMU version",r.firmwareValid?hexValue(r.firmwareVersion,4):"Unavailable"});
            append(table_,{"Stored Fmax ceiling (MHz)",r.valid?QString::number(r.raw):"Unavailable"});
            append(table_,{"Capability raw",r.capabilities.valid?hexValue(r.capabilities.raw,4):"Unavailable"});
            append(table_,{"Operating frequency","Not measured"});
            append(table_,{"Write available",
                (r.valid && !r.error && graniteWrite && amdPboFmaxAvailable(r.capabilities.raw)) ? "Yes" :
                (r.valid && !r.error && !graniteWrite) ? "No (read-only; writes require SMU 98.84.0)" : "No"});
            if (r.error || !r.valid) status_->setText(failure(r.error?r.error:-EIO) +
                (granite ? " Granite Ridge Fmax requires SMU 98.84.0 (or 98.87.0 read-only)." : " Shimada Fmax requires SMU 115.46.0."));
            else {
                fmaxSnapshot_=r; pboTarget_=target;
                // A Granite Fmax query stays dedicated to Fmax. Other editors
                // require their own explicit capability or policy read.
                if (target.profile == SmuProfile::Shimada) pboCaps_=r.capabilities;
                if (granite && !graniteWrite) {
                    if (pboFmaxApply_) pboFmaxApply_->setEnabled(false);
                    status_->setText(QString("Granite Ridge SMU %1 (read-only). Stored shared Fmax ceiling read; writes are disabled and strictly require SMU 98.84.0 (0x00625400). Operating frequency is not measured.")
                        .arg(formatSmuVersion(r.firmwareVersion)));
                } else {
                    status_->setText("Stored shared ceiling read. Firmware can clamp requests; operating frequency is not measured.");
                }
            }
        }
        setEnabled(true); watcher->deleteLater();
    });
    const auto access=access_; const auto cancelled=cancelled_;
    watcher->setFuture(QtConcurrent::run([access,cancelled,target] {
        AmdPboFmax out;
        const int error=access->transaction([&](HardwareSession &s) { out=readAmdPboFmax(s,target); return out.error; },10000,cancelled.get());
        if (error) { out.error=error; out.valid=false; }
        return out;
    }));
}
void AmdTuningPanel::readPowerAdjustment() {
    using namespace octool::core;
    invalidateCurve();
    quint64 cpu=0,bus=0,device=0,function=0;
    if (profile_->currentData().toInt()!=int(SmuProfile::Shimada) ||
        !parseNumber(cpu_->text(),10,UINT32_MAX,cpu) || !parseNumber(bus_->text(),16,0,bus) ||
        !parseNumber(device_->text(),16,0,device) || !parseNumber(function_->text(),16,0,function)) {
        status_->setText("Use Shimada at 0000:00:00.0 and a valid logical CPU. No query sent."); return;
    }
    SmuTarget target; target.cpu=unsigned(cpu); target.profile=SmuProfile::Shimada;
    const auto revision=curveRevision_; setEnabled(false); status_->setText("Reading firmware version and adjustment…");
    auto *watcher=new QFutureWatcher<AmdPowerAdjustment>(this);
    connect(watcher,&QFutureWatcher<AmdPowerAdjustment>::finished,this,[this,watcher,revision,target] {
        const auto r=watcher->result();
        if (revision!=curveRevision_) status_->setText("Inputs changed. Read adjustment again.");
        else {
            append(table_,{"SMU version",r.firmwareValid?hexValue(r.firmwareVersion,4):"Unavailable"});
            append(table_,{"Raw adjustment",r.rawValid?hexValue(r.raw,4):"Unavailable"});
            append(table_,{"Signed firmware counts",r.valid?QString::number(r.counts):"Unavailable"});
            append(table_,{"Physical units","Unverified"});
            append(table_,{"Scope","Shared; no core/CCD selector"});
            append(table_,{"Write available",r.valid && amdPboFmaxAvailable(r.capabilities.raw)?"Yes":"No"});
            if (r.error || !r.valid) status_->setText(failure(r.error?r.error:-EIO)+" Adjustment unavailable. Only SMU 115.46.0 is supported.");
            else {
                powerSnapshot_=r; pboTarget_=target;
                status_->setText("Signed adjustment read. This is a firmware count, not a PM table offset or measured power. Physical units remain unverified.");
            }
        }
        setEnabled(true); watcher->deleteLater();
    });
    const auto access=access_; const auto cancelled=cancelled_;
    watcher->setFuture(QtConcurrent::run([access,cancelled,target] {
        AmdPowerAdjustment out;
        const int error=access->transaction([&](HardwareSession &s) { out=readShimadaPowerAdjustment(s,target); return out.error; },10000,cancelled.get());
        if (error) { out.error=error; out.valid=false; }
        return out;
    }));
}
void AmdTuningPanel::applyPowerAdjustment() {
    using namespace octool::core;
    if (!powerSnapshot_.valid || powerSnapshot_.error) { status_->setText("Read adjustment before applying a change."); return; }
    if (!amdPboFmaxAvailable(powerSnapshot_.capabilities.raw)) { status_->setText("PBO must be available and manual OC disabled."); return; }
    const auto input=powerAdjustment_->text(); const auto text=input.toStdString();
    const auto start=!text.empty() && text[0]=='-' ? 1u : 0u;
    bool ok=false; const int counts=input.toInt(&ok,10);
    if (!ok || start>=text.size() || text.find_first_not_of("0123456789",start)!=std::string::npos || counts < -10 || counts > 5) {
        status_->setText("Adjustment requires an integer -10..5 in firmware counts. Physical units are unverified."); return;
    }
    const auto target=pboTarget_; const auto before=powerSnapshot_; const auto prepared=curveRevision_;
    if (QMessageBox::question(this,"Apply shared power adjustment",
        QString("Logical CPU %1 · SMU 115.46.0\nChange shared firmware adjustment from %2 to %3 counts?\n"
                "Physical units and effects on power are unverified. The stored value will be read back.")
            .arg(target.cpu).arg(before.counts).arg(counts),QMessageBox::Yes|QMessageBox::Cancel,QMessageBox::Cancel)!=QMessageBox::Yes) return;
    if (prepared!=curveRevision_ || input!=powerAdjustment_->text()) { invalidateCurve(); status_->setText("Inputs changed. Read adjustment again."); return; }
    invalidateCurve(); const auto revision=curveRevision_; setEnabled(false); status_->setText("Comparing and reading back adjustment…");
    auto *watcher=new QFutureWatcher<AmdPowerAdjustmentUpdate>(this);
    connect(watcher,&QFutureWatcher<AmdPowerAdjustmentUpdate>::finished,this,[this,watcher,revision,target] {
        const auto r=watcher->result();
        if (revision==curveRevision_) {
            append(table_,{"Previous raw",r.before.rawValid?hexValue(r.before.raw,4):"Unavailable"});
            append(table_,{"Readback raw",r.after.rawValid?hexValue(r.after.raw,4):"Unavailable"});
            append(table_,{"Readback counts",r.after.valid?QString::number(r.after.counts):"Unavailable"});
            append(table_,{"Setting command",r.unchanged?"Unchanged; no setting sent":r.accepted?"Firmware accepted":r.writeAttempted?"Attempted; completion unknown":"Not sent"});
            append(table_,{"Stored-value readback",r.verified && !r.error?"Matched":"Not verified"});
            append(table_,{"Physical units / power effect","Unverified / not measured"});
        }
        status_->setText((r.error?failure(r.error)+QString(" Stopped at %1. ").arg(amdPboPhaseName(r.phase))+
            (r.writeAttempted?"The setting may have changed. No retry or rollback.":"No setting command sent."):
            "Stored adjustment readback matched. Physical power effects are not measured.")+
            (revision==curveRevision_?QString(" Read again before another edit."):QString(" Inputs changed; result belongs to CPU %1. Read again.").arg(target.cpu)));
        setEnabled(true); watcher->deleteLater();
    });
    const auto access=access_; const auto cancelled=cancelled_;
    watcher->setFuture(QtConcurrent::run([access,cancelled,target,before,counts] {
        AmdPowerAdjustmentUpdate out;
        const int error=access->transaction([&](HardwareSession &s) { out=setShimadaPowerAdjustment(s,target,before.capabilities.raw,before.raw,counts); return out.error; },10000,cancelled.get());
        if (error) { out.error=error; out.verified=false; }
        return out;
    }));
}
void AmdTuningPanel::readPboQuery() {
    using namespace octool::core;
    invalidateCurve();
    quint64 cpu=0,bus=0,device=0,function=0,index=0;
    const auto kind = AmdPboQuery(pboQuery_->currentData().toInt());
    if (pboQuery_->currentIndex()<0 || (kind!=AmdPboQuery::Ln2Mode && kind!=AmdPboQuery::CorePerformance) ||
        profile_->currentData().toInt()!=int(SmuProfile::Shimada) ||
        !parseNumber(cpu_->text(),10,UINT32_MAX,cpu) || !parseNumber(bus_->text(),16,0,bus) ||
        !parseNumber(device_->text(),16,0,device) || !parseNumber(function_->text(),16,0,function) ||
        (kind==AmdPboQuery::CorePerformance && !parseNumber(pboQueryIndex_->text(),10,127,index))) {
        status_->setText("Use Shimada at 0000:00:00.0, a logical CPU and explicit firmware index 0..127 for the performance query. No query sent."); return;
    }
    SmuTarget target; target.cpu=unsigned(cpu); target.profile=SmuProfile::Shimada;
    const auto revision=curveRevision_; setEnabled(false); status_->setText("Reading firmware state…");
    auto *watcher=new QFutureWatcher<AmdPboQueryResult>(this);
    connect(watcher,&QFutureWatcher<AmdPboQueryResult>::finished,this,[this,watcher,revision] {
        const auto r=watcher->result();
        if (revision!=curveRevision_) status_->setText("Inputs changed while reading. Read firmware state again.");
        else {
            const bool ln2=r.query==AmdPboQuery::Ln2Mode;
            append(table_,{"Query",ln2?"LN2 mode":"Per-core performance word"});
            append(table_,{"Firmware index",ln2?QString("Not used"):QString::number(r.firmwareIndex)});
            append(table_,{"Raw firmware word",r.rawValid?hexValue(r.raw,4):QString("Unavailable")});
            append(table_,{"Interpretation",ln2?(r.valid?(r.ln2Enabled?"Enabled":"Disabled"):"Unknown / not decoded"):"Opaque word; no power or ranking inferred"});
            append(table_,{"Physical core mapping",ln2?"Not applicable":"Not verified"});
            append(table_,{"Firmware response",hexValue(r.response,4)});
            status_->setText(r.error?failure(r.error)+" No decoded state published. No setting command sent.":
                ln2?"Firmware LN2 state read. No mode or voltage setting sent.":"Raw performance word read. Firmware index is not a Linux CPU ID; no physical core mapping or power value is inferred.");
        }
        setEnabled(true); watcher->deleteLater();
    });
    const auto access=access_; const auto cancelled=cancelled_;
    watcher->setFuture(QtConcurrent::run([access,cancelled,target,kind,index] {
        AmdPboQueryResult out; out.query=kind; out.firmwareIndex=unsigned(index);
        const int error=access->transaction([&](HardwareSession &s) { out=readShimadaPboQuery(s,target,kind,unsigned(index)); return out.error; },10000,cancelled.get());
        if (error) { out.error=error; out.valid=false; if (error!=-ERANGE) { out.rawValid=false; out.raw=0; } }
        return out;
    }));
}
void AmdTuningPanel::readPboCapabilities() {
    using namespace octool::core;
    invalidateCurve();
    quint64 cpu = 0, bus = 0, device = 0, function = 0;
    const auto profile = SmuProfile(profile_->currentData().toInt());
    if ((profile != SmuProfile::Shimada && profile != SmuProfile::GraniteRidge) ||
        !parseNumber(cpu_->text(), 10, UINT32_MAX, cpu) || !parseNumber(bus_->text(), 16, 0, bus) ||
        !parseNumber(device_->text(), 16, 0, device) || !parseNumber(function_->text(), 16, 0, function)) {
        status_->setText("PBO capability requires Shimada or Granite at 0000:00:00.0 and a valid logical CPU. No query sent."); return;
    }
    SmuTarget target; target.cpu = unsigned(cpu); target.profile = profile;
    const auto revision = curveRevision_; setEnabled(false); status_->setText("Reading PBO capability…");
    auto *watcher = new QFutureWatcher<AmdPboCapabilities>(this);
    connect(watcher, &QFutureWatcher<AmdPboCapabilities>::finished, this, [this, watcher, target, revision] {
        const auto r = watcher->result();
        if (revision != curveRevision_) status_->setText("Inputs changed while reading. Read PBO capability again.");
        else if (r.error || !r.valid) status_->setText(failure(r.error ? r.error : -EIO));
        else {
            pboCaps_ = r; pboTarget_ = target;
            const bool granite = target.profile == SmuProfile::GraniteRidge;
            const bool graniteWrite = !granite || (r.firmwareValid && isSupportedGraniteWriteSmuVersion(r.firmwareVersion));
            if (granite && !graniteWrite) {
                if (pboLimitApply_) pboLimitApply_->setEnabled(false);
                if (allCurveApply_) allCurveApply_->setEnabled(false);
                if (ocModeApply_) ocModeApply_->setEnabled(false);
            }
            const QString graniteFw = r.firmwareValid ? formatSmuVersion(r.firmwareVersion) : QString("unknown");
            append(table_, {"PBO capability raw", hexValue(r.raw, 4)});
            append(table_, {"PBO available", r.raw & 4u ? "Yes" : "No"});
            append(table_, {"Manual OC available", amdManualOcAvailable(r.raw) ? "Yes" : "No"});
            append(table_, {"Manual OC enabled", amdManualOcEnabled(r.raw) ? "Yes" : "No"});
            append(table_, {"Current Fmax", granite ? (graniteWrite ? "Use Read Fmax (SMU 98.84.0)" : "Use Read Fmax (read-only on SMU " + graniteFw + ")") : "Use Read Fmax (SMU 115.46.0)"});
            append(table_, {"Power limits available", r.raw & 2u ? "Yes" : "No"});
            append(table_, {"PPT / TDC / EDC / temperature commands",
                (graniteWrite && amdPboLimitsAvailable(r.raw)) ? "Available; effective limits unverified" :
                (!graniteWrite && amdPboLimitsAvailable(r.raw)) ? "Read-only (writes require SMU 98.84.0)" : "Unavailable"});
            append(table_, {"Manual OC frequency commands",granite?"Not enabled for Granite":amdManualOcEnabled(r.raw) ? "Mode enabled; frequency readback unavailable" : "Mode disabled; explicit mode change required"});
            append(table_, {"All-core curve command",
                (graniteWrite && amdAllCoreCurveAvailable(r.raw)) ?
                    (granite ? "Available: -50..30 counts; per-core readback unverified" : "Available: -50..50 counts; per-core readback unverified") :
                (!graniteWrite && amdAllCoreCurveAvailable(r.raw)) ? "Read-only (writes require SMU 98.84.0)" : "Unavailable"});
            if(granite) append(table_,{"Capability firmware version",hexValue(r.firmwareVersion,4)});
            if (granite && !graniteWrite) {
                status_->setText(QString("Granite Ridge SMU %1 (read-only). Capabilities read; writes are disabled and strictly require SMU 98.84.0 (0x00625400).")
                    .arg(graniteFw) +
                    QString(amdManualOcEnabled(r.raw) ? " Manual OC is enabled." : " Manual OC is disabled."));
            } else {
                status_->setText((amdPboFmaxAvailable(r.raw) ?
                    (granite?"Granite 98.84.0 capabilities read. Use Read Fmax or Read scalar before editing those policies; neither measures physical clocks or voltage.":
                    "Fmax requires Read Fmax before applying. Stored ceiling readback supports SMU 115.46.0; operating frequency is not measured.") :
                    "Fmax unavailable: PBO must be available and manual OC disabled. No mode change was requested.") +
                    QString(amdPboLimitsAvailable(r.raw) ? " PBO limit commands available; select one limit to change." : " PBO limit commands unavailable.") +
                    QString(amdManualOcEnabled(r.raw) ? " Manual OC is enabled." : " Manual OC is disabled."));
            }
        }
        setEnabled(true); watcher->deleteLater();
    });
    const auto access = access_; const auto cancelled = cancelled_;
    watcher->setFuture(QtConcurrent::run([access, cancelled, target] {
        AmdPboCapabilities out;
        const int error = access->transaction([&](HardwareSession &s) { out = readAmdPboCapabilities(s, target); return out.error; }, 10000, cancelled.get());
        if (error) { out.error = error; out.valid = false; } return out;
    }));
}
void AmdTuningPanel::applyAllCoreCurve() {
    using namespace octool::core;
    if (!pboCaps_.valid || pboCaps_.error) {
        status_->setText("Read capability first. All-core curve requires PBO available and manual OC disabled."); return;
    }
    const bool granite = pboTarget_.profile == SmuProfile::GraniteRidge;
    if (granite && (!pboCaps_.firmwareValid || !isSupportedGraniteWriteSmuVersion(pboCaps_.firmwareVersion))) {
        status_->setText(QString("Granite Ridge SMU %1 (read-only): all-core curve writes strictly require SMU 98.84.0 (0x00625400). No setting sent.")
            .arg(pboCaps_.firmwareValid ? formatSmuVersion(pboCaps_.firmwareVersion) : QString("unknown")));
        return;
    }
    if (!amdAllCoreCurveAvailable(pboCaps_.raw)) {
        status_->setText("Read capability first. All-core curve requires PBO available and manual OC disabled."); return;
    }
    const auto input = allCurveMargin_->text(); bool ok = false;
    const int margin = input.toInt(&ok, 10); std::uint32_t argument = 0;
    if (!ok || (granite ? encodeGraniteAllCoreCurve(margin, argument) : encodeShimadaAllCoreCurve(margin, argument))) {
        status_->setText(QString("All-core curve requires an integer CO count -50..%1, not mV.").arg(granite ? 30 : 50)); return;
    }
    const auto target = pboTarget_; const auto before = pboCaps_; const auto prepared = curveRevision_;
    if (QMessageBox::question(this, "Apply AMD all-core curve",
        QString("%3\nCPU %1 · firmware all-core scope\nNew CO count: %2 (not mV)\n"
                "This overwrites individual core curve settings and can affect stability. "
                "Only firmware acceptance is checked; the affected physical cores and their final values are unverified. "
                "No automatic mode change, retry or rollback. Apply to all cores?").arg(target.cpu).arg(margin)
                .arg(granite ? "Granite Ridge SMU 98.84.0" : "Shimada family 1Ah/model 08h"),
        QMessageBox::Yes|QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Yes) return;
    if (prepared != curveRevision_ || input != allCurveMargin_->text()) {
        invalidateCurve(); status_->setText("Inputs changed. Read capability again."); return;
    }
    invalidateCurve(); const auto revision = curveRevision_; setEnabled(false);
    status_->setText("Checking capability and submitting all-core curve count…");
    auto *watcher = new QFutureWatcher<AmdCurveAllUpdate>(this);
    connect(watcher, &QFutureWatcher<AmdCurveAllUpdate>::finished, this, [this, watcher, revision, target] {
        const auto r = watcher->result();
        if (revision == curveRevision_) {
            append(table_, {"Scope", "Firmware all cores"});
            append(table_, {"Requested CO count", QString::number(r.requestedMargin)});
            append(table_, {"Setting command", r.accepted ? "Firmware accepted" : r.writeAttempted ? "Attempted; not confirmed" : "Not sent"});
            append(table_, {"Firmware response", hexValue(r.response, 4)});
            append(table_, {"Per-core readback", "Unavailable / not verified"});
            append(table_, {"Affected physical core count", "Unknown"});
        }
        status_->setText((r.error ? failure(r.error) + (r.writeAttempted ? " Curve settings may have changed. No automatic retry." : " No setting sent.") :
            QString("Firmware accepted all-core CO count %1. Per-core values remain unverified.").arg(r.requestedMargin)) +
            (revision == curveRevision_ ? " Read capability again before another edit." : QString(" Inputs changed; result belongs to CPU %1.").arg(target.cpu)));
        setEnabled(true); watcher->deleteLater();
    });
    const auto access = access_; const auto cancelled = cancelled_;
    watcher->setFuture(QtConcurrent::run([access, cancelled, target, before, margin] {
        AmdCurveAllUpdate out;
        const int error = access->transaction([&](HardwareSession &s) { out = setAmdAllCoreCurve(s,target,before.raw,margin); return out.error; },10000,cancelled.get());
        if (error) out.error = error;
        return out;
    }));
}
void AmdTuningPanel::applyPboFmax() {
    using namespace octool::core;
    if (!fmaxSnapshot_.valid || fmaxSnapshot_.error) {
        status_->setText("Read Fmax first for the selected platform. The supported SMU version, PBO available and manual OC disabled are required."); return;
    }
    if (pboTarget_.profile == SmuProfile::GraniteRidge &&
        (!fmaxSnapshot_.firmwareValid || !isSupportedGraniteWriteSmuVersion(fmaxSnapshot_.firmwareVersion))) {
        status_->setText(QString("Granite Ridge SMU %1 (read-only): Fmax writes strictly require SMU 98.84.0 (0x00625400). No setting sent.")
            .arg(fmaxSnapshot_.firmwareValid ? formatSmuVersion(fmaxSnapshot_.firmwareVersion) : QString("unknown")));
        return;
    }
    if (!amdPboFmaxAvailable(fmaxSnapshot_.capabilities.raw)) {
        status_->setText("Read Fmax first for the selected platform. The supported SMU version, PBO available and manual OC disabled are required."); return;
    }
    quint64 mhz = 0;
    if (!parseNumber(pboFmax_->text(), 10, 0xfffff, mhz) || !mhz) {
        status_->setText("Fmax requires integer MHz 1..1048575. This is the encoding range, not a recommended operating range."); return;
    }
    const auto target = pboTarget_; const auto before = fmaxSnapshot_; const auto prepared = curveRevision_;
    const auto input = pboFmax_->text();
    if (QMessageBox::question(this, "Apply AMD Fmax ceiling",
        QString("CPU %1 · %3 shared Fmax ceiling: %2 MHz\n"
                "Changing this limit can affect voltage, power, heat and stability. The stored ceiling will be compared and read back; firmware can clamp it. Operating frequency is not measured. "
                "No automatic mode change, retry or rollback. Apply this ceiling?").arg(target.cpu).arg(mhz)
                .arg(target.profile == SmuProfile::GraniteRidge ? "Granite Ridge" : "Shimada"),
        QMessageBox::Yes|QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Yes) return;
    if (prepared != curveRevision_ || input != pboFmax_->text()) { invalidateCurve(); status_->setText("Inputs changed. Read Fmax again."); return; }
    invalidateCurve(); const auto revision = curveRevision_; setEnabled(false); status_->setText("Checking capability and submitting Fmax ceiling…");
    auto *watcher = new QFutureWatcher<AmdPboFmaxUpdate>(this);
    connect(watcher, &QFutureWatcher<AmdPboFmaxUpdate>::finished, this, [this, watcher, revision, target] {
        const auto r = watcher->result();
        if (revision == curveRevision_) {
            append(table_, {"Requested Fmax ceiling (MHz)", QString::number(r.requestedMHz)});
            append(table_, {"Setting command", r.unchanged ? "Already matches; not sent" : r.accepted ? "Firmware accepted" : r.writeAttempted ? "Attempted; not confirmed" : "Not sent"});
            append(table_, {"Firmware response", hexValue(r.response, 4)});
            append(table_, {"Readback ceiling (MHz)", r.after.valid ? QString::number(r.after.raw) : "Unavailable"});
            append(table_, {"Matches request", r.verified && !r.error ? "Yes" : "No / not verified"});
            append(table_, {"Operating frequency", "Not measured"});
        }
        status_->setText((r.error ? failure(r.error) + (r.writeAttempted ? " The limit may have changed. No automatic retry." : " No setting sent.") :
            QString("Stored ceiling readback matches %1 MHz. Operating frequency is not measured.").arg(r.requestedMHz)) +
            (r.after.valid && r.after.raw!=r.requestedMHz ? QString(" Readback is %1 MHz; firmware policy or another writer may change the ceiling.").arg(r.after.raw) : QString()) +
            (revision == curveRevision_ ? " Read Fmax again before another edit." : QString(" Inputs changed; result belongs to CPU %1.").arg(target.cpu)));
        setEnabled(true); watcher->deleteLater();
    });
    const auto access = access_; const auto cancelled = cancelled_;
    watcher->setFuture(QtConcurrent::run([access, cancelled, target, before, mhz] {
        AmdPboFmaxUpdate out;
        const int error = access->transaction([&](HardwareSession &s) { out = setAmdPboFmax(s, target, before.capabilities.raw, unsigned(mhz), before.raw); return out.error; }, 10000, cancelled.get());
        if (error) { out.error = error; out.verified = false; }
        return out;
    }));
}
void AmdTuningPanel::applyPboLimit() {
    using namespace octool::core;
    if (!pboCaps_.valid || pboCaps_.error) {
        status_->setText("Read PBO capability first. Limits require power limits available and manual OC disabled."); return;
    }
    if (pboTarget_.profile == SmuProfile::GraniteRidge &&
        (!pboCaps_.firmwareValid || !isSupportedGraniteWriteSmuVersion(pboCaps_.firmwareVersion))) {
        status_->setText(QString("Granite Ridge SMU %1 (read-only): PBO limit writes strictly require SMU 98.84.0 (0x00625400). No setting sent.")
            .arg(pboCaps_.firmwareValid ? formatSmuVersion(pboCaps_.firmwareVersion) : QString("unknown")));
        return;
    }
    if (!amdPboLimitsAvailable(pboCaps_.raw)) {
        status_->setText("Read PBO capability first. Limits require power limits available and manual OC disabled."); return;
    }
    const auto kind = AmdPboLimit(pboLimit_->currentData().toInt());
    quint64 value = 0;
    if (!parseNumber(pboLimitValue_->text(), 10, amdPboLimitMaximum(kind), value) || !value) {
        status_->setText(QString("Enter integer %1 in 1..%2 %3. These are application bounds, not recommended operating limits.")
            .arg(amdPboLimitName(kind)).arg(amdPboLimitMaximum(kind)).arg(amdPboLimitUnit(kind))); return;
    }
    const auto target = pboTarget_; const auto before = pboCaps_; const auto prepared = curveRevision_;
    const auto input = pboLimitValue_->text();
    if (QMessageBox::question(this, "Apply AMD PBO limit",
        QString("CPU %1 · shared %2 limit: %3 %4\n"
                "This changes a package power, current or temperature limit and can affect stability. "
                "Firmware acceptance can be checked; the effective limit cannot be read back. "
                "No automatic mode change, retry or rollback. Apply this one limit?")
            .arg(target.cpu).arg(amdPboLimitName(kind)).arg(value).arg(amdPboLimitUnit(kind)),
        QMessageBox::Yes|QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Yes) return;
    if (prepared != curveRevision_ || input != pboLimitValue_->text() || int(kind) != pboLimit_->currentData().toInt()) {
        invalidateCurve(); status_->setText("Inputs changed. Read PBO capability again."); return;
    }
    invalidateCurve(); const auto revision = curveRevision_; setEnabled(false); status_->setText("Checking capability and submitting PBO limit…");
    auto *watcher = new QFutureWatcher<AmdPboLimitUpdate>(this);
    connect(watcher, &QFutureWatcher<AmdPboLimitUpdate>::finished, this, [this, watcher, revision, target] {
        const auto r = watcher->result();
        if (revision == curveRevision_) {
            append(table_, {QString("Requested %1 (%2)").arg(amdPboLimitName(r.limit)).arg(amdPboLimitUnit(r.limit)), QString::number(r.requested)});
            append(table_, {"Setting command", r.accepted ? "Firmware accepted" : r.writeAttempted ? "Attempted; not confirmed" : "Not sent"});
            append(table_, {"Firmware response", hexValue(r.response, 4)});
            append(table_, {"Effective limit readback", "Unavailable / not verified"});
        }
        status_->setText((r.error ? failure(r.error) + (r.writeAttempted ? " The limit may have changed. No automatic retry." : " No setting sent.") :
            QString("Firmware accepted %1 = %2 %3. The effective limit remains unverified.")
                .arg(amdPboLimitName(r.limit)).arg(r.requested).arg(amdPboLimitUnit(r.limit))) +
            (revision == curveRevision_ ? " Read capability again before another edit." : QString(" Inputs changed; result belongs to CPU %1.").arg(target.cpu)));
        setEnabled(true); watcher->deleteLater();
    });
    const auto access = access_; const auto cancelled = cancelled_;
    watcher->setFuture(QtConcurrent::run([access, cancelled, target, before, kind, value] {
        AmdPboLimitUpdate out;
        const int error = access->transaction([&](HardwareSession &s) { out = setAmdPboLimit(s, target, before.raw, kind, unsigned(value)); return out.error; }, 10000, cancelled.get());
        if (error) out.error = error;
        return out;
    }));
}
void AmdTuningPanel::applyOcMode() {
    using namespace octool::core;
    if(!pboCaps_.valid || pboCaps_.error || ocMode_->currentIndex()<0) {
        status_->setText("Read OC capability before changing manual OC mode."); return;
    }
    if (pboTarget_.profile == SmuProfile::GraniteRidge &&
        (!pboCaps_.firmwareValid || !isSupportedGraniteWriteSmuVersion(pboCaps_.firmwareVersion))) {
        status_->setText(QString("Granite Ridge SMU %1 (read-only): manual OC mode writes strictly require SMU 98.84.0 (0x00625400). No setting sent.")
            .arg(pboCaps_.firmwareValid ? formatSmuVersion(pboCaps_.firmwareVersion) : QString("unknown")));
        return;
    }
    const bool enabled=ocMode_->currentData().toInt()!=0;
    const auto target=pboTarget_;const auto before=pboCaps_;const auto prepared=curveRevision_;
    if(QMessageBox::question(this,"Change AMD manual OC mode",
        QString("CPU %1 · requested manual OC mode: %2\n"
                "Mode changes affect boost behavior, voltage, power and stability. Only the mode flag will be checked. "
                "No frequency, VID or scalar command is sent. Disabling does not guarantee all defaults are restored. Apply this mode?")
            .arg(target.cpu).arg(enabled?"Enabled":"Disabled"),QMessageBox::Yes|QMessageBox::Cancel,QMessageBox::Cancel)!=QMessageBox::Yes)return;
    if(prepared!=curveRevision_ || ocMode_->currentIndex()<0 || enabled!=(ocMode_->currentData().toInt()!=0)) {
        invalidateCurve();status_->setText("Inputs changed. Read OC capability again.");return;
    }
    invalidateCurve();const auto revision=curveRevision_;setEnabled(false);status_->setText("Checking capability and changing manual OC mode…");
    auto *watcher=new QFutureWatcher<AmdOcModeUpdate>(this);
    connect(watcher,&QFutureWatcher<AmdOcModeUpdate>::finished,this,[this,watcher,revision,target,enabled]{
        const auto r=watcher->result();
        if(revision==curveRevision_) {
            append(table_,{"Requested manual OC mode",enabled?"Enabled":"Disabled"});
            append(table_,{"Setting command",r.unchanged?"Not sent; already requested mode":r.accepted?"Firmware accepted":r.writeAttempted?"Attempted; not confirmed":"Not sent"});
            append(table_,{"Mode flag readback",r.after.valid && !r.after.error?(amdManualOcEnabled(r.after.raw)?"Enabled":"Disabled"):"Unavailable"});
            append(table_,{"Mode verification",r.verified && !r.error?"Mode bit matches":"Not verified"});
            append(table_,{"Capability before / after",QString("%1 / %2").arg(r.before.valid?hexValue(r.before.raw,4):"Unavailable").arg(r.after.valid?hexValue(r.after.raw,4):"Unavailable")});
        }
        status_->setText((r.error?failure(r.error)+(r.writeAttempted?". Mode may have changed; read again before another action.":". No mode setting sent."):
            QString("Manual OC mode flag %1. Frequency, voltage and stability remain unverified; other defaults are not confirmed.").arg(r.unchanged?"already matched":"readback matches"))+
            (revision==curveRevision_?" Read capability again before another edit.":QString(" Inputs changed; result belongs to CPU %1.").arg(target.cpu)));
        setEnabled(true);watcher->deleteLater();
    });
    const auto access=access_;const auto cancelled=cancelled_;
    watcher->setFuture(QtConcurrent::run([access,cancelled,target,before,enabled]{
        AmdOcModeUpdate out;out.requestedEnabled=enabled;
        const int e=access->transaction([&](HardwareSession &s){out=setAmdOcMode(s,target,before.raw,enabled);return out.error;},10000,cancelled.get());
        if(e)out.error=e;
        return out;
    }));
}
void AmdTuningPanel::applyOcFrequency() {
    using namespace octool::core;
    if(pboTarget_.profile==SmuProfile::GraniteRidge) {status_->setText("Manual OC frequency setting is not enabled for Granite.");return;}
    if(!pboCaps_.valid || pboCaps_.error || !amdManualOcEnabled(pboCaps_.raw)) {
        status_->setText("Read OC capability first. Manual OC must already be enabled; no mode change was requested.");return;
    }
    const auto scope=AmdOcFrequencyScope(ocFrequencyScope_->currentData().toInt());
    quint64 ccd=0,core=0,mhz=0;std::uint32_t command=0,argument=0;unsigned coreMask=0;
    if(ocFrequencyScope_->currentIndex()<0 ||
       (scope!=AmdOcFrequencyScope::AllCores && !parseNumber(ocCcd_->text(),10,15,ccd)) ||
       (scope==AmdOcFrequencyScope::Core && !parseNumber(ocCore_->text(),10,7,core)) ||
       (scope==AmdOcFrequencyScope::Cores && !parseAmdCurveCores(ocCore_->text().toStdString(),coreMask)) ||
       !parseNumber(ocMHz_->text(),10,0xfffff,mhz) || encodeShimadaOcFrequency(scope==AmdOcFrequencyScope::Cores?AmdOcFrequencyScope::Core:scope,unsigned(ccd),unsigned(core),unsigned(mhz),command,argument)) {
        status_->setText("Enter firmware CCD 0..15 and core 0..7, or an ascending core list such as 0,2,7. MHz must be 1..1048575 (encoding bounds). No command sent.");return;
    }
    const auto target=pboTarget_;const auto before=pboCaps_;const auto prepared=curveRevision_;
    const auto ccdText=ocCcd_->text(),coreText=ocCore_->text(),mhzText=ocMHz_->text();
    const auto scopeText=scope==AmdOcFrequencyScope::AllCores?QString("All cores"):
        QString("Firmware CCD %1 / %2 %3 (physical mapping unverified)").arg(ccd).arg(scope==AmdOcFrequencyScope::Cores?"cores":"core").arg(coreText);
    if(QMessageBox::question(this,"Set AMD manual OC frequency",
        QString("CPU %1 · %2 · requested %3 MHz\n"
                "This can affect voltage, heat, power and stability. Firmware acceptance can be checked; current frequency cannot be read back. "
                "Selected cores are processed in order; a failure stops further commands and earlier changes remain. "
                "No mode or VID command, automatic retry or rollback. Apply this frequency?").arg(target.cpu).arg(scopeText).arg(mhz),
        QMessageBox::Yes|QMessageBox::Cancel,QMessageBox::Cancel)!=QMessageBox::Yes)return;
    if(prepared!=curveRevision_ || int(scope)!=ocFrequencyScope_->currentData().toInt() || ocFrequencyScope_->currentIndex()<0 ||
       ccdText!=ocCcd_->text() || coreText!=ocCore_->text() || mhzText!=ocMHz_->text()) {
        invalidateCurve();status_->setText("Inputs changed. Read OC capability again.");return;
    }
    invalidateCurve();const auto revision=curveRevision_;setEnabled(false);status_->setText("Checking capability and submitting manual OC frequency…");
    if(scope==AmdOcFrequencyScope::Cores) {
        auto *watcher=new QFutureWatcher<AmdOcCoreFrequenciesUpdate>(this);
        connect(watcher,&QFutureWatcher<AmdOcCoreFrequenciesUpdate>::finished,this,[this,watcher,revision,target,scopeText,mhz,ccd,coreMask]{
            const auto r=watcher->result();
            if(revision==curveRevision_) {
                append(table_,{"Requested target",scopeText});
                append(table_,{"Requested frequency (MHz)",QString::number(mhz)});
                append(table_,{"Attempted core mask",hexValue(r.attemptedMask,1)});
                append(table_,{"Accepted core mask",hexValue(r.acceptedMask,1)});
                append(table_,{"Stopped at core",r.failedCore<8?QString::number(r.failedCore):"None"});
                for(unsigned n=0;n<8;++n)if(coreMask & (1u<<n)) {
                    const auto &v=r.cores[n];
                    const QString state=v.accepted?"Firmware accepted":v.writeAttempted?"Attempted; not confirmed":"Not sent";
                    append(table_,{QString("CCD %1 / core %2").arg(ccd).arg(n),state+
                        ((r.visitedMask & (1u<<n))?QString(" · response %1 · %2").arg(hexValue(v.response,4)).arg(amdPboPhaseName(v.phase)):QString())});
                }
                append(table_,{"Current frequency readback","Unavailable / not verified"});
            }
            status_->setText((r.error?failure(r.error)+(r.attemptedMask?". Partial changes may remain; no automatic retry.":". No frequency setting sent."):
                QString("Firmware accepted selected cores at %1 MHz. Current frequencies and physical mapping remain unverified.").arg(mhz))+
                (revision==curveRevision_?" Read capability again before another edit.":QString(" Inputs changed; result belongs to CPU %1.").arg(target.cpu)));
            setEnabled(true);watcher->deleteLater();
        });
        const auto access=access_;const auto cancelled=cancelled_;
        watcher->setFuture(QtConcurrent::run([access,cancelled,target,before,ccd,coreMask,mhz]{
            AmdOcCoreFrequenciesUpdate out;
            const int e=access->transaction([&](HardwareSession &s){out=setShimadaOcCoreFrequencies(s,target,before.raw,unsigned(ccd),coreMask,unsigned(mhz));return out.error;},10000,cancelled.get());
            if(e)out.error=e;
            return out;
        }));
        return;
    }
    auto *watcher=new QFutureWatcher<AmdOcFrequencyUpdate>(this);
    connect(watcher,&QFutureWatcher<AmdOcFrequencyUpdate>::finished,this,[this,watcher,revision,target,scopeText,mhz]{
        const auto r=watcher->result();
        if(revision==curveRevision_) {
            append(table_,{"Requested target",scopeText});
            append(table_,{"Requested frequency (MHz)",QString::number(mhz)});
            append(table_,{"Setting command",r.accepted?"Firmware accepted":r.writeAttempted?"Attempted; not confirmed":"Not sent"});
            append(table_,{"Firmware response",hexValue(r.response,4)});
            append(table_,{"Current frequency readback","Unavailable / not verified"});
        }
        status_->setText((r.error?failure(r.error)+(r.writeAttempted?". Frequency may have changed; no automatic retry.":". No frequency setting sent."):
            QString("Firmware accepted %1 MHz. Current frequency and physical target mapping remain unverified.").arg(mhz))+
            (revision==curveRevision_?" Read capability again before another edit.":QString(" Inputs changed; result belongs to CPU %1.").arg(target.cpu)));
        setEnabled(true);watcher->deleteLater();
    });
    const auto access=access_;const auto cancelled=cancelled_;
    watcher->setFuture(QtConcurrent::run([access,cancelled,target,before,scope,ccd,core,mhz]{
        AmdOcFrequencyUpdate out;out.scope=scope;out.ccd=unsigned(ccd);out.core=unsigned(core);out.requestedMHz=unsigned(mhz);
        const int e=access->transaction([&](HardwareSession &s){out=setShimadaOcFrequency(s,target,before.raw,scope,unsigned(ccd),unsigned(core),unsigned(mhz));return out.error;},10000,cancelled.get());
        if(e)out.error=e;
        return out;
    }));
}
void AmdTuningPanel::readPboScalar() {
    using namespace octool::core;
    invalidateCurve();
    quint64 cpu = 0, bus = 0, device = 0, function = 0;
    const auto profile = SmuProfile(profile_->currentData().toInt());
    if ((profile != SmuProfile::Shimada && profile != SmuProfile::GraniteRidge) ||
        !parseNumber(cpu_->text(), 10, UINT32_MAX, cpu) || !parseNumber(bus_->text(), 16, 0, bus) ||
        !parseNumber(device_->text(), 16, 0, device) || !parseNumber(function_->text(), 16, 0, function)) {
        status_->setText("PBO scalar requires Shimada or Granite at 0000:00:00.0 and a valid logical CPU. No query sent."); return;
    }
    SmuTarget target; target.cpu = unsigned(cpu); target.profile = profile;
    const auto revision = curveRevision_;
    setEnabled(false); status_->setText("Reading PBO scalar…");
    auto *watcher = new QFutureWatcher<AmdPboScalar>(this);
    connect(watcher, &QFutureWatcher<AmdPboScalar>::finished, this, [this, watcher, target, revision] {
        const auto r = watcher->result();
        if (revision != curveRevision_) status_->setText("Inputs changed while reading. Read PBO scalar again.");
        else {
            const bool granite = target.profile == SmuProfile::GraniteRidge;
            const bool graniteWrite = !granite || (r.firmwareValid && isSupportedGraniteWriteSmuVersion(r.firmwareVersion));
            append(table_, {"PBO scalar raw", r.rawValid ? hexValue(r.raw, 4) : "—"});
            append(table_, {"PBO scalar multiplier", r.valid ? QString::number(r.multiplier, 'g', 9) : "Unavailable"});
            append(table_, {"Firmware response", hexValue(r.response, 4)});
            if (granite) {
                append(table_, {"Scalar firmware version",r.firmwareValid?hexValue(r.firmwareVersion,4):"Unavailable"});
                append(table_, {"Scalar capability word",r.capabilities.valid?hexValue(r.capabilities.raw,4):"Unavailable"});
                append(table_, {"Write available",
                    (r.valid && !r.error && graniteWrite && amdPboFmaxAvailable(r.capabilities.raw)) ? "Yes" :
                    (r.valid && !r.error && !graniteWrite) ? "No (read-only; writes require SMU 98.84.0)" : "No"});
            }
            if (r.error || !r.valid) status_->setText(failure(r.error ? r.error : -EIO) + " PBO scalar unavailable. Read again before editing.");
            else {
                pboSnapshot_ = r; pboTarget_ = target;
                if (granite && !graniteWrite) {
                    if (pboScalarApply_) pboScalarApply_->setEnabled(false);
                    status_->setText(QString("Granite Ridge SMU %1 (read-only). Stored PBO scalar read; writes are disabled and strictly require SMU 98.84.0 (0x00625400). Voltage and power are not measured.")
                        .arg(formatSmuVersion(r.firmwareVersion)));
                } else {
                    status_->setText(granite ?
                        "Granite scalar read. This is a stored policy; manual OC returns zero. Writes require PBO available and OC off. Firmware may clamp an accepted request; readback must match. Voltage and power are not measured." :
                        "PBO scalar read. This shared firmware setting is not a measured voltage or power value. Writes support integer multipliers 1..10; zero's policy meaning is unknown.");
                }
            }
        }
        setEnabled(true); watcher->deleteLater();
    });
    const auto access = access_; const auto cancelled = cancelled_;
    watcher->setFuture(QtConcurrent::run([access, cancelled, target] {
        AmdPboScalar out;
        const int error = access->transaction([&](HardwareSession &s) { out = readAmdPboScalar(s, target); return out.error; }, 10000, cancelled.get());
        if (error) { out.error = error; out.valid = false; }
        return out;
    }));
}
void AmdTuningPanel::applyPboScalar() {
    using namespace octool::core;
    if (!pboSnapshot_.valid || pboSnapshot_.error) { status_->setText("Read PBO scalar before applying a change."); return; }
    const auto target = pboTarget_; const auto before = pboSnapshot_; const auto prepared = curveRevision_;
    if (target.profile == SmuProfile::GraniteRidge &&
        (!before.firmwareValid || !isSupportedGraniteWriteSmuVersion(before.firmwareVersion))) {
        status_->setText(QString("Granite Ridge SMU %1 (read-only): PBO scalar writes strictly require SMU 98.84.0 (0x00625400). No setting sent.")
            .arg(before.firmwareValid ? formatSmuVersion(before.firmwareVersion) : QString("unknown")));
        return;
    }
    quint64 multiplier = 0;
    if (!parseNumber(pboScalar_->text(), 10, 10, multiplier) || !multiplier) {
        status_->setText("PBO scalar requires an integer multiplier 1..10."); return;
    }
    if (target.profile == SmuProfile::GraniteRidge &&
        (!before.capabilities.valid || !amdPboFmaxAvailable(before.capabilities.raw))) {
        status_->setText("Granite scalar changes require PBO available and manual OC disabled. No setting sent."); return;
    }
    if (QMessageBox::question(this, "Apply AMD PBO scalar",
        QString("%4 · logical CPU %1\nSet shared PBO scalar from %2 to %3?\n"
                "Changing this policy may increase voltage, power and heat. The old value will be checked and the result read back. No automatic OC enable, retry or rollback.")
            .arg(target.cpu).arg(before.multiplier, 0, 'g', 9).arg(multiplier)
            .arg(target.profile == SmuProfile::GraniteRidge?"Granite Ridge SMU 98.84.0":"Shimada family 1Ah/model 08h"),
        QMessageBox::Yes|QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Yes) return;
    if (prepared != curveRevision_) { status_->setText("Inputs changed. Read PBO scalar again."); return; }
    invalidateCurve(); const auto revision = curveRevision_;
    setEnabled(false); status_->setText("Comparing, updating and reading back PBO scalar…");
    auto *watcher = new QFutureWatcher<AmdPboScalarUpdate>(this);
    connect(watcher, &QFutureWatcher<AmdPboScalarUpdate>::finished, this, [this, watcher, revision, target] {
        const auto r = watcher->result();
        if (revision == curveRevision_) {
            append(table_, {"PBO scalar previous raw", r.before.rawValid ? hexValue(r.before.raw, 4) : "—"});
            append(table_, {"PBO scalar readback raw", r.after.rawValid ? hexValue(r.after.raw, 4) : "—"});
            append(table_, {"PBO scalar multiplier", r.after.valid ? QString::number(r.after.multiplier, 'g', 9) : "Unavailable"});
            append(table_, {"Setting command", r.unchanged ? "Unchanged; no setting sent" : r.accepted ? "Firmware accepted" : r.writeAttempted ? "Attempted; completion unknown" : "Not sent"});
            append(table_, {"Readback", r.verified && !r.error ? "Matched" : "Not verified"});
        }
        status_->setText((r.error ? failure(r.error) + QString(" Stopped at %1. ").arg(amdPboPhaseName(r.phase)) +
            (r.writeAttempted ? "The setting may have changed. No retry or rollback." : "No setting command sent.") :
            QString("PBO scalar %1; firmware readback matched. Physical voltage, power and stability are not measured.").arg(r.unchanged ? "unchanged" : "updated")) +
            (revision == curveRevision_ ? " Read again before another edit." : QString(" Inputs changed; result belongs to CPU %1. Read again.").arg(target.cpu)));
        setEnabled(true); watcher->deleteLater();
    });
    const auto access = access_; const auto cancelled = cancelled_;
    watcher->setFuture(QtConcurrent::run([access, cancelled, target, before, multiplier] {
        AmdPboScalarUpdate out;
        const int error = access->transaction([&](HardwareSession &s) { out = setAmdPboScalar(s, target, before.capabilities.raw, before.raw, unsigned(multiplier)); return out.error; }, 10000, cancelled.get());
        if (error) { out.error = error; out.verified = false; }
        return out;
    }));
}
void AmdTuningPanel::readCurve() {
    using namespace octool::core;
    invalidateCurve();
    quint64 cpu = 0, bus = 0, device = 0, function = 0, ccd = 0;
    unsigned coreMask = 0;
    if (profile_->currentData().toInt() != int(SmuProfile::Shimada) ||
        !parseNumber(cpu_->text(), 10, UINT32_MAX, cpu) || !parseNumber(bus_->text(), 16, 0, bus) ||
        !parseNumber(device_->text(), 16, 0, device) || !parseNumber(function_->text(), 16, 0, function) ||
        !parseNumber(curveCcd_->text(), 10, 15, ccd) || !parseAmdCurveCores(curveCore_->text().toStdString(), coreMask)) {
        status_->setText("Curve query requires Shimada at 0000:00:00.0, a valid logical CPU, decimal firmware CCD 0..15 and ascending core indices 0..7 (e.g. 0,2,7). No query sent.");
        return;
    }
    SmuTarget target; target.cpu = unsigned(cpu); target.profile = SmuProfile::Shimada;
    setEnabled(false); status_->setText("Reading curve for the specified firmware CCD/core…");
    const unsigned revision = curveRevision_;
    auto *watcher = new QFutureWatcher<AmdCurveSnapshot>(this);
    connect(watcher, &QFutureWatcher<AmdCurveSnapshot>::finished, this, [this, watcher, target, revision] {
        const auto r = watcher->result();
        if (revision != curveRevision_) {
            status_->setText("Inputs changed while reading. Read selected cores again.");
        } else if (r.error || !r.valid) {
            status_->setText(failure(r.error ? r.error : -EIO) +
                " Curve value unavailable. No retry performed.");
        } else {
            curveSnapshot_ = r; curveTarget_ = target;
            const bool single = !(r.coreMask & (r.coreMask-1));
            append(table_, {"Firmware CCD", QString::number(r.ccd)});
            for (unsigned core = 0; core < 8; ++core) if (r.coreMask & (1u << core)) {
                const qint64 raw = r.raw[core] <= 0x7fffffffu ? qint64(r.raw[core]) : qint64(r.raw[core]) - (Q_INT64_C(1) << 32);
                if (single) {
                    append(table_, {"Firmware core in CCD", QString::number(core)});
                    append(table_, {"Firmware response", hexValue(1, 4)});
                    append(table_, {"Curve raw (hex)", hexValue(r.raw[core], 4)});
                    append(table_, {"Curve raw (signed decimal)", QString::number(raw)});
                } else append(table_, {QString("Firmware core %1").arg(core), QString("%1 · signed %2").arg(hexValue(r.raw[core], 4)).arg(raw)});
            }
            status_->setText("Curve query completed. Raw firmware value, not mV. Physical-core mapping is unverified. Review selected cores and count before applying.");
        }
        setEnabled(true); watcher->deleteLater();
    });
    const auto access = access_; const auto cancelled = cancelled_;
    watcher->setFuture(QtConcurrent::run([access, cancelled, target, ccd, coreMask] {
        AmdCurveSnapshot out;
        const int error = access->transaction([&](HardwareSession &s) {
            out = readShimadaCurves(s, target, unsigned(ccd), coreMask); return out.error;
        }, 10000, cancelled.get());
        if (error) { out.error = error; out.valid = false; out.raw = {}; }
        return out;
    }));
}
void AmdTuningPanel::applyCurve() {
    using namespace octool::core;
    if (!curveSnapshot_.valid) { status_->setText("Read selected cores before applying a curve count."); return; }
    bool ok = false; const int margin = curveMargin_->text().toInt(&ok, 10);
    if (!ok || margin < -50 || margin > 50) { status_->setText("Curve margin requires an integer CO count -50..50, not mV."); return; }
    const auto expected = curveSnapshot_; const auto target = curveTarget_; const unsigned revision = curveRevision_;
    QStringList cores;
    for (unsigned core = 0; core < 8; ++core) if (expected.coreMask & (1u << core)) cores << QString::number(core);
    if (QMessageBox::question(this, "Apply AMD curve counts",
        QString("Shimada family 1Ah/model 08h · logical CPU %1\nFirmware CCD %2 · cores %3\nNew CO count: %4 (not mV)\n"
                "Firmware indices are entered manually; physical-core mapping is unverified.\n"
                "Old values will be rechecked, then each change read back. Stops on first failure; earlier changes may remain. No automatic retry or rollback.")
            .arg(target.cpu).arg(expected.ccd).arg(cores.join(",")).arg(margin),
        QMessageBox::Yes|QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Yes) return;
    if (revision != curveRevision_) { status_->setText("Inputs changed. Read selected cores again."); return; }
    curveSnapshot_ = {}; table_->setRowCount(0); setEnabled(false); status_->setText("Rechecking and updating selected curve counts…");
    auto *watcher = new QFutureWatcher<AmdCurveUpdate>(this);
    connect(watcher, &QFutureWatcher<AmdCurveUpdate>::finished, this, [this, watcher, expected, revision] {
        const auto r = watcher->result();
        if (revision == curveRevision_) {
            append(table_, {"Firmware CCD", QString::number(expected.ccd)});
            for (unsigned core = 0; core < 8; ++core) if (expected.coreMask & (1u << core)) {
                const unsigned bit = 1u << core;
                const QString state = r.unchangedMask & bit ? "Unchanged; rechecked" : r.verifiedMask & bit ? "Readback matched" :
                    r.acceptedMask & bit ? "Accepted; readback not confirmed" : r.attemptedMask & bit ? "Attempted; not confirmed" : "No setting command sent";
                append(table_, {QString("Firmware core %1").arg(core), state});
                if (r.beforeMask & bit) append(table_, {QString("Core %1 previous raw").arg(core), hexValue(r.before[core], 4)});
                if (r.afterMask & bit) append(table_, {QString("Core %1 readback raw").arg(core), hexValue(r.after[core], 4)});
            }
        }
        status_->setText((r.error ? failure(r.error) + QString(" Stopped at %1, core %2. Earlier changes may remain. No retry or rollback.")
            .arg(amdCurvePhaseName(r.phase)).arg(r.core < 8 ? QString::number(r.core) : "—") :
            QString("Selected curve counts verified by firmware readback. Physical voltage, stability and physical-core mapping are not measured.")) +
            (revision == curveRevision_ ? " Read again before another edit." : " Inputs changed; read selected cores again."));
        setEnabled(true); watcher->deleteLater();
    });
    const auto access = access_; const auto cancelled = cancelled_;
    watcher->setFuture(QtConcurrent::run([access, cancelled, target, expected, margin] {
        AmdCurveUpdate out;
        const int error = access->transaction([&](HardwareSession &s) { out = setShimadaCurves(s, target, expected, margin); return out.error; }, 10000, cancelled.get());
        if (error) out.error = error;
        return out;
    }));
}
bool AmdTuningPanel::loadCoreStatusRecord(const QString &path, const QString &pmPath) {
    using namespace octool::core;
    if(!isEnabled())return false;
    invalidateCurve();topologyRecord_.clear();findChild<QPushButton*>("smuTopologyCompare")->setEnabled(false);
    std::vector<std::uint8_t> bytes;
    const bool list = coreStatusInput_->currentData().toBool();
    const int error=octool::platform::readBoundedFile(QFile::encodeName(path).toStdString(),bytes,list ? GraniteHobListMaxBytes : 528);
    if(error) {status_->setText("Cannot read core-status record: "+failure(error));return false;}
    if (list) {
        coreStatusLookupSummary_ = hobLookupDetails(bytes);
        const auto found = locateAmdGraniteCoreStatus(bytes);
        if (found.error) {
            coreStatusSummary_ = QString::fromLatin1(found.detail) + coreStatusLookupSummary_;
            status_->setText(coreStatusSummary_);
            return false;
        }
        coreStatusRecord_ = found.status;
        coreStatusRecordOffset_ = int(found.recordOffset);
    } else coreStatusRecord_ = decodeAmdGraniteCoreStatus(bytes);
    if(coreStatusRecord_.error || !coreStatusRecord_.valid) {
        status_->setText("Invalid reference core-status GUID HOB. A complete, consistent 528-byte record is required. Previous results cleared.");return false;
    }
    if (!pmPath.isEmpty()) {
        if (!coreStatusPmVersion_->currentData().toUInt()) { status_->setText("Select the PM table version."); return false; }
        const int pmError = octool::platform::readBoundedFile(QFile::encodeName(pmPath).toStdString(), coreStatusPmBytes_, GraniteHobPmMaxBytes);
        if (pmError || coreStatusPmBytes_.empty()) {
            invalidateCurve();
            status_->setText(pmError ? "Cannot read PM table: " + failure(pmError) : QString("The PM table file is empty."));
            return false;
        }
    }
    return showCoreStatusRecord();
}
bool AmdTuningPanel::showCoreStatusRecord() {
    using namespace octool::core;
    const auto &status = coreStatusRecord_;
    const auto pmVersion = coreStatusPmVersion_->currentData().toUInt();
    const auto pmSlots = pmVersion ? amdGranitePmSlotLayout(pmVersion, status.presenceMask) : AmdGranitePmSlotLayout{};
    const bool paired = !coreStatusPmBytes_.empty();
    const bool byTarget = paired && coreStatusPmRowType_->currentData().toBool();
    const auto index = unsigned(coreStatusPmRow_->value());
    const auto row = paired && !byTarget ? compareAmdGraniteHobPmRow(status, coreStatusPmBytes_, pmVersion, index)
                                         : AmdGraniteHobPmRow{};
    const auto targetRow = byTarget ? compareAmdGraniteHobPmTargetRow(status, coreStatusPmBytes_, pmVersion, index)
                                    : AmdGraniteHobPmTargetRow{};
    if (pmSlots.error || row.error || targetRow.error) {
        const auto message = QString::fromLatin1(pmSlots.error ? pmSlots.detail : row.error ? row.detail : targetRow.detail);
        const auto services = granitePmCommonWordsSummary(targetRow.commonServiceWords);
        invalidateCurve();
        status_->setText(message + ". Previous results cleared." +
                         (services.empty() ? QString() : "\n" + QString::fromStdString(services)));
        return false;
    }
    table_->setRowCount(0);
    if (byTarget) {
        const QStringList headers{"Firmware target", "Present in record", "PM CCD slot", "PM byte offset", "PM raw word"};
        table_->setColumnCount(headers.size());
        table_->setHorizontalHeaderLabels(headers);
        for (const auto &target : status.targets) {
            const auto &cell = targetRow.targets[target.index];
            const bool mapped = cell.pmSlot >= 0;
            append(table_, {QString::number(target.index), target.present ? "Yes" : "No",
                mapped ? QString::number(cell.pmSlot) : QString("—"),
                mapped ? hexValue(cell.byteOffset, 4) : QString("—"), mapped ? hexValue(cell.raw, 4) : QString("—")});
        }
        coreStatusSummary_ = QString("PM target row %1 · MP5 source %2 · accumulator offset %3 · %4 · post-average multiplier %5")
            .arg(targetRow.row).arg(hexValue(targetRow.mp5SourceAddress, 4)).arg(hexValue(targetRow.accumulatorOffset, 2))
            .arg(QString::fromLatin1(targetRow.sourceOperation)).arg(targetRow.postAverageMultiplier);
        const auto &tag = targetRow.commonPowerTag;
        coreStatusSummary_ += "\n" + QString::fromStdString(granitePmCommonWordsSummary(targetRow.commonServiceWords));
        coreStatusSummary_ += QString("\nPM word 295 at byte 1180: %1 · firmware label %2. Physical power source unverified.")
            .arg(QString::fromStdString(tag.bytesHex),
                 tag.label.empty() ? QString("unknown") : QString("'%1'").arg(QString::fromStdString(tag.label)));
        if (*targetRow.legacyQuirk) coreStatusSummary_ += "\nlegacy_quirk: " + QString::fromLatin1(targetRow.legacyQuirk);
        if (coreStatusRecordOffset_ >= 0)
            coreStatusSummary_ += QString("\nFirst matching HOB at byte offset %1.").arg(coreStatusRecordOffset_);
        coreStatusSummary_ += "\nSame-boot pairing and physical CCD identity are unverified.";
        coreStatusSummary_ += coreStatusLookupSummary_;
        status_->setText(coreStatusSummary_);
        return true;
    }
    QStringList headers{"Firmware target","Present in record","Disabled mask (low 8)","Enabled mask (low 8)",
        "Local core bit","Raw state","Recorded state"};
    if (pmVersion) headers << "Reference PM CCD slot" << "Reference PM core slot";
    if (paired) headers << "PM byte offset" << "PM raw word" << "PEI display";
    table_->setColumnCount(int(headers.size()));
    table_->setHorizontalHeaderLabels(headers);
    for(const auto &target:status.targets)for(unsigned core=0;core<8;++core) {
        const QString state=!target.present?"Absent target (fill value)":target.states[core]==0?"Excluded by fuse mask":
            target.states[core]==1?"Enabled in register":"Not enabled in register";
        QStringList cells{QString::number(target.index),target.present?"Yes":"No",hexValue(target.disabledMask,1),hexValue(target.enabledMask,1),
            QString::number(core),QString::number(target.states[core]),state};
        if (pmVersion) {
            const int slot = pmSlots.targetSlots[target.index];
            cells << (slot >= 0 ? QString::number(slot) : QString("—"))
                  << (slot >= 0 ? QString::number(8 * slot + int(core)) : QString("—"));
        }
        if (paired) {
            const auto &cell = row.targets[target.index][core];
            const auto token = amdGraniteCoreDisplayToken(target.present, target.states[core]);
            cells << (cell.pmSlot >= 0 ? hexValue(cell.byteOffset, 4) : QString("—"))
                  << (cell.pmSlot >= 0 ? hexValue(cell.raw, 4) : QString("—"))
                  << (token ? QString::fromLatin1(token) : QString("—"));
        }
        append(table_, cells);
        const QString note=QString("Target %1: disabled/enabled mask overlap %2. Fuse exclusion has priority; overlapping raw bits are retained. ")
            .arg(target.index).arg(hexValue(target.overlapMask,1))+
            (pmVersion ? "Reference PM slots follow the HOB presence mask and selected format." :
                "Local firmware coordinates only; this record does not identify PM slots, APIC IDs or OS CPUs.");
        for(int column=0;column<table_->columnCount();++column)table_->item(table_->rowCount()-1,column)->setToolTip(note);
    }
    coreStatusSummary_ = QString("Offline caller-supplied core-status HOB · 528 bytes (524 requested, 4 padding) · presence %1. "
        "Opaque flags: fuse bit-8 OR %2; inverse control bit-8 OR %3. Mask overlap target 0 / 1: %4 / %5.\n"
        "The record retains only low-8 masks; the SMU mapper uses low-16 masks. These flags use bit 8, while the mapper's SMT input uses bit 10. "
        "Origin, runtime provider and PM / physical CCD / APIC / OS CPU binding remain unverified. Absent-target rows are fill values. No hardware access or edit preparation.")
        .arg(hexValue(status.presenceMask,1)).arg(status.fuseFlag).arg(status.inverseControlFlag)
        .arg(hexValue(status.targets[0].overlapMask,1)).arg(hexValue(status.targets[1].overlapMask,1));
    if (pmVersion) coreStatusSummary_ += QString("\nReference PM %1 · %2 CCD slot(s) derived from HOB presence. A same-boot match to a PM capture is unverified.")
        .arg(hexValue(pmVersion, 3)).arg(pmSlots.width);
    if (coreStatusRecordOffset_ >= 0)
        coreStatusSummary_ += QString("\nFirst matching HOB at byte offset %1.").arg(coreStatusRecordOffset_);
    coreStatusSummary_ += QString("\nPEI count of states 1 and 2: %1.").arg(status.consumerNonzeroStates);
    if (paired) coreStatusSummary_ += QString(" Displaying raw 32-bit words from PM row %1.").arg(row.row);
    coreStatusSummary_ += coreStatusLookupSummary_;
    status_->setText(coreStatusSummary_);
    return true;
}
bool AmdTuningPanel::loadTopologyRecord(const QString &path, const QString &descriptorPath) {
    using namespace octool::core;
    // The public loader also refuses calls during an outstanding hardware read.
    if(!isEnabled()) return false;
    invalidateCurve(); table_->setRowCount(0); topologyRecord_.clear();
    findChild<QPushButton*>("smuTopologyCompare")->setEnabled(false);
    const auto input=topologyInstance_->text().trimmed();
    quint64 value=0;
    if(!input.isEmpty() && !parseNumber(input,input.startsWith("0x",Qt::CaseInsensitive)?16:10,UINT32_MAX,value)) {
        status_->setText("Invalid APOB instance. Enter a 32-bit unsigned value in decimal or 0x hexadecimal.");
        return false;
    }
    const auto instance=std::uint32_t(value);
    std::vector<std::uint8_t> bytes;
    const int error=octool::platform::readBoundedFile(path.toStdString(),bytes,1048576);
    if(error) { status_->setText("Cannot read topology record: "+failure(error)); return false; }
    AmdApobTopology t;
    QString lookupDetails;
    if (!descriptorPath.isEmpty()) {
        std::vector<std::uint8_t> list;
        const auto error = octool::platform::readBoundedFile(QFile::encodeName(descriptorPath).toStdString(), list, GraniteHobListMaxBytes);
        if (error) { status_->setText("Cannot read descriptor HOB list: " + failure(error)); return false; }
        lookupDetails = hobLookupDetails(list);
        const auto pair = compareAmdGraniteApobDescriptor(list, bytes, input.isEmpty() ? nullptr : &instance);
        if (pair.descriptorFound) {
            append(table_, {"Descriptor HOB offset", QString::number(qulonglong(pair.descriptorOffset))});
            append(table_, {"Descriptor support byte", hexValue(pair.support, 1)});
            append(table_, {"Descriptor address", hexValue(pair.pointer, 8)});
            append(table_, {"Declared / captured bytes", QString("%1 / %2").arg(pair.declaredBytes).arg(qulonglong(pair.capturedBytes))});
        } else if (pair.descriptorPrefix.capturedBytes) {
            const auto &prefix = pair.descriptorPrefix;
            append(table_, {"Descriptor HOB offset", QString::number(qulonglong(prefix.offset))});
            append(table_, {"Captured / declared HOB bytes",
                QString("%1 / %2").arg(qulonglong(prefix.capturedBytes)).arg(qulonglong(prefix.hobLength))});
            if (prefix.hasSupport()) append(table_, {"Descriptor support byte", hexValue(prefix.support, 1)});
            if (prefix.hasDeclaredBytes()) append(table_, {"Declared APOB bytes", QString::number(prefix.declaredBytes)});
            append(table_, {"Descriptor address", prefix.hasPointer() ? hexValue(prefix.pointer, 8) : QString("Incomplete")});
            append(table_, {"Firmware support gate", QString::fromLatin1(prefix.providerSupportGate())});
        }
        if (pair.error) { status_->setText(QString::fromStdString(pair.detail) + lookupDetails); return false; }
        t = pair.topology;
    } else t=decodeAmdApobTopology(bytes,input.isEmpty()?nullptr:&instance);
    if(t.error) { status_->setText(QString::fromStdString(t.detail)); return false; }
    topologyRecordInstance_=t.instance;
    topologyRecord_=std::move(bytes); findChild<QPushButton*>("smuTopologyCompare")->setEnabled(true);
    if(t.container) {
        append(table_,{"APOB container version",QString::number(t.containerVersion)});
        append(table_,{"Container records",QString::number(t.containerRecords)});
        append(table_,{"Selected record offset",QString::number(qulonglong(t.recordOffset))});
    }
    append(table_,{"Record instance",QString::number(t.instance)});
    append(table_,{"Unparsed extension bytes",QString::number(qulonglong(t.extensionBytes))});
    append(table_,{"Duplicate IDs within a parent",QString::number(t.duplicateIds)});
    append(table_,{"Non-prefix thread flags",QString::number(t.nonPrefixThreadFlags)});
    for(const auto &g:t.groups) {
        const auto group=QString("Firmware group %1").arg(g.ordinal);
        append(table_,{group,QString("Stored ID %1").arg(g.storedId)});
        for(const auto &s:g.subgroups) {
            const auto sub=group+QString(" / subgroup %1").arg(s.ordinal);
            append(table_,{sub,QString("Stored ID %1").arg(s.storedId)});
            for(const auto &c:s.cores) append(table_,{sub+QString(" / core entry %1").arg(c.ordinal),
                QString("Stored ID %1 · thread flags [%2, %3] · enabled prefix %4")
                    .arg(c.storedId).arg(c.threadFlags[0]).arg(c.threadFlags[1]).arg(c.threadCount)});
        }
    }
    append(table_,{"Reference initial thread prefix",QString::number(t.referenceThreadStride)});
    append(table_,{"Entries with a different thread prefix",QString::number(t.differentThreadPrefixes)});
    append(table_,{"Reference target candidates",QString("%1 candidates · A: %2 duplicates · B: %3 duplicates")
        .arg(qulonglong(t.referenceRoutes.size())).arg(t.referenceRouteAliases[0]).arg(t.referenceRouteAliases[1])});
    QStringList routes;
    for(const auto &r:t.referenceRoutes) routes << QString("Group %1 / subgroup %2 / core entry %3 / flag %4: A %5, B %6, bit %7")
        .arg(r.group).arg(r.subgroup).arg(r.core).arg(r.thread)
        .arg(hexValue(r.providerAAddress,4)).arg(hexValue(r.providerBAddress,4)).arg(r.bit);
    const auto note=QString("Two different reference providers; neither is selected. These are register selectors, not physical CCD/OS CPU/PM identities. No register access.\n")+routes.join('\n');
    table_->item(table_->rowCount()-1,0)->setToolTip(note);
    table_->item(table_->rowCount()-1,1)->setToolTip(note);
    status_->setText("Offline reference-layout record. Origin, HMAC and physical/OS/PM mappings remain unverified. Reference providers A/B use different target selectors; neither is selected. Stored IDs and thread flags are preserved. No hardware access performed.");
    if (!descriptorPath.isEmpty()) status_->setText(status_->text() + "\nSame-boot pairing is unverified." + lookupDetails);
    return true;
}
void AmdTuningPanel::readTopology() {
    using namespace octool::core;
    invalidateCurve();
    quint64 cpu=0;
    if(!parseNumber(cpu_->text(),10,UINT32_MAX,cpu)) { table_->setRowCount(0); status_->setText("Invalid logical CPU."); return; }
    table_->setRowCount(0); setEnabled(false); status_->setText("Reading selected CPU topology…");
    const bool includeL3=findChild<QCheckBox*>("smuTopologyL3")->isChecked();
    auto *watcher=new QFutureWatcher<AmdTopology>(this);
    connect(watcher,&QFutureWatcher<AmdTopology>::finished,this,[this,watcher] {
        const auto t=watcher->result(); setEnabled(true);
        if(t.error) status_->setText(failure(t.error)+" Extended AMD topology is unavailable or inconsistent; no firmware target inferred.");
        else {
            append(table_,{"Logical CPU",QString::number(t.cpu)});
            append(table_,{"Extended APIC ID",hexValue(t.apicId,4)});
            append(table_,{"CPUID socket ID",QString::number(t.socketId)});
            append(table_,{t.ccdLevelType==2?"CPUID CCD within socket (Complex level)":"CPUID CCD within socket",QString::number(t.ccdInSocket)});
            append(table_,{"CPUID core within CCD",QString::number(t.coreInCcd)});
            append(table_,{"Thread within core",QString::number(t.threadInCore)});
            if(t.l3Valid) {
                append(table_,{"L3 capacity",QString("%1 MiB (%2 bytes)").arg(double(t.l3.bytes)/1048576.0).arg(qulonglong(t.l3.bytes))});
                append(table_,{"CPUID L3 sharing ID",QString::number(t.l3.cacheId)});
                append(table_,{"L3 sharing capacity",QString("%1 logical processors (capacity, not online count)").arg(t.l3.sharingCapacity)});
            }
            for(const auto &l:t.levels) append(table_,{QString("CPUID level %1").arg(l.type),
                QString("%1 logical processors · APIC shift %2 · global ID %3").arg(l.logicalCount).arg(l.shift).arg(l.globalId)});
            status_->setText("CPUID topology read. Sparse IDs are preserved. Firmware CCD/core mapping is not assumed; no command was prepared or sent.");
            if(t.redundantCcdLevel) status_->setText(status_->text()+" The reported CCD and Complex boundaries agree.");
        }
        watcher->deleteLater();
    });
    const auto access=access_; const auto cancelled=cancelled_;
    watcher->setFuture(QtConcurrent::run([access,cancelled,cpu,includeL3] {
        AmdTopology out;
        const int error=access->transaction([&](HardwareSession &s) { out=readAmdTopology(s,unsigned(cpu),includeL3); return out.error; },10000,cancelled.get());
        if(error) out.error=error;
        return out;
    }));
}
void AmdTuningPanel::readTopologyCatalog() {
    using namespace octool::core;
    invalidateCurve(); table_->setRowCount(0); setEnabled(false);
    status_->setText("Reading topology for CPUs available to this process…");
    const bool includeL3=findChild<QCheckBox*>("smuTopologyL3")->isChecked();
    auto *watcher=new QFutureWatcher<AmdTopologyCatalog>(this);
    connect(watcher,&QFutureWatcher<AmdTopologyCatalog>::finished,this,[this,watcher] {
        const auto catalog=watcher->result(); setEnabled(true); table_->setRowCount(0);
        if(catalog.error) status_->setText(failure(catalog.error)+" CPU catalog discarded: a CPU, cache or allowed CPU set was unavailable or inconsistent.");
        else {
            for(const auto &t:catalog.cpus) {
                QString value=QString("APIC %1 · socket %2 · CCD %3 · core %4 · thread %5")
                    .arg(hexValue(t.apicId,4)).arg(t.socketId).arg(t.ccdInSocket).arg(t.coreInCcd).arg(t.threadInCore);
                if(t.l3Valid) value+=QString(" · L3 %1 MiB · cache ID %2").arg(double(t.l3.bytes)/1048576.0).arg(t.l3.cacheId);
                if(t.redundantCcdLevel) value+=" · CCD/Complex boundaries agree";
                append(table_,{QString("OS CPU %1").arg(t.cpu),value});
            }
            status_->setText(QString("%1 available CPUs read and rechecked. OS CPU IDs map to CPUID CCD/core/thread IDs; L3 capacity is reported when requested. PM slots and firmware targets are not bound to these IDs. CPUs outside this process's allowed set are omitted.").arg(qulonglong(catalog.cpus.size())));
        }
        watcher->deleteLater();
    });
    const auto access=access_; const auto cancelled=cancelled_;
    watcher->setFuture(QtConcurrent::run([access,cancelled,includeL3] {
        AmdTopologyCatalog out; out.l3Requested=includeL3;
        const auto before=octool::platform::systemInfo(); out.requestedCpus=before.allowedCpus;
        if(before.affinityError) { out.error=before.affinityError; return out; }
        const int error=access->transaction([&](HardwareSession &s) {
            out=readAmdTopologyCatalog(s,before.allowedCpus,includeL3); return out.error;
        },10000,cancelled.get());
        if(error) out.error=error;
        const auto after=octool::platform::systemInfo();
        if(!out.error && (after.affinityError || before.allowedCpus!=after.allowedCpus))
            out.error=after.affinityError?after.affinityError:-EAGAIN;
        if(out.error) { out.cpus.clear(); out.rechecked=false; }
        return out;
    }));
}
void AmdTuningPanel::compareTopologyRecord() {
    using namespace octool::core;
    if(!isEnabled() || topologyRecord_.empty()) return;
    invalidateCurve();
    const auto instance=topologyRecordInstance_;
    if(instance) { status_->setText("Comparison discarded. Reference comparison requires instance 0."); return; }
    setEnabled(false);
    status_->setText("Comparing file reference APIC IDs with available OS CPUs…");
    const bool includeL3=findChild<QCheckBox*>("smuTopologyL3")->isChecked();
    auto *watcher=new QFutureWatcher<AmdApobComparison>(this);
    connect(watcher,&QFutureWatcher<AmdApobComparison>::finished,this,[this,watcher] {
        const auto r=watcher->result(); setEnabled(true); table_->setRowCount(0);
        if(topologyRecord_.empty()) { watcher->deleteLater(); return; }
        if(r.error) status_->setText(failure(r.error)+" Comparison discarded. "+QString::fromStdString(r.detail));
        else {
            append(table_,{"Reference comparison",QString("%1 matched · %2 APICs absent from available CPUs · %3 OS CPUs unmatched")
                .arg(r.matched).arg(r.missingApics).arg(qulonglong(r.unmatchedCpus.size()))});
            for(const auto &c:r.candidates) {
                const auto label=QString("Group %1 / subgroup %2 / core entry %3 / thread %4").arg(c.group).arg(c.subgroup).arg(c.core).arg(c.thread);
                QString value=QString("Reference APIC %1 · ").arg(hexValue(c.apicId,4));
                if(c.matched) {
                    value+=QString("OS CPU %1").arg(c.cpu);
                    for(const auto &t:r.catalog.cpus) if(t.cpu==c.cpu && t.l3Valid)
                        value+=QString(" · L3 %1 MiB · CPUID cache ID %2").arg(double(t.l3.bytes)/1048576.0).arg(t.l3.cacheId);
                } else value+="absent from available OS CPUs";
                append(table_,{label,value});
                table_->item(table_->rowCount()-1,0)->setToolTip(QString("Stored IDs: group %1, subgroup %2, core %3. Reference APIC calculation uses entry positions, not these stored IDs.")
                    .arg(c.storedGroup).arg(c.storedSubgroup).arg(c.storedCore));
            }
            for(unsigned cpu:r.unmatchedCpus) append(table_,{QString("OS CPU %1").arg(cpu),"No matching reference APIC candidate"});
            status_->setText(QString(r.completeReferenceMatch?"Reference APIC sets agree. ":"Reference APIC sets differ or the available CPU set is partial. ")+
                "CPUID inputs rechecked. File origin and installed firmware provider remain unverified; physical targets and PM slots are not bound. No settings prepared or sent.");
        }
        watcher->deleteLater();
    });
    const auto access=access_; const auto cancelled=cancelled_; const auto bytes=topologyRecord_;
    watcher->setFuture(QtConcurrent::run([access,cancelled,bytes,includeL3,instance] {
        AmdApobComparison out; const auto before=octool::platform::systemInfo();
        int error=before.affinityError;
        if(!error) error=access->transaction([&](HardwareSession &s) {
            out=readAmdApobComparison(s,bytes,before.allowedCpus,includeL3,&instance); return out.error;
        },10000,cancelled.get());
        const auto after=octool::platform::systemInfo();
        if(!error && (after.affinityError || before.allowedCpus!=after.allowedCpus))
            error=after.affinityError?after.affinityError:-EAGAIN;
        if(error) {
            const auto detail=out.detail; out=AmdApobComparison{}; out.error=error; out.catalog.error=error;
            out.detail=detail.empty()?"Available CPU set changed or could not be read.":detail;
        }
        return out;
    }));
}
void AmdTuningPanel::submit(SmuAction action) {
    using namespace octool::core;
    SmuTarget target; target.profile = SmuProfile(profile_->currentData().toInt());
    quint64 cpu, bus, device, function;
    if (!parseNumber(cpu_->text(),10,UINT32_MAX,cpu) || !parseNumber(bus_->text(),16,255,bus) ||
        !parseNumber(device_->text(),16,31,device) || !parseNumber(function_->text(),16,7,function)) { status_->setText("Invalid CPU or PCI target."); return; }
    target.cpu = unsigned(cpu); target.bus = unsigned(bus); target.device = unsigned(device); target.function = unsigned(function);
    SmuCommand command; command.message = std::uint32_t(command_->currentData().toUInt());
    if (action == SmuAction::Read) {
        if (command_->currentIndex() < 0 || !allowedSmuReadMessage(target.profile, command.message)) {
            status_->setText("Selected command is not a read-only SMU query. No command sent."); return;
        }
    } else if (action == SmuAction::Send && target.profile == SmuProfile::GraniteRidge) {
        status_->setText("Generic SMU send is disabled for Granite Ridge. Use Read (read-only) or dedicated PBO controls."); return;
    }
    QString arguments;
    if (action != SmuAction::Read) {
        for (unsigned i = 0; i < 6; ++i) { quint64 value;
            if (!parseNumber(args_[i]->text(),16,UINT32_MAX,value)) { status_->setText("Invalid 32-bit hexadecimal argument."); return; }
            command.args[i] = std::uint32_t(value); arguments += hexValue(value,4)+" ";
        }
    }
    if (action == SmuAction::Send && QMessageBox::question(this,"Send AMD firmware command",QString("%1\nTarget 0000:%2:%3.%4\n%5\nArguments: %6\nThis sends a firmware command; no automatic retry or rollback.")
        .arg(profile_->currentText()).arg(bus,2,16,QChar('0')).arg(device,2,16,QChar('0')).arg(function,0,16)
        .arg(command_->currentText()).arg(arguments),QMessageBox::Yes|QMessageBox::Cancel,QMessageBox::Cancel) != QMessageBox::Yes) return;
    invalidateCurve();
    struct Result { SmuProbe probe; SmuReply reply; int error = 0; };
    table_->setRowCount(0); setEnabled(false);
    status_->setText(action == SmuAction::Probe ? "Checking identity…" :
        action == SmuAction::Read ? "Reading read-only SMU status…" : "Waiting for firmware…");
    auto *watcher = new QFutureWatcher<Result>(this);
    connect(watcher,&QFutureWatcher<Result>::finished,this,[this,watcher,action,command] {
        const auto r=watcher->result(); const auto &id=r.probe.identity;
        append(table_,{"CPU",QString("Family %1h / model %2h / stepping %3").arg(id.family,0,16).arg(id.model,0,16).arg(id.stepping)});
        append(table_,{"PCI identity",hexValue(r.probe.pciIdentity,4)});
        if (action == SmuAction::Read) {
            append(table_,{"Command",hexValue(command.message,4)});
            append(table_,{"Firmware response",hexValue(r.reply.response,4)});
            if (!r.error) for (unsigned i=0;i<6;++i) append(table_,{QString("Arg%1").arg(i),hexValue(r.reply.args[i],4)});
        } else if (action == SmuAction::Send) {
            append(table_,{"Firmware response",hexValue(r.reply.response,4)});
            if (!r.error) for (unsigned i=0;i<6;++i) append(table_,{QString("Arg%1").arg(i),hexValue(r.reply.args[i],4)});
        }
        status_->setText((r.error ? failure(r.error) :
            action == SmuAction::Probe ? QString("CPU family and PCI ID match the selected original profile. No command sent.") :
            action == SmuAction::Read ? QString("Read-only SMU query accepted (response 1). No tuning change requested.") :
            QString("Firmware accepted the command (response 1). Hardware effect is not measured."))+
            QString(r.error && r.reply.messageAttempted ? " Command completion may be unknown; no retry performed." : ""));
        setEnabled(true); watcher->deleteLater();
    });
    auto access=access_; auto cancelled=cancelled_;
    watcher->setFuture(QtConcurrent::run([access,cancelled,target,command,action] {
        Result out; out.error=access->transaction([&](HardwareSession &s) {
            out.probe=probeSmu(s,target); if (out.probe.error) return out.probe.error;
            if (action == SmuAction::Read) { out.reply=readSmu(s,target,command.message); return out.reply.error; }
            if (action == SmuAction::Send) { out.reply=sendSmu(s,target,command); return out.reply.error; }
            return 0;
        },10000,cancelled.get()); return out;
    }));
}
MemoryBoardPanel::MemoryBoardPanel(QWidget *parent) : QWidget(parent) {
    setObjectName("memoryBoard");
    auto *outer = new QVBoxLayout(this);
    pages_ = new QTabWidget(this);
    outer->addWidget(pages_);
    auto *inventory = new QWidget(pages_);
    pages_->addTab(inventory, "Inventory / SPD");
    auto *layout = new QVBoxLayout(inventory);
    description("Memory and motherboard · BIOS identity, kernel sensors and DDR4 / DDR5 SPD\n"
        "SPD describes the module, not the currently trained timings. Sensors depend on the installed kernel driver. "
        "DDR4 XMP 2.0, DDR5 XMP 3.0 and EXPO 1.0 / 1.1 basic profiles show stored voltages and timings. "
        "XMP 3.0 secondary timings include separate ps and nCK lower limits. "
        "CAS support lists and XMP command rates describe stored requirements. "
        "Base SPD also includes write delays and revision-specific secondary timings. "
        "Supported geometry includes stacked packages and confirmed DDR4/DDR5 mixed-rank layouts; XMP 2.0 reports recommended DIMMs per channel. "
        "XMP 2.0 has no profile checksum; DDR5 profiles include CRC checks. "
        "XMP user slots and stored EXPO enhanced timings are readable; their enablement is unknown. "
        "Open Original board panel to replay a board capture.",layout,this);
    auto *buttons=new QHBoxLayout; auto *read=new QPushButton("Read once",this); read->setObjectName("inventoryRead"); buttons->addWidget(read);
    auto *open=new QPushButton("Open SPD dump…",this); open->setObjectName("spdOpen"); buttons->addWidget(open); layout->addLayout(buttons);
    table_=table({"Device", "Item", "Value", "Unit", "Status", "Source"},this,layout); table_->setObjectName("inventoryTable");
    status_=description("Ready. No inventory scan has been performed.",layout,this); status_->setObjectName("inventoryStatus");
    copyButton(this,buttons,table_,status_);
    connect(read,&QPushButton::clicked,this,[this] { refresh(); });
    connect(open,&QPushButton::clicked,this,[this] {
        const QString path=QFileDialog::getOpenFileName(this,"Open binary SPD dump",{},"SPD dump (*.bin *.spd);;All files (*)"); if(path.isEmpty()) return;
        loadSpdFile(path);
    });
    auto *board = new QWidget(pages_);
    pages_->addTab(board, "Original board panel");
    auto *boardLayout = new QVBoxLayout(board);
    auto *openBoard = new QPushButton("Open board capture…", board);
    openBoard->setObjectName("boardPanelOpen");
    boardLayout->addWidget(openBoard, 0, Qt::AlignLeft);
    boardLoadlineEditor_ = new QWidget(board);
    auto *editorLayout = new QVBoxLayout(boardLoadlineEditor_);
    editorLayout->setContentsMargins(0, 0, 0, 0);
    auto *inputGrid = new QGridLayout;
    editorLayout->addLayout(inputGrid);
    const std::array<const char *, 4> originalIds{{"boardVcore0Edit", "boardVcore1Edit", "boardThirdEdit", "boardFourthEdit"}};
    for (std::size_t i = 0; i < boardInputs_.size(); ++i) {
        const QString id = i < originalIds.size() ? QString::fromLatin1(originalIds[i]) :
            QString("boardPanelEdit%1").arg(static_cast<unsigned>(i + 1));
        boardInputs_[i] = edit(qPrintable(id), {}, boardLoadlineEditor_);
        boardInputLabels_[i] = new QLabel(boardLoadlineEditor_);
        boardInputLabels_[i]->setBuddy(boardInputs_[i]);
        const int row = static_cast<int>(i / 4), col = 2 * static_cast<int>(i % 4);
        inputGrid->addWidget(boardInputLabels_[i], row, col);
        inputGrid->addWidget(boardInputs_[i], row, col + 1);
    }
    auto *applyLoadline = new QPushButton("Simulate Apply", boardLoadlineEditor_);
    applyLoadline->setObjectName("boardLoadlineApply");
    boardMcSelectors_ = new QWidget(boardLoadlineEditor_);
    auto *mcLayout = new QHBoxLayout(boardMcSelectors_);
    mcLayout->setContentsMargins(0, 0, 0, 0);
    for (std::size_t i = 0; i < boardMcCombos_.size(); ++i) {
        auto *combo = new QComboBox(boardMcSelectors_);
        combo->setObjectName("boardMcCombo" + QString::number(static_cast<unsigned>(i)));
        auto *label = new QLabel(boardMcSelectors_);
        label->setBuddy(combo);
        mcLayout->addWidget(label);
        mcLayout->addWidget(combo);
        boardMcCombos_[i] = combo;
        boardChoiceLabels_[i] = label;
        connect(combo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this] { updateBoardCoreEdit(); });
    }
    editorLayout->addWidget(boardMcSelectors_);
    boardPanelEnableCheck_ = new QCheckBox(boardLoadlineEditor_);
    boardPanelEnableCheck_->setObjectName("boardPanelEnableCheck");
    boardPanelEnableCheck_->setToolTip("checkBox");
    editorLayout->addWidget(boardPanelEnableCheck_, 0, Qt::AlignLeft);
    editorLayout->addWidget(applyLoadline, 0, Qt::AlignLeft);
    description("Each Apply replays the selected action from the captured device values.",
                editorLayout, boardLoadlineEditor_);
    boardLayout->addWidget(boardLoadlineEditor_);
    boardFirstEditor_ = new QWidget(board);
    auto *firstLayout = new QGridLayout(boardFirstEditor_);
    firstLayout->setContentsMargins(0, 0, 0, 0);
    int index = 0;
    for (const auto &control : octool::core::tr5FirstControls()) {
        const std::string name = control.control;
        const QString original = QString::fromStdString(name);
        const QString objectName = name == "lineEdit" ? QString("boardFirstVcore0") :
            name == "lineEdit_20" ? QString("boardFirstCore0Offset") : "boardFirst_" + original;
        auto *input = edit(qPrintable(objectName), {}, boardFirstEditor_);
        input->setToolTip(original);
        auto *label = new QLabel(QString::fromUtf8(control.label), boardFirstEditor_);
        label->setBuddy(input);
        const int row = index / 2, col = (index % 2) * 2;
        firstLayout->addWidget(label, row, col);
        firstLayout->addWidget(input, row, col + 1);
        boardFirstFields_.emplace(name, input);
        ++index;
    }
    boardFirstEnable_ = new QCheckBox("Enable", boardFirstEditor_);
    boardFirstEnable_->setObjectName("boardFirstEnable");
    boardFirstEnable_->setToolTip("Starts with the requested checkbox state. After Apply it follows the simulated readback.");
    auto *applyFirst = new QPushButton("Simulate first Apply", boardFirstEditor_);
    applyFirst->setObjectName("boardFirstApply");
    firstLayout->addWidget(boardFirstEnable_, (index + 1) / 2, 0);
    firstLayout->addWidget(applyFirst, (index + 1) / 2, 1);
    boardReadTmcGrid_ = new QCheckBox("Read TMC in EC grid", boardFirstEditor_);
    boardReadTmcGrid_->setObjectName("boardReadTmcGrid");
    firstLayout->addWidget(boardReadTmcGrid_, (index + 1) / 2, 2, 1, 2);
    boardLayout->addWidget(boardFirstEditor_);
    boardFields_ = table({"Control", "Field", "Raw input", "Display", "Original visibility"}, board, boardLayout);
    boardFields_->setObjectName("boardPanelFields");
    boardBankGrid_ = new QPlainTextEdit(board);
    boardBankGrid_->setObjectName("boardBankGrid");
    boardBankGrid_->setAccessibleName("EC RAM grid");
    boardBankGrid_->setReadOnly(true);
    boardBankGrid_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    boardBankGrid_->setLineWrapMode(QPlainTextEdit::NoWrap);
    boardBankGrid_->setMaximumHeight(12 * boardBankGrid_->fontMetrics().lineSpacing());
    boardLayout->addWidget(boardBankGrid_, 1);
    clearBoardEditors();
    boardStatus_ = description("Open a board or shared capture for a motherboard panel, host, bus, menu or profile.", boardLayout, board);
    boardStatus_->setObjectName("boardPanelStatus");
    connect(openBoard, &QPushButton::clicked, this, [this] {
        const auto path = QFileDialog::getOpenFileName(this, "Open board capture", {}, "JSON capture (*.json);;All files (*)");
        if (!path.isEmpty()) loadBoardPanelCapture(path);
    });
    connect(applyLoadline, &QPushButton::clicked, this, [this] {
        if (boardCapture_.empty()) return;
        if (!boardPanelControls_.empty() || !boardChoiceControls_.empty() || !boardPanelEnableCheck_->isHidden()) {
            std::map<std::string, std::string> edits;
            const auto add = [&](const std::string &name, const QString &value) {
                const auto old = boardOriginalValues_.find(name);
                const auto input = value.toStdString();
                if (old == boardOriginalValues_.end() || old->second != input) edits.emplace(name, input);
            };
            for (std::size_t i = 0; i < boardPanelControls_.size(); ++i)
                if (!boardInputs_[i]->isHidden()) add(boardPanelControls_[i], boardInputs_[i]->text());
            for (std::size_t i = 0; i < boardChoiceControls_.size(); ++i) {
                const auto *combo = boardMcCombos_[i];
                add(boardChoiceControls_[i], combo->currentIndex() < 0 ? QString("-1") : combo->currentData().toString());
            }
            if (!boardPanelEnableCheck_->isHidden())
                add("checkBox", boardPanelEnableCheck_->isChecked() ? "1" : "0");
            showBoardPanelResult(boardW790Action_.empty() ? octool::core::simulateBoardPanelEdit(boardCapture_, edits)
                : octool::core::simulateW790PanelEdit(boardCapture_, boardW790Action_, edits));
        } else {
            showBoardPanelResult(octool::core::simulateBoardLoadlineEdit(boardCapture_,
                boardInputs_[0]->text().toStdString(), boardInputs_[1]->text().toStdString()));
        }
    });
    connect(applyFirst, &QPushButton::clicked, this, [this] {
        if (boardCapture_.empty()) return;
        octool::core::Tr5FirstEdits edits;
        edits.checked = boardFirstEnable_->isChecked() ? 1 : 0;
        edits.readTmcGrid = boardReadTmcGrid_->isChecked() ? 1 : 0;
        for (const auto &field : boardFirstFields_) {
            if (field.second->isEnabled()) edits.fields.emplace(field.first, field.second->text().toStdString());
        }
        const auto result = octool::core::simulateBoardFirstEdit(boardCapture_, edits);
        showBoardPanelResult(result);
        if (!result.error && result.firstEnableReadback >= 0)
            boardFirstEnable_->setChecked(result.firstEnableReadback == 1);
    });
}
void MemoryBoardPanel::clearBoardEditors() {
    boardBankGrid_->clear();
    boardBankGrid_->hide();
    boardCapture_.clear();
    boardW790Action_.clear();
    boardPanelControls_.clear();
    boardChoiceControls_.clear();
    boardOriginalValues_.clear();
    boardPanelEnableCheck_->setChecked(false);
    boardPanelEnableCheck_->hide();
    boardMcSelectors_->hide();
    for (std::size_t i = 0; i < boardMcCombos_.size(); ++i) {
        boardMcCombos_[i]->hide();
        boardChoiceLabels_[i]->hide();
    }
    boardReadTmcGrid_->setChecked(false);
    boardReadTmcGrid_->hide();
    for (std::size_t i = 0; i < boardInputs_.size(); ++i) {
        boardInputs_[i]->clear();
        boardInputs_[i]->setToolTip({});
        boardInputs_[i]->hide();
        boardInputLabels_[i]->hide();
    }
    boardLoadlineEditor_->setEnabled(false);
    boardLoadlineEditor_->hide();
    for (const auto &field : boardFirstFields_) field.second->clear();
    boardFirstEnable_->setChecked(false);
    boardFirstEditor_->setEnabled(false);
    boardFirstEditor_->hide();
}
bool MemoryBoardPanel::loadBoardPanelCapture(const QString &path) {
    using namespace octool::core;
    pages_->setCurrentWidget(boardFields_->parentWidget());
    clearBoardEditors();
    std::vector<std::uint8_t> bytes;
    const int error = octool::platform::readBoundedFile(QFile::encodeName(path).toStdString(), bytes, BoardPanelCaptureMaxBytes);
    if (error) {
        boardFields_->setRowCount(0);
        boardStatus_->setText("Cannot read board capture: " + failure(error));
        return false;
    }
    std::string capture(bytes.begin(), bytes.end());
    const auto result = decodeBoardPanelCapture(capture);
    showBoardPanelResult(result);
    if (result.error) return false;
    if (result.w890McRow >= 0 || !result.panelTextEdits.empty() || !result.w790EditValues().empty() || (result.panel == "tr5_mb2" &&
                               (result.action == "loadline-apply" || result.action == "loadline-refresh"))) {
        boardCapture_ = std::move(capture);
        const auto showInput = [this](std::size_t i, const QString &caption, const std::string &value,
                                      const std::string &control) {
            boardInputLabels_.at(i)->setText(caption);
            boardInputLabels_[i]->show();
            boardInputs_[i]->setText(QString::fromStdString(value));
            boardInputs_[i]->setToolTip(QString::fromStdString(control));
            boardInputs_[i]->show();
            if (!control.empty()) {
                boardPanelControls_.push_back(control);
                boardOriginalValues_[control] = value;
            }
        };
        const auto showChoice = [this, &result](const std::string &control, const QString &caption,
                                                const std::string &value, int minimumIndex, int maximumIndex, bool mcEditor) {
            const auto i = boardChoiceControls_.size();
            auto *combo = boardMcCombos_.at(i);
            combo->clear();
            if (control == "domain_2") {
                auto *model = static_cast<QStandardItemModel *>(combo->model());
                for (const char *label : z790OcmbDomains()) {
                    const int index = combo->count();
                    combo->addItem(QString::fromLatin1(label), QString::number(index));
                    model->item(index)->setEnabled(index >= minimumIndex && index <= maximumIndex);
                }
            } else {
                const int first = mcEditor ? minimumIndex : std::max(minimumIndex, 0);
                const bool vrm = result.panel == "w790_vrm_module" || result.panel == "w890_vrm_module";
                for (int index = first; index <= maximumIndex; ++index) {
                    QString text;
                    if (vrm && !mcEditor) text = QString::fromStdString(w790VrmChoiceText(i, index));
                    else text = index == -1 ? QString("No selection") : QString::number(index);
                    combo->addItem(text, QString::number(index));
                }
            }
            const auto captured = QString::fromStdString(value);
            if (mcEditor && combo->findData(captured) < 0) combo->addItem("Captured index " + captured, captured);
            combo->setCurrentIndex(combo->findData(captured));
            combo->setToolTip(QString::fromStdString(control));
            boardChoiceLabels_[i]->setText(caption);
            boardChoiceLabels_[i]->show();
            combo->show();
            boardMcSelectors_->show();
            boardChoiceControls_.push_back(control);
            boardOriginalValues_[control] = combo->currentIndex() < 0 ? "-1" : value;
        };
        if (result.w890McRow >= 0) {
            boardOriginalValues_ = result.w890McEdits;
            const auto names = w890McControlNames(static_cast<unsigned>(result.w890McRow));
            const char *const textLabels[] = {"VMin (mV)", "VMax (mV)", "LL (mΩ)"};
            const char *const comboLabels[] = {"IOut", "Temperature", "DVID up", "DVID down"};
            for (std::size_t i = 0; i < 3; ++i)
                showInput(i, QString::fromUtf8(textLabels[i]), result.w890McEdits.at(names[i]), names[i]);
            for (std::size_t i = 0; i < boardMcCombos_.size(); ++i)
                showChoice(names[i + 3], QString::fromLatin1(comboLabels[i]), result.w890McEdits.at(names[i + 3]),
                           -1, W890McMaximumIndices[i], true);
        } else if (!result.panelTextEdits.empty() || !result.w790EditValues().empty()) {
            auto textFields = result.panelTextEdits;
            if (textFields.empty()) {
                boardW790Action_ = result.action;
                for (const auto &control : w790EditControls())
                    if (result.action == control.action)
                        textFields.push_back({control.control, control.label, result.w790EditValues().at(control.control)});
            }
            for (const auto &field : textFields) {
                const auto caption = QString::fromStdString(field.label);
                if (field.control == "checkBox" && field.minimumIndex == 0 && field.maximumIndex == 1) {
                    boardOriginalValues_[field.control] = field.value;
                    boardPanelEnableCheck_->setText(caption);
                    boardPanelEnableCheck_->setChecked(field.value == "1");
                    boardPanelEnableCheck_->show();
                } else if (field.maximumIndex >= 0) showChoice(field.control, caption, field.value, field.minimumIndex, field.maximumIndex, false);
                else showInput(boardPanelControls_.size(), caption, field.value, field.control);
            }
            updateBoardCoreEdit();
        } else {
            showInput(0, "VCore0 LL", result.vcore0Input, {});
            showInput(1, "VCore1 LL", result.vcore1Input, {});
        }
        boardLoadlineEditor_->setEnabled(true);
        boardLoadlineEditor_->show();
    } else if (result.panel == "tr5_mb2" && result.action == "first-apply") {
        boardCapture_ = std::move(capture);
        for (const auto &field : boardFirstFields_) {
            const auto it = result.firstEdits.fields.find(field.first);
            field.second->setEnabled(it != result.firstEdits.fields.end());
            if (it != result.firstEdits.fields.end()) field.second->setText(QString::fromStdString(it->second));
        }
        boardFirstEnable_->setChecked(result.firstEdits.checked == 1);
        boardReadTmcGrid_->setVisible(result.tmcState.available);
        boardReadTmcGrid_->setChecked(result.firstEdits.readTmcGrid == 1);
        boardFirstEditor_->setEnabled(true);
        boardFirstEditor_->show();
    }
    return true;
}
void MemoryBoardPanel::updateBoardCoreEdit() {
    const auto domain = std::find(boardChoiceControls_.begin(), boardChoiceControls_.end(), "domain_2");
    const auto core = std::find(boardPanelControls_.begin(), boardPanelControls_.end(), "lineEdit_75");
    if (domain == boardChoiceControls_.end() || core == boardPanelControls_.end()) return;
    const auto choice = static_cast<std::size_t>(domain - boardChoiceControls_.begin());
    const auto index = static_cast<std::size_t>(core - boardPanelControls_.begin());
    const bool visible = boardMcCombos_.at(choice)->currentData().toInt() == 5;
    boardInputs_.at(index)->setVisible(visible);
    boardInputLabels_.at(index)->setVisible(visible);
}
void MemoryBoardPanel::showBoardPanelResult(const octool::core::BoardPanelResult &result) {
    boardFields_->setRowCount(0);
    boardBankGrid_->clear();
    boardBankGrid_->hide();
    const bool bank = !result.error && result.action == "ecram-bank-view";
    auto *header = boardFields_->horizontalHeader();
    header->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    header->setSectionResizeMode(3, bank ? QHeaderView::Interactive : QHeaderView::ResizeToContents);
    if (bank) header->resizeSection(3, 240);
    if (result.error) {
        boardStatus_->setText(QString::fromStdString(result.detail));
        return;
    }
    const int rawWidthLimit = qBound(240, boardFields_->viewport()->width() / 3, 600);
    const auto metrics = boardFields_->fontMetrics();
    bool hasWideRaw = false;
    for (const auto &field : result.fields) {
        const auto raw = QString::fromStdString(field.raw);
        append(boardFields_, {QString::fromStdString(field.control), QString::fromStdString(field.label),
            raw, QString::fromStdString(field.display), field.visible ? "Visible" : "Hidden"});
        if (metrics.size(Qt::TextExpandTabs, raw).width() > rawWidthLimit) {
            hasWideRaw = true;
            auto *item = boardFields_->item(boardFields_->rowCount() - 1, 2);
            item->setToolTip(Qt::mightBeRichText(raw) ? Qt::convertFromPlainText(raw) : raw);
        }
        if (bank && field.control == "textBrowser") {
            boardBankGrid_->setPlainText(QString::fromStdString(field.display));
            boardBankGrid_->show();
        } else if (bank && field.control == "vertical_scroll") {
            boardBankGrid_->verticalScrollBar()->setValue(QString::fromStdString(field.display).toInt());
        } else if (bank && field.control == "horizontal_scroll") {
            boardBankGrid_->horizontalScrollBar()->setValue(QString::fromStdString(field.display).toInt());
        }
    }
    if (hasWideRaw) {
        header->setSectionResizeMode(2, QHeaderView::Interactive);
        header->resizeSection(2, rawWidthLimit);
    }
    QString summary = QString("Simulation · %1 · %2 · %3").arg(QString::fromStdString(result.board),
        QString::fromStdString(result.panel), QString::fromStdString(result.action)) +
        (result.detail.empty() ? QString() : "\n" + QString::fromStdString(result.detail));
    const auto &tmc = result.tmcState;
    if (tmc.available) {
        summary += QString("\nTMC simulated register word %1 → %2").arg(hexValue(tmc.initialWord, 2), hexValue(tmc.storedWord, 2));
        if (tmc.requested)
            summary += QString(" · requested %1 · byte 6e %2 / 6f %3").arg(hexValue(tmc.requestedWord, 2),
                tmc.highAccepted ? "accepted" : "rejected", tmc.lowAccepted ? "accepted" : "rejected");
        if (tmc.gridRead)
            summary += QString("\nEC grid bank 3 · 6e = %1 · 6f = %2").arg(QString::fromStdString(tmc.gridHighText),
                QString::fromStdString(tmc.gridLowText));
        else if (tmc.gridWaitAt >= 0)
            summary += QString("\nEC grid waiting at %1.").arg(hexValue(unsigned(tmc.gridWaitAt), 1));
        else if (result.firstEdits.readTmcGrid == 1)
            summary += "\nEC grid read pending";
    }
    boardStatus_->setText(summary);
}
bool MemoryBoardPanel::loadSpdFile(const QString &path) {
    table_->setRowCount(0);
    std::vector<std::uint8_t> bytes;
    const int error = octool::platform::readBoundedFile(path.toStdString(), bytes, 4096);
    if (error) { status_->setText("SPD file: " + failure(error)); return false; }
    showSpd(path, QByteArray(reinterpret_cast<const char *>(bytes.data()), int(bytes.size())));
    status_->setText("Offline SPD file: " + path + " · Stored profiles; current settings are not measured. Check each section's status.");
    return true;
}
void MemoryBoardPanel::showSpd(const QString &path,const QByteArray &bytes,const QString &error) {
    if(!error.isEmpty()) { append(table_,{"SPD","EEPROM","","",error,path}); return; }
    const auto *first=reinterpret_cast<const std::uint8_t *>(bytes.constData());
    const auto decoded=octool::core::decodeSpd(std::vector<std::uint8_t>(first,first+bytes.size()));
    const QString state=decoded.error ? failure(decoded.error) : decoded.crcChecked ? "Base CRC valid" : "CRC not verified";
    append(table_,{"SPD","Captured bytes",QString::number(bytes.size()),"bytes",state,path});
    for(const auto &field:decoded.fields) append(table_,{"SPD",QString::fromStdString(field.name),QString::fromStdString(field.value),"",state,path});
    if (decoded.error) return;
    const auto showCas = [&](const octool::core::SpdCas &cas, const QString &group, const QString &integrity) {
        if (!cas.captured) return;
        QString raw; for (auto byte : cas.raw) raw += QString("%1").arg(byte,2,16,QChar('0'));
        append(table_,{group,"CAS bitmap",raw,"hex",integrity,path});
        if (!cas.decoded) {
            append(table_,{group,"Supported CAS latencies","Not decoded","nCK","Unsupported SPD revision",path}); return;
        }
        append(table_,{group,"CAS encoding",QString::fromStdString(cas.encoding),"",integrity,path});
        const QString status = cas.reservedBitsSet ? "Reserved bit set; defined bits listed" : integrity;
        if (cas.latencies.empty()) append(table_,{group,"Supported CAS latencies","None encoded","nCK",status,path});
        // Keep the list readable without widening the entire table for forty CLs.
        for (unsigned i = 0; i < cas.latencies.size(); i += 6) {
            QStringList chunk;
            for (unsigned j = i; j < cas.latencies.size() && j < i+6; ++j) chunk << QString::number(cas.latencies[j]);
            const QString name = i ? QString("Supported CAS latencies (%1)").arg(i/6+1) : "Supported CAS latencies";
            append(table_,{group,name,chunk.join(", "),"nCK",status,path});
        }
    };
    showCas(decoded.cas,"SPD",state);
    const auto &xmp = decoded.xmp;
    const QString headerState = !xmp.inspected ? "Header not captured" : !xmp.present ? "Not present" :
        !xmp.headerCaptured ? "Header truncated" : xmp.crc.checked && !xmp.crc.valid ? "Header CRC mismatch" :
        xmp.revision != (decoded.memoryType == 0x0c ? 0x20u : 0x30u) ? "Unsupported revision" :
        xmp.crcSupported ? "Header CRC valid" : "No XMP checksum provided";
    append(table_,{"XMP", "Header", xmp.headerCaptured ? QString("Revision 0x%1").arg(xmp.revision,2,16,QChar('0')) : QString(), "", headerState, path});
    const auto showProfile = [&](const octool::core::SpdXmpProfile &p) {
        const QString group = QString(p.enableKnown ? "XMP %1" : "XMP User %1").arg(p.index);
        QString status = p.blockedByExpo ? (p.enabled ? "Conflicting XMP enable bit / EXPO region" : "EXPO region") :
            !p.enabled ? "Disabled" : p.crc.checked && !p.crc.valid ? "Profile CRC mismatch" :
            p.error ? failure(p.error) : xmp.crcSupported ? "Profile CRC valid" : "No XMP checksum provided";
        if (!p.enableKnown) {
            const QString storage = p.storageState == "overlap_expo" ? "Occupied by EXPO" :
                p.storageState == "not_captured" ? "Not captured" : p.storageState == "incomplete" ? "Incomplete capture" :
                p.storageState == "all_zero" ? "All bytes zero" : p.storageState == "all_ff" ? "All bytes FF" : "Stored data";
            status = p.error ? (p.crc.checked && !p.crc.valid ? "Profile CRC mismatch" : failure(p.error)) :
                p.values.empty() ? storage : "CRC OK; enable unknown";
            append(table_,{group,"Storage",storage,"",status,path});
            append(table_,{group,"Captured bytes",QString::number(qulonglong(p.raw.size())),"bytes",status,path});
        }
        if (p.nameSupported) append(table_,{group, "Profile name", p.nameValid ? QString::fromStdString(p.name) : "Invalid name bytes", "", status, path});
        else append(table_,{group,"Stored profile",!p.enableKnown ? "Enablement unknown" : p.enabled ? "Enabled" : "Disabled","",status,path});
        if (p.timebaseRaw >= 0) append(table_,{group,"Timebase byte",QString("0x%1").arg(p.timebaseRaw,2,16,QChar('0')),"hex",
            (p.timebaseRaw & 15) ? "Unsupported timebase" : "125 ps MTB / 1 ps FTB",path});
        if (p.recommendedDimmsPerChannel >= 0) append(table_,{group,"Recommended DIMMs per channel",QString::number(p.recommendedDimmsPerChannel),"DIMMs","Stored recommendation; installed count not measured",path});
        if (p.crc.checked) append(table_,{group,"CRC stored / computed",QString("%1 / %2").arg(p.crc.stored,4,16,QChar('0')).arg(p.crc.computed,4,16,QChar('0')), "", status, path});
        showCas(p.cas,group,status);
        if (p.commandRate.captured) {
            const auto &rate = p.commandRate;
            const QString value = !rate.recognized ? QString("Unknown code %1").arg(rate.code) :
                rate.code ? QString("%1N").arg(rate.code) : "Not specified";
            append(table_,{group,"Command rate",value,"",status,path});
            append(table_,{group,"Command rate byte",QString("0x%1").arg(rate.raw,2,16,QChar('0')),"hex",status,path});
        }
        for (const auto &v : p.values) append(table_,{group,QString::fromStdString(v.name),QString::number(v.value),QString::fromStdString(v.unit),status,path});
    };
    for (const auto &p : xmp.profiles) showProfile(p);
    for (const auto &p : xmp.userProfiles) showProfile(p);
    if (decoded.memoryType != 0x12) return;
    const auto &expo = decoded.expo;
    const QString expoState = !expo.inspected ? "Block not captured" : !expo.present ? "Not present" :
        !expo.crc.checked ? "Block truncated" : !expo.crc.valid ? "Block CRC mismatch" :
        (expo.revision != 0x10 && expo.revision != 0x11) ? "Unsupported revision" : "Block CRC valid";
    const QString expoRevisionText = !expo.crc.checked ? QString() :
        expo.revision == 0x10 ? QString("Revision 0x10 (1.0)") :
        expo.revision == 0x11 ? QString("Revision 0x11 (1.1)") :
        QString("Revision 0x%1").arg(expo.revision,2,16,QChar('0'));
    append(table_,{"EXPO", "Header", expoRevisionText, "", expoState, path});
    if (expo.crc.checked) {
        append(table_,{"EXPO","CRC stored / computed",QString("%1 / %2").arg(expo.crc.stored,4,16,QChar('0')).arg(expo.crc.computed,4,16,QChar('0')), "", expoState, path});
        append(table_,{"EXPO","Configuration / feature bytes",QString("%1 / %2").arg(expo.configurationRaw,2,16,QChar('0')).arg(expo.featuresRaw,2,16,QChar('0')), "hex", expoState, path});
    }
    for (const auto &p : expo.profiles) {
        const QString group = QString("EXPO %1").arg(p.index);
        const QString status = !p.enabled ? "Disabled" : p.error ? failure(p.error) : "Block CRC valid";
        append(table_,{group,"Stored profile",p.enabled ? "Enabled" : "Disabled","",status,path});
        for (const auto &v : p.values) append(table_,{group,QString::fromStdString(v.name),QString::number(v.value),QString::fromStdString(v.unit),status,path});
        for (const auto &v : p.storedEnhancedTimings)
            append(table_,{group,"Stored enhanced " + QString::fromStdString(v.name),QString::number(v.value),QString::fromStdString(v.unit),"CRC OK; enable unknown",path});
    }
}
void MemoryBoardPanel::refresh() {
    table_->setRowCount(0); setEnabled(false); status_->setText("Reading BIOS, hwmon and bound SPD devices…");
    auto *watcher=new QFutureWatcher<octool::platform::InventorySnapshot>(this);
    connect(watcher,&QFutureWatcher<octool::platform::InventorySnapshot>::finished,this,[this,watcher] {
        const auto r=watcher->result(); for(const auto &row:r.rows) append(table_,{row.group,row.name,row.value,row.unit,row.status,row.source});
        for(const auto &spd:r.spd) showSpd(spd.path,spd.bytes,spd.error);
        if(r.spd.isEmpty()) append(table_,{"SPD","EEPROM","","","No ee1004 / spd5118 device exposed; an offline dump can be opened.","/sys/bus/i2c/drivers"});
        status_->setText(QString("Snapshot: %1 · %2 sensor / BIOS rows, %3 SPD device(s). Per-row errors are retained.")
            .arg(QDateTime::currentDateTime().toString(Qt::ISODate)).arg(r.rows.size()).arg(r.spd.size()));
        setEnabled(true); watcher->deleteLater();
    });
    watcher->setFuture(QtConcurrent::run([] { return octool::platform::linuxInventory(); }));
}
