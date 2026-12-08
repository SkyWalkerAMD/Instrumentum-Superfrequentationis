// SPDX-License-Identifier: GPL-2.0-only
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMainWindow>
#include <QPointer>
#include <QPushButton>
#include <QSpinBox>
#include <QStyleFactory>
#include <QStylePlugin>
#include <QTableWidget>
#include <QTabWidget>
#include <QTest>
#include <QTimer>
#include <iostream>

namespace {
void log(const QString &s) { std::cout << s.toStdString() << std::endl; }
bool chooseFiles(QPushButton *button, const QStringList &files, const QString &run) {
    if (!button || !button->isVisible() || !button->isEnabled()) {
        log("DRIVER button unavailable " + files.join(", "));
        return false;
    }
    QElapsedTimer elapsed;
    elapsed.start();
    QTimer poll;
    bool typed = false, timedOut = false;
    int accepted = 0;
    QPointer<QFileDialog> previous;
    QString title;
    QObject::connect(&poll,&QTimer::timeout,[&] {
        QFileDialog *dialog = qobject_cast<QFileDialog *>(QApplication::activeModalWidget());
        if (!dialog)
            for (auto *w : QApplication::topLevelWidgets())
                if (w->isVisible() && qobject_cast<QFileDialog *>(w)) { dialog = qobject_cast<QFileDialog *>(w); break; }
        if (!dialog || dialog == previous || accepted >= files.size()) return;
        const QString file = files.at(accepted);
        title = dialog->windowTitle();
        auto *edit = dialog->findChild<QLineEdit *>("fileNameEdit");
        auto *box = dialog->findChild<QDialogButtonBox *>();
        auto *open = box ? box->button(QDialogButtonBox::Open) : nullptr;
        if (!typed && edit && !edit->isHidden() && edit->isEnabled()) {
            typed = true;
            QTest::mouseClick(edit,Qt::LeftButton);
            QTest::keyClick(edit, Qt::Key_A, Qt::ControlModifier);
            QApplication::clipboard()->setText(file);
            QTest::keyClick(edit, Qt::Key_V, Qt::ControlModifier);
            log("TYPED " + run + " | " + title + " | " + file + " | editor=" + edit->text());
            return;
        }
        const QStringList selected = dialog->selectedFiles();
        QStringList selectedFiles;
        for (const auto &candidate : selected) {
            const QFileInfo info(candidate);
            if (info.isFile()) selectedFiles << info.canonicalFilePath();
        }
        const bool targetSelected = selectedFiles == QStringList{QFileInfo(file).canonicalFilePath()};
        if (typed && open && open->isEnabled() && targetSelected) {
            previous = dialog;
            ++accepted;
            typed = false;
            elapsed.restart();
            log("OPEN-ENABLED " + run + " | " + title + " | " + selectedFiles.front());
            QTest::mouseClick(open,Qt::LeftButton);
            return;
        }
        if (elapsed.elapsed() > 5000) {
            timedOut = true;
            log("DRIVER-TIMEOUT " + run + " | " + title + " | " + file + " | editor=" +
                (edit ? edit->text() : QString("missing")) + " | open=" + QString::number(open && open->isEnabled()) +
                " | selected=" + selected.join(",") + " | accepted=" + QString::number(accepted));
            dialog->reject();
        }
    });
    poll.start(40);
    QTest::mouseClick(button,Qt::LeftButton);
    poll.stop();
    QApplication::processEvents();
    return accepted == files.size() && !timedOut;
}

bool choose(QPushButton *button, const QString &file, const QString &run) {
    return chooseFiles(button, {file}, run);
}

int runChecks() {
    const QString run = qEnvironmentVariable("SIX_DIALOG_RUN");
    const QString suite = qEnvironmentVariable("SIX_DIALOG_SET");
    const bool round2 = suite == "round2", round3 = suite == "round3";
    const QString dir = QDir(qEnvironmentVariable("SIX_FIXTURE_DIR", "/mnt/fixtures")).absolutePath() + "/";
    QMainWindow *window = nullptr;
    for (auto *w : QApplication::topLevelWidgets()) if ((window=qobject_cast<QMainWindow *>(w))) break;
    auto *tabs = window ? qobject_cast<QTabWidget *>(window->centralWidget()) : nullptr;
    if (!tabs || tabs->count()<9) { log("DRIVER main tabs unavailable"); return 21; }
    tabs->setCurrentIndex(7);
    QWidget *board = tabs->currentWidget();
    auto *boardPages = board->findChild<QTabWidget *>();
    if (!boardPages) return 22;
    boardPages->setCurrentIndex(1);
    QApplication::processEvents();
    auto *open = board->findChild<QPushButton *>("boardPanelOpen");
    auto *fields = board->findChild<QTableWidget *>("boardPanelFields");
    struct BoardCase { const char *file; int row; const char *value; };
    const BoardCase firstRound[] = {
        {"w790-rails-refresh.json",0,"790"}, {"board-w890-vrm-ec-refresh.json",0,"50%"},
        {"board-wrx90e-clocks-refresh.json",0,"100"}, {"board-trx50-loadline-apply.json",0,"Accepted by simulation"}
    };
    const BoardCase secondRound[] = {
        {"board-w790-loadline-refresh.json",1,"1"}, {"board-w890-vrm-dual-ec-refresh.json",13,"2.5"},
        {"board-wrx90e-first-apply.json",-3,"1535"}, {"board-trx50-first-apply-rejected.json",5,"Rejected by simulation"}
    };
    const BoardCase thirdRound[] = {
        {"board-w790-faon-ehv-loadline-apply.json",2,"8"}, {"board-w890-ehv-ec-refresh.json",6,"6.25"},
        {"board-wrx90e-tmc-state.json",-1,"true"}, {"board-trx50-first-apply-full-refresh.json",10,"200"}
    };
    const auto *cases = round3 ? thirdRound : (round2 ? secondRound : firstRound);
    for (int i=0; i<4; ++i) {
        const auto &test = cases[i];
        if (!choose(open,dir+test.file,run)) return 30+i;
        const int row = test.row >= 0 || !fields ? test.row : fields->rowCount() + test.row;
        if (!fields || row < 0 || row >= fields->rowCount() || !fields->item(row,3) || fields->item(row,3)->text()!=test.value) {
            log("PRODUCT-OUTPUT-MISMATCH " + run + " | " + test.file); return 40+i;
        }
        if (round2 && i==3) {
            auto *enabled = board->findChild<QCheckBox *>("boardFirstEnable");
            auto *apply = board->findChild<QPushButton *>("boardFirstApply");
            if (fields->rowCount()!=10 || !enabled || enabled->isChecked() || !apply || !apply->isEnabled() ||
                fields->item(6,3)->text()!="Applied!" || fields->item(9,3)->text()!="true") {
                log("PRODUCT-OUTPUT-MISMATCH " + run + " | TRX50 request or actual readback"); return 49;
            }
            QTest::mouseClick(apply,Qt::LeftButton);
            if (!enabled->isChecked() || fields->item(5,3)->text()!="Rejected by simulation") {
                log("PRODUCT-OUTPUT-MISMATCH " + run + " | TRX50 checkbox after rejected write"); return 49;
            }
            log("SIMULATED-APPLY " + run + " | request off / rejected / Applied! / checkbox on");
        }
        if (round3 && i==0) {
            auto *faon = board->findChild<QLineEdit *>("boardVcore0Edit");
            auto *ehv = board->findChild<QLineEdit *>("boardVcore1Edit");
            auto *apply = board->findChild<QPushButton *>("boardLoadlineApply");
            if (!faon || !ehv || !apply || !apply->isEnabled()) return 50;
            faon->setText("4"); ehv->clear();
            QTest::mouseClick(apply,Qt::LeftButton);
            if (fields->rowCount()!=6 || fields->item(4,3)->text()!="4" || fields->item(5,3)->text()!="6") return 50;
            log("SIMULATED-APPLY " + run + " | FAON 4 / Applied! / FAON 4 / EHV 6");
        }
        if (round3 && i==2) {
            auto *status = board->findChild<QLabel *>("boardPanelStatus");
            if (!status || !status->text().contains("6e = 0xA5") || !status->text().contains("6f = 0xD4"))
                return 51;
            log("TMC-GRID " + run + " | EC 6e=0xA5 / 6f=0xD4");
        }
        if (round3 && i==3 &&
            (fields->rowCount()!=26 || fields->item(10,4)->text()!="Hidden" || fields->item(25,3)->text()!="false"))
            return 52;
        log("LOADED " + run + " | " + test.file + " | " + test.value);
    }
    tabs->setCurrentIndex(5);
    auto *intelTabs=qobject_cast<QTabWidget *>(tabs->currentWidget());
    if (!intelTabs) return 44;
    intelTabs->setCurrentIndex(5);
    QWidget *memory=intelTabs->currentWidget();
    QApplication::processEvents(); open=nullptr;
    for (auto *b:memory->findChildren<QPushButton *>()) if (b->text().startsWith("Open snapshot")) open=b;
    const QString z790 = round3 ? "z790-kmod-tppd-simulated.json" :
        (round2 ? "z790-tppd-sources-simulated.json" : "z790-adl-timings-simulated.json");
    if (!choose(open,dir+z790,run)) return 34;
    auto *timings=memory->findChild<QTableWidget *>("imcTable");
    const int first = round2 || round3 ? 2 : 0;
    const QString expected0 = first ? "7" : "3", expected1 = first ? "11" : "18";
    if (!timings || timings->rowCount()!=first+2 || timings->item(first,1)->text()!=expected0 || timings->item(first+1,1)->text()!=expected1) {
        log("PRODUCT-OUTPUT-MISMATCH " + run + " | Z790"); return 45;
    }
    if (round3 && !timings->item(3,5)->text().contains("request error",Qt::CaseInsensitive)) return 53;
    log("LOADED " + run + " | " + z790 + " | " + expected0 + "/" + expected1);
    tabs->setCurrentIndex(6);
    auto *amdTabs=qobject_cast<QTabWidget *>(tabs->currentWidget());
    if (!amdTabs) return 46;
    amdTabs->setCurrentIndex(0);
    QWidget *amd=amdTabs->currentWidget();
    QApplication::processEvents();
    if (round3) {
        auto *type = amd->findChild<QComboBox *>("smuCoreStatusInput");
        auto *version = amd->findChild<QComboBox *>("smuCoreStatusPmVersion");
        auto *row = amd->findChild<QSpinBox *>("smuCoreStatusPmRow");
        auto *rows = amd->findChild<QTableWidget *>("smuTable");
        if (!type || !version || !row || !rows || type->findData(true)<0 || version->findData(0x620105u)<0) return 54;
        type->setCurrentIndex(type->findData(true));
        version->setCurrentIndex(version->findData(0x620105u));
        if (!chooseFiles(amd->findChild<QPushButton *>("smuCoreStatusPmFile"),
                         {dir+"granite-hob-pm-target1.hoblist",dir+"granite-hob-pm-target1.pm"},run)) return 35;
        row->setValue(2);
        if (rows->rowCount()!=16 || rows->columnCount()!=12 || rows->item(15,9)->text().toLower()!="0x00000510" ||
            rows->item(15,10)->text().toLower()!="0x425b8000" || rows->item(15,11)->text()!=" 1 ") return 55;
        log("LOADED " + run + " | granite-hob-pm-target1.hoblist + granite-hob-pm-target1.pm | row 2 / target 1 / core 7 / 0x510 = 0x425b8000");
        return 0;
    }
    if (round2) {
        auto *format = amd->findChild<QComboBox *>("pboShaperFileFormat");
        if (!format || format->findData(true)<0) return 48;
        format->setCurrentIndex(format->findData(true));
        if (!chooseFiles(amd->findChild<QPushButton *>("pboShaperHostCompare"),
                         {dir+"x870e-smu-local.bin", dir+"x870e-host.bin"},run)) return 35;
        auto *summary = amd->findChild<QLabel *>("smuStatus");
        if (!summary || !summary->text().contains("15/15 baselines and 15/15 saved offsets match") ||
            !summary->text().contains("upload prefix matches") || !summary->text().contains("Same-boot origin is unverified")) {
            log("PRODUCT-OUTPUT-MISMATCH " + run + " | X870E host/SMU pair"); return 47;
        }
        log("LOADED " + run + " | x870e-smu-local.bin + x870e-host.bin | 15/15 baselines, 15/15 saved offsets, upload prefix matches");
        return 0;
    }
    if (!choose(amd->findChild<QPushButton *>("pboShaperPreview"),dir+"x870e-simulated-save-area.bin",run)) return 35;
    auto *status=amd->findChild<QLabel *>("smuStatus");
    if (!status || !status->text().contains("8000000100000100") || !status->text().contains("bit 8 set") ||
        !status->text().contains("ASUS ProArt X870E-CREATOR WIFI BIOS 2503")) {
        log("PRODUCT-OUTPUT-MISMATCH " + run + " | X870E"); return 47;
    }
    log("LOADED " + run + " | x870e-simulated-save-area.bin | 0x8000000100000100 / bit 8 set / BIOS 2503");
    return 0;
}
}

class Driver final : public QStylePlugin {
    Q_OBJECT
    Q_PLUGIN_METADATA(IID QStyleFactoryInterface_iid FILE "metadata.json")
public:
    QStyle *create(const QString &key) override {
        if (key.compare("SixQA",Qt::CaseInsensitive)!=0) return nullptr;
        QTimer::singleShot(300,qApp,[] { QCoreApplication::exit(runChecks()); });
        return QStyleFactory::create("Fusion");
    }
};
#include "driver.moc"
