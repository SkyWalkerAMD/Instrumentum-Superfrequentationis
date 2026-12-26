// SPDX-License-Identifier: GPL-2.0-only
#include "r8_new_panels_widget.h"

#include <QCloseEvent>
#include <QFile>
#include <QFileDialog>
#include <QFont>
#include <QFontMetrics>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLinearGradient>
#include <QLineEdit>
#include <QMessageBox>
#include <QPainter>
#include <QPen>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <cerrno>
#include <string>

namespace octool { namespace gui {
namespace {

QLabel *makeLabel(const QString &objName, const QString &text, QWidget *parent) {
    auto *lbl = new QLabel(text, parent);
    lbl->setObjectName(objName);
    QFont f = lbl->font();
    f.setPointSize(9);
    lbl->setFont(f);
    return lbl;
}

QLineEdit *makeEdit(const QString &objName, QWidget *parent) {
    auto *ed = new QLineEdit(parent);
    ed->setObjectName(objName);
    QFont f = ed->font();
    f.setPointSize(9);
    ed->setFont(f);
    return ed;
}

QPushButton *makeButton(const QString &objName, const QString &text, QWidget *parent) {
    auto *btn = new QPushButton(text, parent);
    btn->setObjectName(objName);
    QFont f = btn->font();
    f.setPointSize(9);
    btn->setFont(f);
    return btn;
}

QFrame *makeHLine(const QString &objName, QWidget *parent) {
    auto *line = new QFrame(parent);
    line->setObjectName(objName);
    line->setFrameShape(QFrame::HLine);
    line->setFrameShadow(QFrame::Sunken);
    line->setLineWidth(4);
    return line;
}

QColor rgbToQColor(const octool::core::R8RgbColor &c) {
    return QColor(static_cast<int>(c.r), static_cast<int>(c.g), static_cast<int>(c.b));
}

} // namespace

// ============================================================================
// 1. R8GptMbPanel Implementation
// ============================================================================

R8GptMbPanel::R8GptMbPanel(std::shared_ptr<octool::core::R8EcTransport> ec,
                           std::shared_ptr<octool::core::R8SmbusI2cTransport> ecSmbus,
                           bool strixHalo,
                           QWidget *parent)
    : QWidget(parent),
      ec_(std::move(ec)),
      ecSmbus_(std::move(ecSmbus)),
      controller_(ec_.get(), ecSmbus_.get(), strixHalo,
                  octool::core::R8PanelPolicy::SafeHardwareWrite) {
    setObjectName(QStringLiteral("gpt_mb"));
    setWindowTitle(QStringLiteral("GPT MB"));
    resize(540, 619);

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(12, 10, 12, 10);
    root->setSpacing(6);

    auto *headerRow = new QHBoxLayout();
    headerRow->addStretch(1);
    auto *mvHeader = makeLabel(QStringLiteral("label_15"), QStringLiteral("MV"), this);
    headerRow->addWidget(mvHeader);
    headerRow->addStretch(1);
    root->addLayout(headerRow);

    // Top 7 VRM rows + 3 EC-SMBus 0x28 rows + pushButton
    auto *topArea = new QHBoxLayout();
    auto *vrmGrid = new QGridLayout();
    vrmGrid->setContentsMargins(0, 0, 0, 0);

    const auto addRow = [&](QGridLayout *grid, int row,
                            const QString &nameObj, const QString &caption,
                            const QString &valObj, QLabel *&valOut,
                            const QString &editObj, QLineEdit *&editOut) {
        auto *nameLbl = makeLabel(nameObj, caption, this);
        valOut = makeLabel(valObj, QStringLiteral("0"), this);
        editOut = makeEdit(editObj, this);
        grid->addWidget(nameLbl, row, 0);
        grid->addWidget(valOut, row, 1);
        grid->addWidget(editOut, row, 2);
    };

    addRow(vrmGrid, 0, "label",   "Vcore",             "label_8",  label_8_,  "lineEdit",    lineEdit_);
    addRow(vrmGrid, 1, "label_2", "VCCD",              "label_9",  label_9_,  "lineEdit_2",  lineEdit_2_);
    addRow(vrmGrid, 2, "label_3", "VSOC",              "label_10", label_10_, "lineEdit_3",  lineEdit_3_);
    addRow(vrmGrid, 3, "label_4", "VDDIO A",           "label_11", label_11_, "lineEdit_4",  lineEdit_4_);
    addRow(vrmGrid, 4, "label_5", "VDDIO B",           "label_12", label_12_, "lineEdit_5",  lineEdit_5_);
    addRow(vrmGrid, 5, "label_7", "MemVDDQ A",         "label_13", label_13_, "lineEdit_6",  lineEdit_6_);
    addRow(vrmGrid, 6, "label_6", "MemVDDQ B",         "label_14", label_14_, "lineEdit_7",  lineEdit_7_);
    addRow(vrmGrid, 7, "label_52","DRAM VDD A Offset", "label_50", label_50_, "lineEdit_8",  lineEdit_8_);
    addRow(vrmGrid, 8, "label_55","DRAM VDD B Offset", "label_16", label_16_, "lineEdit_9",  lineEdit_9_);
    addRow(vrmGrid, 9, "label_48","1V8",               "label_17", label_17_, "lineEdit_15", lineEdit_15_);

    topArea->addLayout(vrmGrid, 1);
    auto *btnCol = new QVBoxLayout();
    pushButton_ = makeButton(QStringLiteral("pushButton"), QStringLiteral("Apply"), this);
    btnCol->addWidget(pushButton_);
    btnCol->addStretch(1);
    topArea->addLayout(btnCol);
    root->addLayout(topArea);

    root->addWidget(makeHLine(QStringLiteral("line"), this));

    // OCP section
    auto *ocpArea = new QHBoxLayout();
    auto *ocpGrid = new QGridLayout();
    ocpGrid->setContentsMargins(0, 0, 0, 0);
    addRow(ocpGrid, 0, "label_24", "VCore OCP", "label_28", label_28_, "lineEdit_12", lineEdit_12_);
    addRow(ocpGrid, 1, "label_25", "VCCD OCP",  "label_29", label_29_, "lineEdit_13", lineEdit_13_);
    addRow(ocpGrid, 2, "label_26", "VSOC OCP",  "label_30", label_30_, "lineEdit_14", lineEdit_14_);
    ocpArea->addLayout(ocpGrid, 1);
    auto *ocpBtnCol = new QVBoxLayout();
    pushButton_2_ = makeButton(QStringLiteral("pushButton_2"), QStringLiteral("Apply"), this);
    ocpBtnCol->addWidget(pushButton_2_);
    ocpBtnCol->addStretch(1);
    ocpArea->addLayout(ocpBtnCol);
    root->addLayout(ocpArea);

    root->addWidget(makeHLine(QStringLiteral("line_2"), this));

    // VMax / VMin section
    auto *limArea = new QHBoxLayout();
    auto *limGrid = new QGridLayout();
    limGrid->setContentsMargins(0, 0, 0, 0);
    addRow(limGrid, 0, "label_40", "VMax", "label_39", label_39_, "lineEdit_20", lineEdit_20_);
    addRow(limGrid, 1, "label_41", "VMin", "label_42", label_42_, "lineEdit_19", lineEdit_19_);
    limArea->addLayout(limGrid, 1);
    auto *limBtnCol = new QVBoxLayout();
    pushButton_5_ = makeButton(QStringLiteral("pushButton_5"), QStringLiteral("Apply"), this);
    limBtnCol->addWidget(pushButton_5_);
    limBtnCol->addStretch(1);
    limArea->addLayout(limBtnCol);
    root->addLayout(limArea);

    statusLabel_ = makeLabel(QStringLiteral("statusLabel"), QString(), this);
    statusLabel_->setWordWrap(true);
    root->addWidget(statusLabel_);

    connect(pushButton_, &QPushButton::clicked, this, &R8GptMbPanel::on_pushButton_clicked);
    connect(pushButton_2_, &QPushButton::clicked, this, &R8GptMbPanel::on_pushButton_2_clicked);
    connect(pushButton_5_, &QPushButton::clicked, this, &R8GptMbPanel::on_pushButton_5_clicked);

    refresh();
}

R8GptMbPanel::~R8GptMbPanel() = default;

QString R8GptMbPanel::statusText() const {
    return statusLabel_ ? statusLabel_->text() : QString();
}

void R8GptMbPanel::setStatus(const QString &text, bool isError) {
    if (!statusLabel_) return;
    statusLabel_->setText(text);
    statusLabel_->setProperty("errorState", isError);
}

bool R8GptMbPanel::confirmWrite(const QString &actionTitle, const QString &summary) {
    if (!confirmWrites_) return true;
    if (confirmCb_) return confirmCb_(actionTitle, summary);
    const auto reply = QMessageBox::question(
        this, actionTitle, summary,
        QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
    return reply == QMessageBox::Yes;
}

void R8GptMbPanel::applySnapshotToUi(const octool::core::R8GptMbSnapshot &snap) {
    lastSnapshot_ = snap;
    if (snap.error != 0) {
        setStatus(QStringLiteral("Refresh error (%1) at %2")
                      .arg(snap.error)
                      .arg(QString::fromStdString(snap.failedStep)),
                  true);
        return;
    }
    label_8_->setText(QString::number(snap.vcoreMv));
    label_9_->setText(QString::number(snap.vccdMv));
    label_10_->setText(QString::number(snap.vsocMv));
    label_11_->setText(QString::number(snap.vddioAMv));
    label_12_->setText(QString::number(snap.vddioBMv));
    label_13_->setText(QString::number(snap.memVddqAMv));
    label_14_->setText(QString::number(snap.memVddqBMv));
    // Match verified refresh order: VMax first, VMin second
    label_39_->setText(QString::number(snap.vmaxMv));
    label_42_->setText(QString::number(snap.vminMv));
    label_28_->setText(QString::number(snap.vcoreOcpA));
    label_29_->setText(QString::number(snap.vccdOcpA));
    label_30_->setText(QString::number(snap.vsocOcpA));
    label_50_->setText(QString::number(snap.dramVddAOffsetMv));
    label_16_->setText(QString::number(snap.dramVddBOffsetMv));
    label_17_->setText(QString::number(snap.rail1v8Mv));
    setStatus(QStringLiteral("Ready"), false);
}

bool R8GptMbPanel::refresh() {
    const auto snap = controller_.refresh();
    applySnapshotToUi(snap);
    return snap.error == 0;
}

void R8GptMbPanel::on_pushButton_clicked() {
    if (!confirmWrite(QStringLiteral("Confirm Voltage Write"),
                      QStringLiteral("Apply non-empty GPT MB voltage settings to hardware?"))) {
        setStatus(QStringLiteral("Voltage write cancelled"), false);
        return;
    }
    octool::core::R8GptMbVoltageEdits edits;
    edits.vcore = lineEdit_->text().toStdString();
    edits.vccd = lineEdit_2_->text().toStdString();
    edits.vsoc = lineEdit_3_->text().toStdString();
    edits.vddioA = lineEdit_4_->text().toStdString();
    edits.vddioB = lineEdit_5_->text().toStdString();
    edits.memVddqA = lineEdit_6_->text().toStdString();
    edits.memVddqB = lineEdit_7_->text().toStdString();
    edits.dramVddAOffset = lineEdit_8_->text().toStdString();
    edits.dramVddBOffset = lineEdit_9_->text().toStdString();
    edits.rail1v8 = lineEdit_15_->text().toStdString();

    const auto res = controller_.applyVoltages(edits);
    if (res.error != 0) {
        setStatus(QStringLiteral("Error (%1): %2")
                      .arg(res.error)
                      .arg(QString::fromStdString(res.detail)),
                  true);
        return;
    }
    applySnapshotToUi(res.snapshot);
    setStatus(QStringLiteral("Applied!"), false);
    if (showInfoDialogs_ && res.showsDialog) {
        QMessageBox::information(this, QString::fromStdString(res.dialogTitle),
                                 QString::fromStdString(res.dialogText), QMessageBox::Ok);
    }
}

void R8GptMbPanel::on_pushButton_2_clicked() {
    if (!confirmWrite(QStringLiteral("Confirm OCP Write"),
                      QStringLiteral("Apply non-empty GPT MB OCP limits to hardware?"))) {
        setStatus(QStringLiteral("OCP write cancelled"), false);
        return;
    }
    octool::core::R8GptMbOcpEdits edits;
    edits.vcoreOcp = lineEdit_12_->text().toStdString();
    edits.vccdOcp = lineEdit_13_->text().toStdString();
    edits.vsocOcp = lineEdit_14_->text().toStdString();

    const auto res = controller_.applyOcp(edits);
    if (res.error != 0) {
        setStatus(QStringLiteral("Error (%1): %2")
                      .arg(res.error)
                      .arg(QString::fromStdString(res.detail)),
                  true);
        return;
    }
    applySnapshotToUi(res.snapshot);
    setStatus(QStringLiteral("Applied!"), false);
    if (showInfoDialogs_ && res.showsDialog) {
        QMessageBox::information(this, QString::fromStdString(res.dialogTitle),
                                 QString::fromStdString(res.dialogText), QMessageBox::Ok);
    }
}

void R8GptMbPanel::on_pushButton_5_clicked() {
    if (!confirmWrite(QStringLiteral("Confirm VMax/VMin Write"),
                      QStringLiteral("Apply non-empty GPT MB VMax/VMin limits to hardware?"))) {
        setStatus(QStringLiteral("VMax/VMin write cancelled"), false);
        return;
    }
    octool::core::R8GptMbVLimitEdits edits;
    edits.vmax = lineEdit_20_->text().toStdString();
    edits.vmin = lineEdit_19_->text().toStdString();

    const auto res = controller_.applyVLimits(edits);
    if (res.error != 0) {
        setStatus(QStringLiteral("Error (%1): %2")
                      .arg(res.error)
                      .arg(QString::fromStdString(res.detail)),
                  true);
        return;
    }
    // Verified spec: pushButton_5 shows NO QMessageBox dialog on success
    applySnapshotToUi(res.snapshot);
    setStatus(QStringLiteral("VMax/VMin applied"), false);
}

// ============================================================================
// 2. R8NvlMb3Panel Implementation
// ============================================================================

R8NvlMb3Panel::R8NvlMb3Panel(int mode,
                             std::shared_ptr<octool::core::R8EcTransport> ec,
                             std::shared_ptr<octool::core::R8SmbusI2cTransport> nvlI2c,
                             std::shared_ptr<octool::core::R8SmbusI2cTransport> mbSmb,
                             std::shared_ptr<octool::core::R8SmbusI2cTransport> ecSmbus,
                             QWidget *parent)
    : QWidget(parent),
      ec_(std::move(ec)),
      nvlI2c_(std::move(nvlI2c)),
      mbSmb_(std::move(mbSmb)),
      ecSmbus_(std::move(ecSmbus)),
      controller_(mode, ec_.get(), nvlI2c_.get(), mbSmb_.get(), ecSmbus_.get(),
                  octool::core::R8PanelPolicy::SafeHardwareWrite) {
    setObjectName(QStringLiteral("nvl_mb"));
    setWindowTitle(QStringLiteral("NVL MB"));
    resize(427, 870);

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(10, 8, 10, 8);
    root->setSpacing(4);

    auto *hdrRow = new QHBoxLayout();
    hdrRow->addStretch(1);
    hdrRow->addWidget(makeLabel(QStringLiteral("label_15"), QStringLiteral("MV"), this));
    hdrRow->addStretch(1);
    root->addLayout(hdrRow);

    auto *topArea = new QHBoxLayout();
    auto *grid = new QGridLayout();
    grid->setContentsMargins(0, 0, 0, 0);

    const auto addRow = [&](QGridLayout *g, int row,
                            const QString &nameObj, const QString &caption,
                            const QString &valObj, QLabel *&valOut,
                            const QString &editObj, QLineEdit *&editOut) {
        auto *nameLbl = makeLabel(nameObj, caption, this);
        valOut = makeLabel(valObj, QStringLiteral("0"), this);
        editOut = makeEdit(editObj, this);
        g->addWidget(nameLbl, row, 0);
        g->addWidget(valOut, row, 1);
        g->addWidget(editOut, row, 2);
    };

    // Upper 9 rows + 5 lower direct-positioned rails
    addRow(grid, 0,  "label",    "Vcore",       "label_8",  label_8_,  "lineEdit",    lineEdit_);
    addRow(grid, 1,  "label_2",  "VCCSA",       "label_9",  label_9_,  "lineEdit_2",  lineEdit_2_);
    addRow(grid, 2,  "label_3",  "VCCIO",       "label_10", label_10_, "lineEdit_3",  lineEdit_3_);
    addRow(grid, 3,  "label_4",  "1.8V_CPU",    "label_11", label_11_, "lineEdit_4",  lineEdit_4_);
    addRow(grid, 4,  "label_5",  "1.8V_SOC",    "label_12", label_12_, "lineEdit_5",  lineEdit_5_);
    addRow(grid, 5,  "label_7",  "1.8V_Quiet",  "label_13", label_13_, "lineEdit_6",  lineEdit_6_);
    addRow(grid, 6,  "label_6",  "VNNAON",      "label_14", label_14_, "lineEdit_7",  lineEdit_7_);
    addRow(grid, 7,  "label_24", "VNN_Quiet",   "label_25", label_25_, "lineEdit_12", lineEdit_12_);
    addRow(grid, 8,  "label_27", "MC Volt",     "label_28", label_28_, "lineEdit_13", lineEdit_13_);
    addRow(grid, 9,  "label_37", "VCCIO_Quiet", "label_38", label_38_, "lineEdit_18", lineEdit_18_);
    addRow(grid, 10, "label_30", "1.8V_A",      "label_29", label_29_, "lineEdit_14", lineEdit_14_);
    addRow(grid, 11, "label_36", "0.85V",       "label_35", label_35_, "lineEdit_17", lineEdit_17_);
    addRow(grid, 12, "label_32", "1.25V",       "label_31", label_31_, "lineEdit_15", lineEdit_15_);
    addRow(grid, 13, "label_33", "GT",          "label_34", label_34_, "lineEdit_16", lineEdit_16_);

    topArea->addLayout(grid, 1);
    auto *btnCol = new QVBoxLayout();
    pushButton_ = makeButton(QStringLiteral("pushButton"), QStringLiteral("Apply"), this);
    pushButton_3_ = makeButton(QStringLiteral("pushButton_3"), QStringLiteral("Save Profile"), this);
    pushButton_4_ = makeButton(QStringLiteral("pushButton_4"), QStringLiteral("Load Profile"), this);
    btnCol->addWidget(pushButton_);
    btnCol->addWidget(pushButton_3_);
    btnCol->addWidget(pushButton_4_);
    btnCol->addStretch(1);
    topArea->addLayout(btnCol);
    root->addLayout(topArea);

    root->addWidget(makeHLine(QStringLiteral("line"), this));

    // LL / OCP / Offset block
    auto *tuneArea = new QHBoxLayout();
    auto *tuneGrid = new QGridLayout();
    tuneGrid->setContentsMargins(0, 0, 0, 0);
    addRow(tuneGrid, 0, "label_16", "VCore LL",     "label_20", label_20_, "lineEdit_8",  lineEdit_8_);
    addRow(tuneGrid, 1, "label_17", "VCCSA LL",     "label_21", label_21_, "lineEdit_9",  lineEdit_9_);
    addRow(tuneGrid, 2, "label_18", "VCore OCP",    "label_22", label_22_, "lineEdit_10", lineEdit_10_);
    addRow(tuneGrid, 3, "label_19", "VCCSA OCP",    "label_23", label_23_, "lineEdit_11", lineEdit_11_);
    addRow(tuneGrid, 4, "label_44", "VCore Offset", "label_43", label_43_, "lineEdit_21", lineEdit_21_);
    tuneArea->addLayout(tuneGrid, 1);
    auto *tuneBtnCol = new QVBoxLayout();
    pushButton_2_ = makeButton(QStringLiteral("pushButton_2"), QStringLiteral("Apply"), this);
    tuneBtnCol->addWidget(pushButton_2_);
    tuneBtnCol->addStretch(1);
    tuneArea->addLayout(tuneBtnCol);
    root->addLayout(tuneArea);

    // Verified spec: divider line_2 remains VISIBLE in nvl_mb3!
    root->addWidget(makeHLine(QStringLiteral("line_2"), this));

    // VMax / VMin block (all 7 controls hidden in nvl_mb3)
    auto *limArea = new QHBoxLayout();
    auto *limGrid = new QGridLayout();
    limGrid->setContentsMargins(0, 0, 0, 0);
    addRow(limGrid, 0, "label_40", "VMax", "label_39", label_39_, "lineEdit_20", lineEdit_20_);
    addRow(limGrid, 1, "label_41", "VMin", "label_42", label_42_, "lineEdit_19", lineEdit_19_);
    limArea->addLayout(limGrid, 1);
    pushButton_5_ = makeButton(QStringLiteral("pushButton_5"), QStringLiteral("Apply"), this);
    limArea->addWidget(pushButton_5_);
    root->addLayout(limArea);

    statusLabel_ = makeLabel(QStringLiteral("statusLabel"), QString(), this);
    statusLabel_->setWordWrap(true);
    root->addWidget(statusLabel_);

    // Unconditionally hide the exact 13 widgets shared across mode == 3 and mode == 0!
    for (const char *hiddenName : octool::core::r8NvlMb3HiddenWidgetNames()) {
        if (auto *w = findChild<QWidget *>(QString::fromLatin1(hiddenName))) {
            w->setHidden(true);
        }
    }

    connect(pushButton_, &QPushButton::clicked, this, &R8NvlMb3Panel::on_pushButton_clicked);
    connect(pushButton_2_, &QPushButton::clicked, this, &R8NvlMb3Panel::on_pushButton_2_clicked);
    connect(pushButton_3_, &QPushButton::clicked, this, &R8NvlMb3Panel::on_pushButton_3_clicked);
    connect(pushButton_4_, &QPushButton::clicked, this, &R8NvlMb3Panel::on_pushButton_4_clicked);
    connect(pushButton_5_, &QPushButton::clicked, this, &R8NvlMb3Panel::on_pushButton_5_clicked);

    if (!controller_.isValid()) {
        pushButton_->setEnabled(false);
        pushButton_2_->setEnabled(false);
        pushButton_3_->setEnabled(false);
        pushButton_4_->setEnabled(false);
        setStatus(QStringLiteral("Unsupported nvl_mb3 mode (%1) or missing transport").arg(mode), true);
        return;
    }

    controller_.initializeVrm();
    refresh();
}

R8NvlMb3Panel::~R8NvlMb3Panel() = default;

QString R8NvlMb3Panel::statusText() const {
    return statusLabel_ ? statusLabel_->text() : QString();
}

void R8NvlMb3Panel::setStatus(const QString &text, bool isError) {
    if (!statusLabel_) return;
    statusLabel_->setText(text);
    statusLabel_->setProperty("errorState", isError);
}

bool R8NvlMb3Panel::confirmWrite(const QString &actionTitle, const QString &summary) {
    if (!confirmWrites_) return true;
    if (confirmCb_) return confirmCb_(actionTitle, summary);
    const auto reply = QMessageBox::question(
        this, actionTitle, summary,
        QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
    return reply == QMessageBox::Yes;
}

void R8NvlMb3Panel::applySnapshotToUi(const octool::core::R8NvlMb3Snapshot &snap) {
    lastSnapshot_ = snap;
    for (const auto &entry : snap.labels) {
        if (auto *lbl = findChild<QLabel *>(QString::fromLatin1(entry.objectName))) {
            lbl->setText(QString::fromStdString(entry.text));
        }
    }
    if (snap.error != 0) {
        setStatus(QStringLiteral("Refresh error (%1) at %2")
                      .arg(snap.error)
                      .arg(QString::fromStdString(snap.failedStep)),
                  true);
    } else {
        const QString modeTag = (snap.mode == octool::core::R8NvlMb3Mode::NvlI2cAndMbSmb)
            ? QStringLiteral("mode 3 (NVL_I2C + MB_SMB)")
            : QStringLiteral("mode 0 (ECSMB)");
        setStatus(QStringLiteral("Ready - %1").arg(modeTag), false);
    }
}

bool R8NvlMb3Panel::refresh() {
    if (!controller_.isValid()) return false;
    const auto snap = controller_.refresh();
    applySnapshotToUi(snap);
    return snap.error == 0;
}

void R8NvlMb3Panel::on_pushButton_clicked() {
    if (!controller_.isValid()) return;
    if (!confirmWrite(QStringLiteral("Confirm Voltage Write"),
                      QStringLiteral("Apply non-empty NVL MB voltage settings to hardware?"))) {
        setStatus(QStringLiteral("Voltage write cancelled"), false);
        return;
    }
    octool::core::R8NvlMb3VoltageEdits edits;
    edits.vcore = lineEdit_->text().toStdString();
    edits.gt = lineEdit_16_->text().toStdString();
    edits.vccsa = lineEdit_2_->text().toStdString();
    edits.vccio = lineEdit_3_->text().toStdString();
    edits.rail1v8Cpu = lineEdit_4_->text().toStdString();
    edits.rail1v8Soc = lineEdit_5_->text().toStdString();
    edits.rail1v8Quiet = lineEdit_6_->text().toStdString();
    edits.vnnaon = lineEdit_7_->text().toStdString();
    edits.mcVolt = lineEdit_13_->text().toStdString();
    edits.rail1v8A = lineEdit_14_->text().toStdString();
    edits.rail0v85 = lineEdit_17_->text().toStdString();
    edits.rail1v25 = lineEdit_15_->text().toStdString();

    const auto res = controller_.applyVoltages(edits);
    if (res.error != 0) {
        setStatus(QStringLiteral("Error (%1): %2")
                      .arg(res.error)
                      .arg(QString::fromStdString(res.detail)),
                  true);
        return;
    }
    applySnapshotToUi(res.snapshot);
    setStatus(QStringLiteral("Applied!"), false);
    if (showInfoDialogs_ && res.showsDialog) {
        QMessageBox::information(this, QString::fromStdString(res.dialogTitle),
                                 QString::fromStdString(res.dialogText), QMessageBox::Ok);
    }
}

void R8NvlMb3Panel::on_pushButton_2_clicked() {
    if (!controller_.isValid()) return;
    if (!confirmWrite(QStringLiteral("Confirm Tuning Write"),
                      QStringLiteral("Apply non-empty NVL MB Offset/LL/OCP settings to hardware?"))) {
        setStatus(QStringLiteral("Tuning write cancelled"), false);
        return;
    }
    octool::core::R8NvlMb3TuningEdits edits;
    edits.vcoreOffset = lineEdit_21_->text().toStdString();
    edits.vcoreLl = lineEdit_8_->text().toStdString();
    edits.vccsaLl = lineEdit_9_->text().toStdString();
    edits.vcoreOcp = lineEdit_10_->text().toStdString();
    edits.vccsaOcp = lineEdit_11_->text().toStdString();

    const auto res = controller_.applyTuning(edits);
    if (res.error != 0) {
        setStatus(QStringLiteral("Error (%1): %2")
                      .arg(res.error)
                      .arg(QString::fromStdString(res.detail)),
                  true);
        return;
    }
    applySnapshotToUi(res.snapshot);
    setStatus(QStringLiteral("Applied!"), false);
    if (showInfoDialogs_ && res.showsDialog) {
        QMessageBox::information(this, QString::fromStdString(res.dialogTitle),
                                 QString::fromStdString(res.dialogText), QMessageBox::Ok);
    }
}

bool R8NvlMb3Panel::saveProfileToFile(const QString &filePath) {
    if (!controller_.isValid() || filePath.isEmpty()) return false;
    std::string csv;
    std::string detail;
    const int rc = controller_.saveProfileCsv(csv, &detail);
    if (rc != 0) {
        setStatus(QStringLiteral("Save failed (%1): %2").arg(rc).arg(QString::fromStdString(detail)), true);
        return false;
    }
    QFile file(filePath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        setStatus(QStringLiteral("File not saved"), true);
        if (showInfoDialogs_) {
            QMessageBox::information(this, QStringLiteral(".."), QStringLiteral("File not saved"), QMessageBox::Ok);
        }
        return false;
    }
    const QByteArray bytes(csv.data(), static_cast<int>(csv.size()));
    if (file.write(bytes) != bytes.size()) {
        setStatus(QStringLiteral("File write incomplete"), true);
        return false;
    }
    file.close();
    setStatus(QStringLiteral("Profile saved"), false);
    return true;
}

bool R8NvlMb3Panel::loadProfileFromFile(const QString &filePath) {
    if (!controller_.isValid() || filePath.isEmpty()) return false;
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        setStatus(QStringLiteral("Profile not loaded"), true);
        if (showInfoDialogs_) {
            QMessageBox::information(this, QStringLiteral("Error"), QStringLiteral("Profile not loaded"), QMessageBox::Ok);
        }
        return false;
    }
    const QByteArray bytes = file.readAll();
    file.close();
    if (!confirmWrite(QStringLiteral("Confirm Profile Load"),
                      QStringLiteral("Apply loaded .vro voltage profile to hardware?"))) {
        setStatus(QStringLiteral("Profile load cancelled"), false);
        return false;
    }
    const auto res = controller_.loadProfileCsv(std::string(bytes.constData(), static_cast<std::size_t>(bytes.size())));
    if (res.error != 0) {
        setStatus(QStringLiteral("Profile error (%1): %2")
                      .arg(res.error)
                      .arg(QString::fromStdString(res.detail)),
                  true);
        if (showInfoDialogs_) {
            QMessageBox::information(this, QStringLiteral("Error"), QStringLiteral("Profile not loaded"), QMessageBox::Ok);
        }
        return false;
    }
    applySnapshotToUi(res.snapshot);
    setStatus(QStringLiteral("Profile applied!"), false);
    if (showInfoDialogs_ && res.showsDialog) {
        QMessageBox::information(this, QStringLiteral("Profile"), QStringLiteral("Applied!"), QMessageBox::Ok);
    }
    return true;
}

void R8NvlMb3Panel::on_pushButton_3_clicked() {
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("Save Profile"), QStringLiteral("volt_profile.vro"),
        tr("Profiles (*.vro)"));
    if (path.isEmpty()) {
        setStatus(QStringLiteral("File not saved"), false);
        return;
    }
    saveProfileToFile(path);
}

void R8NvlMb3Panel::on_pushButton_4_clicked() {
    const QString path = QFileDialog::getOpenFileName(
        this, QStringLiteral("Load Profile"), QStringLiteral("volt_profile.vro"),
        tr("Profiles (*.vro)"));
    if (path.isEmpty()) {
        setStatus(QStringLiteral("Profile not loaded"), false);
        return;
    }
    loadProfileFromFile(path);
}

void R8NvlMb3Panel::on_pushButton_5_clicked() {
    controller_.onPushButton5NoOp();
}

// ============================================================================
// 3. R8NvlPressureWorker, R8NvlPressureChartView & R8NvlPressureChartWidget
// ============================================================================

R8NvlPressureWorker::R8NvlPressureWorker(std::shared_ptr<octool::core::R8EcTransport> ec,
                                         int pollIntervalMs,
                                         QObject *parent)
    : QThread(parent),
      ec_(std::move(ec)),
      stopRequested_(false),
      pollIntervalMs_(pollIntervalMs > 0 ? pollIntervalMs : 100) {}

R8NvlPressureWorker::~R8NvlPressureWorker() {
    stopAndWait();
}

void R8NvlPressureWorker::setPollIntervalMs(int ms) {
    pollIntervalMs_.store(ms > 0 ? ms : 100);
}

void R8NvlPressureWorker::startPolling() {
    if (isRunning()) return;
    stopRequested_.store(false);
    start();
}

void R8NvlPressureWorker::requestStop() {
    stopRequested_.store(true);
}

bool R8NvlPressureWorker::stopAndWait(unsigned long timeoutMs) {
    stopRequested_.store(true);
    if (!isRunning()) return true;
    return wait(timeoutMs);
}

void R8NvlPressureWorker::run() {
    const auto &offsets = octool::core::r8NvlPressureEcOffsets();
    while (!stopRequested_.load()) {
        if (!ec_) {
            emit readFailed(-ENODEV);
        } else {
            bool sweepOk = true;
            for (int i = 0; i < 8 && !stopRequested_.load(); ++i) {
                std::uint8_t raw = 0;
                const int rc = ec_->readEcRamByte(octool::core::R8NvlPressureEngine::kEcBank,
                                                  offsets[static_cast<std::size_t>(i)], raw);
                if (stopRequested_.load()) break;
                if (rc != 0) {
                    emit readFailed(rc);
                    sweepOk = false;
                    break;
                }
                emit done(i, static_cast<int>(raw));
            }
            (void)sweepOk;
        }
        // Cooperative sleep in <= 10 ms slices so closeEvent returns immediately
        int remainingMs = pollIntervalMs_.load();
        while (remainingMs > 0 && !stopRequested_.load()) {
            const int slice = (remainingMs < 10) ? remainingMs : 10;
            QThread::msleep(static_cast<unsigned long>(slice));
            remainingMs -= slice;
        }
    }
}

R8NvlPressureChartView::R8NvlPressureChartView(QWidget *parent)
    : QWidget(parent) {
    setObjectName(QStringLiteral("pressureChartView"));
    setMinimumSize(560, 300);
    setAutoFillBackground(false);
}

QColor R8NvlPressureChartView::warmthColor(int value) {
    return rgbToQColor(octool::core::r8PressureWarmthColor(value, true));
}

void R8NvlPressureChartView::updateValue(int index, int value) {
    if (index < 0 || index >= 8) return;
    const auto idx = static_cast<std::size_t>(index);
    barValues_[idx] = value;
    displayValues_[idx] = value;
    valid_[idx] = true;
    stale_ = false;
    lastError_ = 0;
    staleReason_.clear();
    update();
}

void R8NvlPressureChartView::setFrame(const octool::core::R8NvlPressureFrame &frame) {
    barValues_ = frame.barValues;
    displayValues_ = frame.displayValues;
    valid_ = frame.valid;
    stale_ = frame.stale;
    lastError_ = frame.lastError;
    if (!stale_) staleReason_.clear();
    update();
}

void R8NvlPressureChartView::clearStale(int errorCode, const QString &reason) {
    barValues_.fill(0);
    displayValues_.fill(0);
    valid_.fill(false);
    stale_ = true;
    lastError_ = errorCode;
    staleReason_ = reason;
    update();
}

int R8NvlPressureChartView::barValue(int index) const {
    if (index < 0 || index >= 8) return 0;
    return barValues_[static_cast<std::size_t>(index)];
}

int R8NvlPressureChartView::displayValue(int index) const {
    if (index < 0 || index >= 8) return 0;
    return displayValues_[static_cast<std::size_t>(index)];
}

bool R8NvlPressureChartView::isValidSample(int index) const {
    if (index < 0 || index >= 8) return false;
    return valid_[static_cast<std::size_t>(index)];
}

void R8NvlPressureChartView::paintEvent(QPaintEvent *event) {
    (void)event;
    ++paintCount_;
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const QRectF fullRect = rect();

    // Full chart vertical gradient background (matches QChart::setBackgroundBrush per #57/#59,
    // using SafeHardwareWrite distinct gradient stops fixing duplicate 0.25 stop bug).
    QLinearGradient bg(0.0, fullRect.top(), 0.0, fullRect.bottom());
    for (const auto &stop : octool::core::r8NvlPressureGradientStops(
             octool::core::R8PanelPolicy::SafeHardwareWrite)) {
        bg.setColorAt(stop.position, rgbToQColor(stop.color));
    }
    p.fillRect(fullRect, bg);

    // Subtle dark scrim inside chart area for crisp white typography readability
    const QRectF plotRect(64.0, 44.0,
                          std::max(120.0, fullRect.width() - 180.0),
                          std::max(100.0, fullRect.height() - 88.0));
    p.fillRect(plotRect, QColor(0, 0, 0, 55));
    p.setPen(QPen(QColor(255, 255, 255, 160), 1.0));
    p.drawRect(plotRect);

    // Chart title
    QFont titleFont(QStringLiteral("Arial"), 12, QFont::Bold);
    p.setFont(titleFont);
    p.setPen(Qt::white);
    p.drawText(QRectF(plotRect.left(), 8.0, plotRect.width(), 28.0),
               Qt::AlignCenter, QStringLiteral("Mounting Pressure"));

    // Y-axis label & numeric ticks (0..100 Tightness (%))
    QFont axisFont(QStringLiteral("Arial"), 9, QFont::Bold);
    p.setFont(axisFont);
    for (int tick = 0; tick <= 100; tick += 25) {
        const double y = plotRect.bottom() - (static_cast<double>(tick) / 100.0) * plotRect.height();
        p.setPen(Qt::white);
        p.drawText(QRectF(4.0, y - 9.0, 54.0, 18.0),
                   Qt::AlignRight | Qt::AlignVCenter, QString::number(tick));
    }
    p.save();
    p.translate(16.0, plotRect.center().y());
    p.rotate(-90.0);
    p.drawText(QRectF(-70.0, -10.0, 140.0, 20.0), Qt::AlignCenter, QStringLiteral("Tightness (%)"));
    p.restore();

    // 8 bars (0.7 relative bar width) + verified white Arial 10pt Bold labels (name above, val% below)
    const auto &names = octool::core::r8NvlPressureSensorNames();
    const double slotW = plotRect.width() / 8.0;
    const double barW = slotW * 0.7;

    QFont barLabelFont(QStringLiteral("Arial"), 10, QFont::Bold);
    p.setFont(barLabelFont);

    for (std::size_t i = 0; i < 8; ++i) {
        const double cx = plotRect.left() + (static_cast<double>(i) + 0.5) * slotW;
        const int clampedBar = std::max(0, std::min(100, barValues_[i]));
        const double barH = (static_cast<double>(clampedBar) / 100.0) * plotRect.height();
        const QRectF barRect(cx - barW * 0.5, plotRect.bottom() - barH, barW, barH);

        p.setBrush(warmthColor(barValues_[i]));
        p.setPen(QPen(QColor(255, 255, 255, 190), 1.0));
        if (barH > 0.5) {
            p.drawRect(barRect);
        }

        // Verified #57/#59 label Y-order: sensor name ABOVE (y - 25), value% BELOW (y - 12), Qt::white 10pt Bold
        const double topY = std::max(plotRect.top() + 30.0, barRect.top());
        const QString nameStr = QString::fromLatin1(names[i]);
        const QString valStr = valid_[i] ? (QString::number(displayValues_[i]) + QStringLiteral("%"))
                                         : QStringLiteral("--");
        p.setPen(Qt::white);
        p.drawText(QRectF(cx - slotW * 0.5, topY - 30.0, slotW, 15.0), Qt::AlignHCenter | Qt::AlignBottom, nameStr);
        p.drawText(QRectF(cx - slotW * 0.5, topY - 15.0, slotW, 15.0), Qt::AlignHCenter | Qt::AlignBottom, valStr);

        // X-axis category label below plot area
        p.drawText(QRectF(cx - slotW * 0.5, plotRect.bottom() + 6.0, slotW, 22.0),
                   Qt::AlignHCenter | Qt::AlignTop, nameStr);
    }

    // Verified #57/#59 drawForeground: solid 1px Qt::white lines, bold white left-aligned text at (left+5, y-2)
    QFont refFont = p.font();
    refFont.setPointSize(9);
    refFont.setWeight(QFont::Bold);
    p.setFont(refFont);
    p.setPen(QPen(Qt::white, 1.0, Qt::SolidLine));
    for (const auto &ref : octool::core::r8NvlPressureRefLines()) {
        const double y = plotRect.bottom() - (static_cast<double>(ref.percent) / 100.0) * plotRect.height();
        p.drawLine(QPointF(plotRect.left(), y), QPointF(plotRect.right(), y));
        p.drawText(QPointF(plotRect.left() + 5.0, y - 2.0), QString::fromLatin1(ref.label));
    }

    // Compact polar/compass rosette on the right showing NW/NE/SW/SE inner & outer symmetry
    const double compassSize = std::min(100.0, std::max(64.0, fullRect.width() - plotRect.right() - 24.0));
    const QPointF center(plotRect.right() + 12.0 + compassSize * 0.5, plotRect.top() + compassSize * 0.65);
    const double outerR = compassSize * 0.48;
    const double innerR = outerR * 0.52;
    p.setPen(QPen(Qt::white, 1.0));
    p.setBrush(QColor(0, 0, 0, 75));
    p.drawEllipse(center, outerR, outerR);
    p.drawEllipse(center, innerR, innerR);

    // Quadrant angles: NW (top-left), NE (top-right), SW (bottom-left), SE (bottom-right)
    static const double kQuadX[4] = {-1.0,  1.0, -1.0,  1.0};
    static const double kQuadY[4] = {-1.0, -1.0,  1.0,  1.0};
    for (int q = 0; q < 4; ++q) {
        const double innerDist = innerR * 0.55;
        const double outerDist = (innerR + outerR) * 0.52;
        const QPointF pInner(center.x() + kQuadX[q] * innerDist * 0.707,
                             center.y() + kQuadY[q] * innerDist * 0.707);
        const QPointF pOuter(center.x() + kQuadX[q] * outerDist * 0.707,
                             center.y() + kQuadY[q] * outerDist * 0.707);
        p.setBrush(valid_[static_cast<std::size_t>(q)] ? warmthColor(barValues_[static_cast<std::size_t>(q)]) : QColor(90, 90, 90));
        p.drawEllipse(pInner, 6.0, 6.0);
        p.setBrush(valid_[static_cast<std::size_t>(q + 4)] ? warmthColor(barValues_[static_cast<std::size_t>(q + 4)]) : QColor(90, 90, 90));
        p.drawEllipse(pOuter, 6.0, 6.0);
    }
    p.setPen(Qt::white);
    p.drawText(QRectF(center.x() - outerR, center.y() + outerR + 6.0, outerR * 2.0, 18.0),
               Qt::AlignCenter, QStringLiteral("Compass"));

    if (stale_) {
        const QRectF banner(plotRect.left() + 20.0, plotRect.center().y() - 22.0,
                            plotRect.width() - 40.0, 44.0);
        p.fillRect(banner, QColor(140, 20, 20, 215));
        p.setPen(QPen(Qt::white, 1.5));
        p.drawRect(banner);
        const QString msg = staleReason_.isEmpty()
            ? QStringLiteral("EC Timeout / Stale - Readings Cleared")
            : staleReason_;
        p.drawText(banner, Qt::AlignCenter, msg);
    }
}

R8NvlPressureChartWidget::R8NvlPressureChartWidget(std::shared_ptr<octool::core::R8EcTransport> ec,
                                                   int pollIntervalMs,
                                                   int staleTimeoutMs,
                                                   bool autoStart,
                                                   QWidget *parent)
    : QWidget(parent),
      ec_(std::move(ec)),
      engine_(static_cast<std::uint64_t>(staleTimeoutMs > 0 ? staleTimeoutMs : 1000) * 1000ULL),
      staleTimeoutMs_(staleTimeoutMs > 0 ? staleTimeoutMs : 1000) {
    setObjectName(QStringLiteral("NVLPressureChartWidget"));
    setWindowTitle(QStringLiteral("Mount Compass"));
    resize(1000, 600);
    setMinimumSize(600, 400);

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(8, 8, 8, 8);
    root->setSpacing(6);

    chartView_ = new R8NvlPressureChartView(this);
    root->addWidget(chartView_, 1);

    // Bottom 8-column readout strip (NO LED Mode QComboBox!)
    auto *bottomRow = new QHBoxLayout();
    const auto &names = octool::core::r8NvlPressureSensorNames();
    for (std::size_t i = 0; i < 8; ++i) {
        auto *col = new QVBoxLayout();
        auto *nameLbl = new QLabel(QString::fromLatin1(names[i]), this);
        nameLbl->setObjectName(QStringLiteral("sensorName_%1").arg(i));
        col->addWidget(nameLbl, 0, Qt::AlignHCenter);

        auto *valLbl = new QLabel(QStringLiteral("0"), this);
        valLbl->setObjectName(QStringLiteral("sensorValue_%1").arg(i));
        col->addWidget(valLbl, 0, Qt::AlignHCenter);
        valueLabels_[i] = valLbl;
        bottomRow->addLayout(col);
    }
    root->addLayout(bottomRow);

    statusLabel_ = new QLabel(QStringLiteral("Monitoring"), this);
    statusLabel_->setObjectName(QStringLiteral("pressureStatus"));
    root->addWidget(statusLabel_);

    staleTimer_ = new QTimer(this);
    staleTimer_->setSingleShot(true);
    connect(staleTimer_, &QTimer::timeout, this, &R8NvlPressureChartWidget::onStaleTimeout);

    worker_ = new R8NvlPressureWorker(ec_, pollIntervalMs, this);
    connect(worker_, &R8NvlPressureWorker::done,
            this, &R8NvlPressureChartWidget::pm0_monitor, Qt::QueuedConnection);
    connect(worker_, &R8NvlPressureWorker::readFailed,
            this, &R8NvlPressureChartWidget::onReadFailed, Qt::QueuedConnection);

    if (autoStart) {
        startMonitoring();
    }
}

R8NvlPressureChartWidget::~R8NvlPressureChartWidget() {
    stopMonitoring();
}

QColor R8NvlPressureChartWidget::warmthColor(int value) {
    return R8NvlPressureChartView::warmthColor(value);
}

void R8NvlPressureChartWidget::setStaleTimeoutMs(int ms) {
    staleTimeoutMs_ = (ms > 0) ? ms : 1000;
    engine_.setStaleTimeoutUs(static_cast<std::uint64_t>(staleTimeoutMs_) * 1000ULL);
    if (staleTimer_ && staleTimer_->isActive()) {
        staleTimer_->start(staleTimeoutMs_);
    }
}

void R8NvlPressureChartWidget::startMonitoring() {
    if (!worker_) return;
    if (staleTimer_) staleTimer_->start(staleTimeoutMs_);
    worker_->startPolling();
}

void R8NvlPressureChartWidget::stopMonitoring() {
    if (staleTimer_) staleTimer_->stop();
    if (worker_) {
        worker_->stopAndWait(1500);
    }
}

bool R8NvlPressureChartWidget::isMonitoring() const {
    return worker_ && worker_->isRunning();
}

QLabel *R8NvlPressureChartWidget::valueLabel(int index) const {
    if (index < 0 || index >= 8) return nullptr;
    return valueLabels_[static_cast<std::size_t>(index)];
}

QString R8NvlPressureChartWidget::statusText() const {
    return statusLabel_ ? statusLabel_->text() : QString();
}

void R8NvlPressureChartWidget::pm0_monitor(int index, int percent) {
    if (index < 0 || index >= 8) return;
    if (!engine_.onSample(index, percent, 0)) return;

    // Batch flush on index == 7: update chart view + all 8 bottom labels + reset watchdog
    const auto &fr = engine_.frame();
    chartView_->setFrame(fr);
    for (int i = 0; i < 8; ++i) {
        valueLabels_[static_cast<std::size_t>(i)]->setText(
            QString::number(fr.displayValues[static_cast<std::size_t>(i)]));
    }
    statusLabel_->setText(QStringLiteral("Active (sweep #%1)").arg(fr.flushCount));
    if (staleTimer_) {
        staleTimer_->start(staleTimeoutMs_);
    }
}

void R8NvlPressureChartWidget::set_value(int index, int val) {
    if (index < 0 || index >= 8) return;
    chartView_->updateValue(index, val);
    valueLabels_[static_cast<std::size_t>(index)]->setText(QString::number(val));
}

void R8NvlPressureChartWidget::clearStaleUi(int errorCode, const QString &reason) {
    engine_.clearStaleValues(errorCode);
    chartView_->clearStale(errorCode, reason);
    for (auto *lbl : valueLabels_) {
        if (lbl) lbl->setText(QStringLiteral("--"));
    }
    if (statusLabel_) statusLabel_->setText(reason);
}

void R8NvlPressureChartWidget::onReadFailed(int errorCode) {
    clearStaleUi(errorCode, QStringLiteral("EC read error (%1) - stale readings cleared").arg(errorCode));
}

void R8NvlPressureChartWidget::onStaleTimeout() {
    clearStaleUi(-ETIMEDOUT, QStringLiteral("EC timeout - stale readings cleared"));
}

void R8NvlPressureChartWidget::closeEvent(QCloseEvent *event) {
    stopMonitoring();
    QWidget::closeEvent(event);
}

} } // namespace octool::gui
