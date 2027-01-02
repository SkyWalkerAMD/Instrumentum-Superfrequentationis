// SPDX-License-Identifier: GPL-2.0-only
#include "amdpmpanel.h"
#include "core/amd_pm_native.h"
#include "core/amd_granite_mapping.h"
#include "core/r7_x870e_b.h"
#include "platform/linux_amd_pm.h"
#include "platform/linux_inventory_native.h"
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QFileDialog>
#include <QFutureWatcher>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSignalBlocker>
#include <QTableWidget>
#include <QVBoxLayout>
#include <QtConcurrent>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <locale>
#include <sstream>

using namespace octool::core;
namespace {
QString hex(std::uint32_t n) { return QString("0x%1").arg(n, 8, 16, QChar('0')); }
QString number(double n) { return QString::number(n, 'g', 10); }
void openGraniteMapping(QWidget *parent, std::uint32_t selectedVersion) {
    auto *dialog=new QDialog(parent); dialog->setObjectName("graniteMappingDialog");
    dialog->setAttribute(Qt::WA_DeleteOnClose); dialog->setWindowTitle("Granite core index diagnostic");
    dialog->resize(1200,760); auto *layout=new QVBoxLayout(dialog);
    auto *intro=new QLabel("Offline SMU 98.84.0 reference. Enter the presence/core masks and SMT mode explicitly. "
        "These inputs cannot be recovered from a PM float table. Results describe stored slots and command indexes; "
        "physical CCD, APIC and OS CPU identities remain unverified.",dialog);
    intro->setWordWrap(true); layout->addWidget(intro);
    auto *form=new QFormLayout;
    auto *version=new QComboBox(dialog); version->setObjectName("graniteMapVersion");
    version->addItem("Select table version",0u); version->addItem("0x00620105",0x620105u);version->addItem("0x00620205",0x620205u);
    const auto at=version->findData(selectedVersion); if(at>=0)version->setCurrentIndex(at);
    form->addRow("PM table version",version);
    auto *presence=new QLineEdit(dialog);presence->setObjectName("graniteMapPresence");
    presence->setPlaceholderText("Hex; bits 0 and 1");form->addRow("Presence mask",presence);
    auto *mask0=new QLineEdit(dialog);mask0->setObjectName("graniteMapCore0");mask0->setPlaceholderText("Hex; original 32-bit word");form->addRow("Firmware target 0 core mask",mask0);
    auto *mask1=new QLineEdit(dialog);mask1->setObjectName("graniteMapCore1");mask1->setPlaceholderText("Hex; original 32-bit word");form->addRow("Firmware target 1 core mask",mask1);
    auto *smt=new QComboBox(dialog);smt->setObjectName("graniteMapSmt");smt->addItems({"Select SMT mode","On","Off"});form->addRow("SMT mode",smt);
    layout->addLayout(form);
    auto *buttons=new QHBoxLayout;
    auto *calculate=new QPushButton("Calculate reference indexes",dialog);calculate->setObjectName("graniteMapCalculate");buttons->addWidget(calculate);
    auto *copy=new QPushButton("Copy diagnostic JSON",dialog);copy->setObjectName("graniteMapCopy");copy->setEnabled(false);buttons->addWidget(copy);layout->addLayout(buttons);
    auto *table=new QTableWidget(0,7,dialog);table->setObjectName("graniteMapTable");
    table->setHorizontalHeaderLabels({"PM core slot","PM CCD slot","Firmware target","Core bit","Enabled by input","Command indexes","Encoded coordinates"});
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);table->verticalHeader()->hide();table->horizontalHeader()->setStretchLastSection(true);layout->addWidget(table);
    auto *status=new QLabel("No mapping computed. No hardware access is performed.",dialog);status->setObjectName("graniteMapStatus");status->setWordWrap(true);layout->addWidget(status);
    auto *close=new QDialogButtonBox(QDialogButtonBox::Close,dialog);layout->addWidget(close);
    QObject::connect(close,&QDialogButtonBox::rejected,dialog,&QDialog::close);
    const auto invalidate=[copy,table,status] {copy->setEnabled(false);copy->setProperty("mappingJson",QString());table->setRowCount(0);status->setText("Inputs changed. Calculate the reference indexes again.");};
    for(auto *field:{presence,mask0,mask1})QObject::connect(field,&QLineEdit::textChanged,dialog,invalidate);
    QObject::connect(version,QOverload<int>::of(&QComboBox::currentIndexChanged),dialog,invalidate);
    QObject::connect(smt,QOverload<int>::of(&QComboBox::currentIndexChanged),dialog,invalidate);
    QObject::connect(copy,&QPushButton::clicked,dialog,[copy]{QApplication::clipboard()->setText(copy->property("mappingJson").toString());});
    QObject::connect(calculate,&QPushButton::clicked,dialog,[version,presence,mask0,mask1,smt,copy,table,status,invalidate] {
        invalidate();quint64 p=0,m0=0,m1=0;
        if(!version->currentData().toUInt() || !parseNumber(presence->text(),16,UINT32_MAX,p) ||
            !parseNumber(mask0->text(),16,UINT32_MAX,m0) || !parseNumber(mask1->text(),16,UINT32_MAX,m1) || !smt->currentIndex()) {
            status->setText("Select a version and SMT mode, then enter all three masks as unsigned 32-bit hex values.");return;
        }
        AmdGraniteMappingInput input;input.tableVersion=version->currentData().toUInt();input.presenceMask=std::uint32_t(p);
        input.coreMasks={{std::uint32_t(m0),std::uint32_t(m1)}};input.smt=smt->currentIndex()==1;
        const auto result=diagnoseAmdGraniteMapping(input);
        copy->setProperty("mappingJson",QString::fromStdString(amdGraniteMappingJson(result)));copy->setEnabled(true);
        if(result.error) {status->setText(QString::fromStdString(result.detail));return;}
        for(const auto &core:result.coreSlots) {
            const int row=table->rowCount();table->insertRow(row);QStringList indexes,coordinates;
            for(auto index:core.commandIndexes)indexes<<QString::number(index);
            for(auto coordinate:core.encodedCoordinates)coordinates<<QString::number(coordinate);
            const QStringList cells={QString::number(core.pmCoreSlot),QString::number(core.pmCcdSlot),QString::number(core.firmwareTarget),
                QString::number(core.localCoreSlot),core.enabled?"Yes":"No",indexes.isEmpty()?"—":indexes.join(", "),coordinates.isEmpty()?"—":coordinates.join(", ")};
            for(int column=0;column<cells.size();++column)table->setItem(row,column,new QTableWidgetItem(cells[column]));
        }
        table->resizeColumnsToContents();
        QString notes=QString("%1 PM CCD slots; %2 command targets; %3 enabled core slots. ").arg(result.pmCcdSlots).arg(result.activeTargets).arg(result.enabledCores);
        for(const auto &target:result.targets) {
            if(target.discardedHighBits || target.nonEnumeratedBits)
                notes+=QString("Target %1: high bits discarded %2; non-enumerated bits 8..15 %3. ").arg(target.firmwareTarget).arg(hex(target.discardedHighBits)).arg(hex(target.nonEnumeratedBits));
        }
        status->setText(notes+"Caller-supplied inputs; no live mapping or physical CCD/APIC/OS CPU binding verified. SMT siblings alias one core in the checked command consumer. No setting command is generated.");
    });
    dialog->show();
}
}
AmdPmPanel::AmdPmPanel(QWidget *parent, AmdPmReader reader, std::shared_ptr<HardwareAccess> access, unsigned cpu)
    : QWidget(parent), reader_(reader ? reader : octool::platform::linuxAmdPmReader()), access_(access),
      cancelled_(std::make_shared<std::atomic<bool>>(false)) {
    auto *layout = new QVBoxLayout(this);
    auto *intro = new QLabel("AMD PM telemetry: exact Shimada and Granite Ridge table versions. Read the installed ryzen_smu driver, "
        "or open a saved table. Driver reads may request a firmware transfer; no driver is loaded automatically. "
        "Clock storage values and clocks scaled with a supplied BCLK are shown separately. "
        "Original monitors show stored values; their units, active state and physical targets are unverified. "
        "Core, CCD, GMI, DIMM and PCIe slots describe stored data. Active devices and physical target IDs are unverified.", this);
    intro->setWordWrap(true); layout->addWidget(intro);
    controls_ = new QWidget(this); auto *controls = new QVBoxLayout(controls_); controls->setContentsMargins(0,0,0,0);
    auto *buttons = new QHBoxLayout;
    read_ = new QPushButton("Read installed driver", controls_); read_->setObjectName("pmRead"); buttons->addWidget(read_);
    auto *open = new QPushButton("Open PM snapshot...", controls_); open->setObjectName("pmOpen"); buttons->addWidget(open);
    auto *raw = new QPushButton("Open raw table...", controls_); raw->setObjectName("pmOpenRaw"); buttons->addWidget(raw);
    copy_ = new QPushButton("Copy JSON snapshot", controls_); copy_->setObjectName("pmCopy"); buttons->addWidget(copy_);
    controls->addLayout(buttons);
    auto *native = new QHBoxLayout;
    nativePlatform_ = new QComboBox(controls_); nativePlatform_->setObjectName("pmNativePlatform");
    nativePlatform_->addItems({"Shimada", "Granite Ridge (SMU 98.84.0 / 98.87.0)"}); native->addWidget(nativePlatform_);
    native->addWidget(new QLabel("Logical CPU", controls_));
    cpu_ = new QLineEdit(QString::number(cpu), controls_); cpu_->setObjectName("pmCpu"); cpu_->setMaximumWidth(100); native->addWidget(cpu_);
    auto *readNativeButton = new QPushButton("Read native PM table", controls_); readNativeButton->setObjectName("pmNativeRead");
    readNativeButton->setEnabled(bool(access_)); native->addWidget(readNativeButton);
    mapCcds_ = new QCheckBox("Map firmware CCD slots", controls_); mapCcds_->setObjectName("pmMapCcds");
    mapCcds_->setToolTip("Shimada 115.46.0 queries CCD presence. Granite Ridge (SMU 98.84.0 / 98.87.0) maps only the exact two-slot table to firmware IDs 0/1; one-slot tables are ambiguous. Firmware IDs are not OS CPU/APIC IDs. The checked Granite core-command path uses a separate sparse remap requiring runtime core masks.");
    native->addWidget(mapCcds_);
    auto *nativeScope = new QLabel("Firmware transfer; no tuning change requested", controls_);
    nativeScope->setWordWrap(true); native->addWidget(nativeScope); controls->addLayout(native);
    connect(readNativeButton, &QPushButton::clicked, this, &AmdPmPanel::readNative);
    auto *inputs = new QHBoxLayout;
    inputs->addWidget(new QLabel("Raw table version", controls_));
    version_ = new QComboBox(controls_); version_->setObjectName("pmVersion"); version_->addItem("Select exact version", 0u);
    for (const auto &v : amdPmLayouts()) version_->addItem(hex(v.version), v.version);
    for (const auto &v : amdGranitePmLayouts()) version_->addItem(hex(v.version), v.version);
    inputs->addWidget(version_);
    scale_ = new QCheckBox("Scale clocks with supplied BCLK", controls_); scale_->setObjectName("pmScale"); inputs->addWidget(scale_);
    bclk_ = new QLineEdit(controls_); bclk_->setObjectName("pmBclk"); bclk_->setPlaceholderText("MHz"); bclk_->setMaximumWidth(140); inputs->addWidget(bclk_);
    controls->addLayout(inputs); layout->addWidget(controls_);
    auto *audit = new QHBoxLayout;
    audit->addWidget(new QLabel("Original fused CCD input (1..16)", controls_));
    layoutCcds_ = new QLineEdit(controls_); layoutCcds_->setObjectName("pmLayoutCcds"); layoutCcds_->setMaximumWidth(60); audit->addWidget(layoutCcds_);
    auto *auditButton = new QPushButton("Audit core/CCD layout", controls_); auditButton->setObjectName("pmLayoutAudit"); audit->addWidget(auditButton);
    copyAudit_ = new QPushButton("Copy layout diagnostic", controls_); copyAudit_->setObjectName("pmLayoutCopy"); audit->addWidget(copyAudit_);
    controls->addLayout(audit);
    connect(auditButton, &QPushButton::clicked, this, [this] { auditLayout(); });
    connect(copyAudit_, &QPushButton::clicked, this, [this] { QApplication::clipboard()->setText(QString::fromStdString(layoutAuditJson_)); });
    connect(layoutCcds_, &QLineEdit::textChanged, this, [this] { layoutAuditJson_.clear(); copyAudit_->setEnabled(false); showFields(); });
    auto *graniteMap=new QPushButton("Diagnose Granite core indexes...",controls_);graniteMap->setObjectName("pmGraniteMap");controls->addWidget(graniteMap);
    connect(graniteMap,&QPushButton::clicked,this,[this]{openGraniteMapping(this,version_->currentData().toUInt());});
    auto *viewRow = new QHBoxLayout;
    viewRow->addWidget(new QLabel("Display", this));
    view_ = new QComboBox(this); view_->setObjectName("pmView");
    view_->addItems({"Public telemetry", "Limit monitor (original mapping)",
        "Power (original mapping)", "Workload (original mapping)", "Power model (original mapping)",
        "Voltage policy (original mapping)", "Limit contributors (original mapping)",
        "Link bandwidth (original mapping)", "Internal clocks (original mapping)",
        "GMI stored arrays", "DIMM stored arrays", "PCIe stored arrays",
        "Core stored arrays (18 rows)", "CCD stored arrays", "Granite Ridge complete stored table",
        "Granite Ridge DPM policies", "Granite Ridge configuration mirrors",
        "Granite Ridge live-calibrated telemetry"});
    viewRow->addWidget(view_); viewRow->addStretch();
    layout->addLayout(viewRow);
    metadata_ = new QLabel(this); metadata_->setObjectName("pmMetadata"); metadata_->setTextFormat(Qt::PlainText); layout->addWidget(metadata_);
    table_ = new QTableWidget(0, 7, this); table_->setObjectName("pmTable");
    table_->setHorizontalHeaderLabels({"Field", "Stored value", "Unit", "Scaled clock (MHz)", "Raw word", "Offset", "Status"});
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers); table_->verticalHeader()->hide();
    table_->horizontalHeader()->setStretchLastSection(true); layout->addWidget(table_);
    status_ = new QLabel(this); status_->setObjectName("pmStatus"); status_->setWordWrap(true); status_->setTextFormat(Qt::PlainText); layout->addWidget(status_);
    connect(read_, &QPushButton::clicked, this, &AmdPmPanel::readDriver);
    connect(open, &QPushButton::clicked, this, [this] {
        const auto path = QFileDialog::getOpenFileName(this, "Open PM snapshot", {}, "PM JSON (*.json);;All files (*)");
        if (!path.isEmpty()) loadSnapshotFile(path);
    });
    connect(raw, &QPushButton::clicked, this, [this] {
        if (!version_->currentData().toUInt()) { clear(); status_->setText("Select an exact version before opening a raw table."); return; }
        const auto path = QFileDialog::getOpenFileName(this, "Open raw PM table", {}, "PM data (*.bin *.dat);;All files (*)");
        if (!path.isEmpty()) loadRawFile(path, version_->currentData().toUInt());
    });
    connect(copy_, &QPushButton::clicked, this, [this] { QApplication::clipboard()->setText(QString::fromStdString(nativeCapture_.empty() ? amdPmJson(snapshot_) : nativeCapture_)); });
    connect(nativePlatform_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int index) {
        if (index == 1) { mapCcds_->setChecked(false); scale_->setChecked(false); }
        clear();
    });
    connect(cpu_, &QLineEdit::textChanged, this, [this] { clear(); });
    connect(mapCcds_, &QCheckBox::toggled, this, [this] { clear(); });
    connect(version_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this] { clear(); });
    connect(scale_, &QCheckBox::toggled, this, [this] { clear(); });
    connect(bclk_, &QLineEdit::textChanged, this, [this] { clear(); });
    connect(view_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this] { showFields(); });
    clear();
}
AmdPmPanel::~AmdPmPanel() { cancelled_->store(true); }
void AmdPmPanel::clear() {
    ++revision_; nativeCapture_.clear(); firmwareCcdIds_.clear();
    snapshot_ = AmdPmSnapshot(); table_->setRowCount(0); metadata_->clear(); copy_->setEnabled(false);
    layoutAuditJson_.clear(); copyAudit_->setEnabled(false);
    table_->resizeColumnsToContents();
    status_->setText("Ready. No PM data has been read.");
}
void AmdPmPanel::readNative() {
    if (busy_ || !access_) return;
    clear(); AmdPmOptions opt; if (!options(opt)) return;
    quint64 cpu = 0;
    if (!parseNumber(cpu_->text(), 10, 1048575, cpu)) { status_->setText("Enter a valid logical CPU for native capture."); return; }
    SmuTarget target; target.cpu = unsigned(cpu); target.profile = SmuProfile::Shimada;
    const bool mapCcds = mapCcds_->isChecked(), granite = nativePlatform_->currentIndex() == 1;
    const auto revision = revision_;
    busy_ = true; controls_->setEnabled(false); status_->setText("Reading native PM metadata and requesting one firmware transfer...");
    auto *watcher = new QFutureWatcher<AmdPmNativeRead>(this);
    connect(watcher, &QFutureWatcher<AmdPmNativeRead>::finished, this, [this, watcher, revision] {
        const auto r = watcher->result(); watcher->deleteLater(); busy_ = false; controls_->setEnabled(true);
        if (revision != revision_) { clear(); status_->setText("Inputs changed during capture; old native PM result discarded."); return; }
        firmwareCcdIds_ = r.mappingValid ? r.firmwareCcdIds : std::vector<unsigned>();
        QString source = QString("Native PM: phase %1, %2 bytes read, transfer %3, metadata rechecked %4. Freshness and atomicity are unverified.")
            .arg(amdPmNativePhaseName(r.phase)).arg(qulonglong(r.bytesRead)).arg(r.transferAccepted ? "accepted" : "not confirmed")
            .arg(r.metadataRechecked ? "yes" : "no");
        if (r.graniteRidge) {
            const QString fw = r.smuVersion
                ? QString("SMU %1.%2.%3 (%4)").arg((r.smuVersion >> 16) & 0xffu)
                      .arg((r.smuVersion >> 8) & 0xffu).arg(r.smuVersion & 0xffu).arg(hex(r.smuVersion))
                : QString("SMU unavailable");
            source.prepend("Granite Ridge " + fw + ". ");
        }
        if (r.mappingRequested) source += r.mappingValid ? "\nCCD slots mapped to firmware targets; active cores and OS CPU/APIC mapping remain unverified." :
            "\nCCD mapping failed; no mapping or PM buffer published.";
        if (r.graniteRidge && r.mappingValid) source += "\nIDs 0/1 follow the two-slot firmware initializer; no presence query or CPUID association was used.";
        present(r.snapshot, source);
        nativeCapture_ = "{\"schema_version\":1,\"command\":\"amd-pm-native-read\",\"data\":{\"native\":" + amdPmNativeJson(r) +
            ",\"pm\":" + amdPmJson(r.snapshot) + "}}";
        copy_->setEnabled(true); // Failures also carry useful transport diagnostics, with no raw buffer.
    });
    const auto access = access_; const auto cancelled = cancelled_;
    watcher->setFuture(QtConcurrent::run([access, cancelled, target, opt, mapCcds, granite] {
        AmdPmNativeRead r; r.cpu = target.cpu; r.graniteRidge = granite;
        const int error = access->transaction([&](HardwareSession &s) { r = granite ? readGranitePmNative(s,target.cpu,opt,mapCcds) : readShimadaPmNative(s, target, opt, mapCcds); return r.error; }, 10000, cancelled.get());
        if (error && !r.error) { r.error = error; r.snapshot.error = error; r.snapshot.detail = "Native PM transaction could not start"; }
        return r;
    }));
}
void AmdPmPanel::auditLayout() {
    layoutAuditJson_.clear(); copyAudit_->setEnabled(false);
    bool ok = false; const auto text = layoutCcds_->text(); const auto ccds = text.toUInt(&ok, 10);
    if (!ok || text.isEmpty() || text.trimmed() != text || ccds < 1 || ccds > 16 || text.startsWith('+')) {
        status_->setText("Enter explicit original fused CCD input 1..16. It is not inferred from the table version or Linux CPU count."); return;
    }
    if (!snapshot_.version) { status_->setText("Read or open a PM table before auditing its layout."); return; }
    const auto r = auditLegacyAmdPmLayout(snapshot_.version, snapshot_.capturedBytes, ccds);
    table_->setRowCount(0);
    table_->setHorizontalHeaderLabels({"Original row", "First byte", "End byte (exclusive)", "Storage slots", "Outside table (words)", "Core/CCD aliases", "Public-field aliases"});
    for (const auto &range : r.ranges) {
        const int row = table_->rowCount(); table_->insertRow(row);
        const QStringList cells{QString::fromStdString(range.group + " / " + range.label), hex(range.first), hex(range.end),
            QString::number(range.slotCount), QString::number(range.outsideWords), QString::number(range.overlapWords), QString::number(range.publicFieldConflicts)};
        for (int col = 0; col < cells.size(); ++col) table_->setItem(row, col, new QTableWidgetItem(cells[col]));
    }
    table_->resizeColumnsToContents(); layoutAuditJson_ = amdPmLayoutAuditJson(r); copyAudit_->setEnabled(true);
    status_->setText(QString("Layout diagnostic: %1 core slots / %2 CCD slots; %3 words outside capture, %4 core/CCD aliases, %5 public-field aliases. %6%7"
        "No core/CCD values decoded. In-bounds ranges do not prove a valid firmware layout or physical mapping.")
        .arg(r.coreSlots).arg(r.ccdSlots).arg(r.outsideWords).arg(r.overlappingWords).arg(r.publicFieldConflicts)
        .arg(r.constructorFallback ? "Original constructor fell back to 16/2. " : "")
        .arg(r.error ? QString("Metadata error %1. ").arg(r.error) : ""));
}
bool AmdPmPanel::options(AmdPmOptions &out) {
    out.hasBclk = scale_->isChecked();
    if (!out.hasBclk) return true;
    const auto text = bclk_->text().toStdString(); std::istringstream n(text); n.imbue(std::locale::classic());
    if (text.empty() || text.find_first_of(" \t\r\n") != std::string::npos || !(n >> out.bclkMHz) || !n.eof() || !std::isfinite(out.bclkMHz) || out.bclkMHz <= 0) {
        status_->setText("Supplied BCLK must be a positive finite number in MHz."); return false;
    }
    return true;
}
void AmdPmPanel::readDriver() {
    if (busy_) return;
    clear(); AmdPmOptions opt; if (!options(opt)) return;
    busy_ = true; controls_->setEnabled(false); status_->setText("Reading the installed driver's PM table...");
    auto *watcher = new QFutureWatcher<AmdPmDriverRead>(this);
    connect(watcher, &QFutureWatcher<AmdPmDriverRead>::finished, this, [this, watcher] {
        const auto result = watcher->result(); watcher->deleteLater(); busy_ = false; controls_->setEnabled(true);
        present(result.snapshot, "Installed ryzen_smu driver; freshness and sample timing are controlled by that driver.");
    });
    const auto reader = reader_;
    // Worker owns its reader/options and never captures UI objects. Closing the
    // panel disconnects presentation; it does not claim to abort a kernel read.
    watcher->setFuture(QtConcurrent::run([reader, opt] { return readAmdPmDriver(reader, opt); }));
}
bool AmdPmPanel::loadSnapshotFile(const QString &path) {
    if (busy_) return false;
    clear(); std::vector<std::uint8_t> bytes; AmdPmSnapshot result;
    result.error = octool::platform::readBoundedFile(path.toStdString(), bytes, amdPmCaptureMaximumBytes);
    if (result.error) result.detail = "Cannot read PM snapshot file";
    else result = parseAmdPmCapture(std::string(bytes.begin(), bytes.end()));
    present(result, "Offline snapshot: " + path); return !result.error;
}
bool AmdPmPanel::loadRawFile(const QString &path, std::uint32_t version) {
    if (busy_) return false;
    clear(); AmdPmOptions opt; if (!options(opt)) return false;
    AmdPmSnapshot result; result.version = version; const auto expected = amdPmTableSize(version);
    if (!expected) { result.error = -ENOTSUP; result.detail = "Select a supported exact raw table version"; }
    else {
        std::vector<std::uint8_t> bytes; result.error = octool::platform::readBoundedFile(path.toStdString(), bytes, expected);
        if (result.error) result.detail = "Cannot read bounded raw PM table";
        else result = decodeAmdPm(bytes, version, opt);
    }
    present(result, "Offline raw table: " + path); return !result.error;
}
void AmdPmPanel::present(const AmdPmSnapshot &s, const QString &source) {
    snapshot_ = s; table_->setRowCount(0);
    const QSignalBlocker a(version_), b(scale_), c(bclk_);
    const int index = version_->findData(s.version); version_->setCurrentIndex(index < 0 ? 0 : index);
    scale_->setChecked(s.options.hasBclk); bclk_->setText(s.options.hasBclk ? QString::number(s.options.bclkMHz, 'g', 17) : QString());
    QString metadata = QString("Table %1 | captured %2 / expected %3 bytes | no table checksum")
        .arg(hex(s.version)).arg(qulonglong(s.capturedBytes)).arg(qulonglong(s.expectedBytes));
    if (s.graniteRidge && s.commonPowerTag.byteCount) {
        const auto &tag = s.commonPowerTag;
        metadata += QString(" | PM word 295 %1 | firmware label %2")
            .arg(QString::fromStdString(tag.bytesHex),
                 tag.label.empty() ? QString("unknown") : QString("'%1'").arg(QString::fromStdString(tag.label)));
    }
    const auto services = granitePmCommonWordsSummary(s.commonServiceWords);
    if (!services.empty()) metadata += " | " + QString::fromStdString(services);
    metadata_->setText(metadata);
    showFields(); copy_->setEnabled(!s.fields.empty());
    QString status = source;
    if (s.error) status += "\n" + QString::fromStdString(s.detail) + " (" + QString::fromLocal8Bit(std::strerror(-s.error)) + ")";
    else if (s.graniteRidge) status += "\n" + QString::fromStdString(s.detail);
    else status += "\nStored values decoded. BCLK correction uses the supplied value. Original-monitor units, active policies and physical targets are unverified.";
    status_->setText(status);
}
void AmdPmPanel::showFields() {
    layoutAuditJson_.clear(); copyAudit_->setEnabled(false);
    table_->setHorizontalHeaderLabels({"Field", "Stored value", "Unit", "Scaled clock (MHz)", "Raw word", "Offset", "Status"});
    const auto &s = snapshot_;
    const int index = view_->currentIndex();
    const bool original = index != 0 || s.graniteRidge;
    const char *groups[] = {"power", "workload", "power_model", "voltage_policy", "limit_contributors",
        "link_bandwidth", "internal_clocks", "gmi_storage", "dimm_storage", "pcie_storage", "core_storage", "ccd_storage"};
    const auto &fields = (index == 0 || index == 15 || index == 16) ? s.fields :
        index == 17 ? s.graniteLiveCalibrated :
        index == 1 ? s.originalLimits :
        index < 7 ? s.originalPackage : index < 9 ? s.originalFabric : index < 12 ? s.originalArrays :
        index == 12 ? s.firmwareCores : index == 13 ? s.firmwareCcds : s.graniteRaw;
    table_->setRowCount(0);
    for (const auto &f : fields) {
        if (index == 15 && f.group != "granite_dpm_clock" && f.group != "granite_dpm_voltage" && f.group != "granite_dpm_share") continue;
        if (index == 16 && f.group != "granite_target_config" && f.group != "granite_local_config") continue;
        if (index >= 2 && index < 14 && f.group != groups[index-2]) continue;
        const int row = table_->rowCount(); table_->insertRow(row);
        QString state = f.error ? "Non-finite stored value" : f.scaleError ? "Clock scaling out of range" :
            f.group == GranitePmPolicyPublicationGroup ? granitePmPolicyPublicationStatus(f) :
            f.group == "granite_live_power" ? "Live-calibrated (0x00620205 / 98.87.0); rail and freshness unverified" :
            f.group == "granite_live_clock" ? "Live-calibrated (0x00620205 / 98.87.0); averaged clock, freshness unverified" :
            f.producerKind=="model" ? "Model output; unit unverified" :
            f.alternativeConfigurationInputs ? "Configuration mirror; may retain old value" :
            f.producerKind=="configuration" ? "Configuration mirror; unit unverified" :
            f.producerKind=="counter_rate" ? "Counter rate; unit unverified" :
            f.group == "granite_command_mirror" ? "Software command mirror; not readback" :
            f.group == "granite_shared_request" ? "Shared request mirror; not readback" :
            f.group == "granite_dpm_clock" ? "Clock policy; not measured frequency" :
            f.group == "granite_dpm_voltage" ? "Voltage policy; not device readback" :
            f.group == "granite_dpm_share" ? "Sample share; not time residency" :
            f.group == "granite_svi" ? "98.84.0 unit; freshness and rail unverified" :
            s.graniteRidge && f.group=="core_storage" && f.row==1 ? "Voltage model; not measured VCore (98.84.0 static axis; live 98.87.0 may read >1.6)" :
            s.graniteRidge && f.group=="core_storage" && (f.row==9 || f.row==10) ? "Request policy; not measured clock" :
            s.graniteRidge && ((f.group=="core_storage" && f.row==3) || (f.group=="ccd_storage" && f.row==5)) ? "Frequency model; not measured clock" :
            s.graniteRidge && f.group=="ccd_storage" && f.row==10 ? "Fused frequency policy; not readback" :
            s.graniteRidge && f.unit=="code" ? "98.84.0 code; meaning unverified" :
            s.graniteRidge && ((f.group=="core_storage" && f.row>=13 && f.row<=17) ||
                (f.group=="ccd_storage" && (f.row==9 || f.row==11))) ? "98.84.0 unit; counter unverified" :
            !f.unitEvidence.empty() ? "Unit from SMU 98.84.0 reference" :
            original ? "Units unverified" : f.clock && !s.options.hasBclk ? "BCLK not supplied" : "Decoded";
        QString label = QString::fromStdString(f.name) +
            (s.graniteRidge && index==12 ? QString(" [CCD slot %1, core slot %2]").arg(f.slot/8).arg(f.slot%8) :
             f.slotCount > 1 ? QString(" [slot %1]").arg(f.slot) : QString());
        if (index >= 12 && index <= 13) {
            const unsigned ccdSlot = index == 12 ? f.slot / 8 : f.slot;
            if (ccdSlot < firmwareCcdIds_.size()) {
                label += QString(" [FW CCD %1").arg(firmwareCcdIds_[ccdSlot]);
                if (index == 12) label += QString(", core slot %1").arg(f.slot % 8);
                label += "]";
            }
        }
        const auto counterStatus = granitePmCounterRateStatus(s.counterRatesComparison, f);
        if (!counterStatus.empty()) {
            const QString detail = QString::fromStdString(counterStatus);
            if (f.error || f.scaleError) state += ". " + detail;
            else state = detail;
        }
        const QStringList values{label, f.error ? "Unavailable" : number(f.value), original && f.unitEvidence.empty() ? QString("Unverified") : QString::fromStdString(f.unit),
            f.scaled ? number(f.scaledValue) : QString("—"), hex(f.raw), hex(f.offset), state};
        for (int col = 0; col < values.size(); ++col) table_->setItem(row, col, new QTableWidgetItem(values[col]));
        if (s.graniteRidge && f.group == "core_storage" && f.row == 1) {
            const QString warning = "Firmware core voltage model (98.84.0 static axis), not measured physical VCore. "
                "Live 9950X3D2 / SMU 98.87.0 captures can read 1.60..2.33 on this row while measured VCore is ~1.20-1.25 V.";
            for (int col : {0, 1, 2, 6}) table_->item(row, col)->setToolTip(warning);
        }
        if (!f.producerNote.empty()) {
            QString note=QString::fromStdString(f.producerNote);
            if(f.producerSourceAddress) {
                const bool smu = f.group == "granite_target_config" || f.group == "granite_local_config" ||
                                 f.group == GranitePmPolicyPublicationGroup;
                note += QString(smu?"\nReference SMU-local producer: ":"\nReference MP5-local producer: ")+hex(f.producerSourceAddress);
                if(!f.counterSourceAddresses.empty()) {
                    QStringList addresses;
                    for(auto address:f.counterSourceAddresses) addresses << hex(address);
                    note += "\nReference counter registers: "+addresses.join(", ");
                    if(index==13 && f.row==8) note += " (low word, high word, tag)";
                }
                note += "\nThese reference coordinates are not host addresses or physical core identities.";
            }
            for (int col : {0, 2, 6}) table_->item(row,col)->setToolTip(note);
        }
    }
    table_->resizeColumnsToContents();
}
