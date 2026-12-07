// SPDX-License-Identifier: GPL-2.0-only
#include <QApplication>
#include <QClipboard>
#include <QDialogButtonBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMainWindow>
#include <QPushButton>
#include <QStyleFactory>
#include <QStylePlugin>
#include <QTableWidget>
#include <QTabWidget>
#include <QTest>
#include <QTimer>
#include <iostream>

namespace {
void log(const QString &s) { std::cout << s.toStdString() << std::endl; }
bool choose(QPushButton *button, const QString &file, const QString &run) {
    if (!button || !button->isVisible() || !button->isEnabled()) {
        log("DRIVER button unavailable " + file);
        return false;
    }
    QElapsedTimer elapsed;
    elapsed.start();
    QTimer poll;
    bool typed = false, pressed = false, timedOut = false;
    QString title;
    QObject::connect(&poll,&QTimer::timeout,[&] {
        QFileDialog *dialog = qobject_cast<QFileDialog *>(QApplication::activeModalWidget());
        if (!dialog)
            for (auto *w : QApplication::topLevelWidgets())
                if (w->isVisible() && qobject_cast<QFileDialog *>(w)) { dialog = qobject_cast<QFileDialog *>(w); break; }
        if (!dialog) return;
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
        if (typed && !pressed && open && open->isEnabled() && targetSelected) {
            pressed = true;
            log("OPEN-ENABLED " + run + " | " + title + " | " + selectedFiles.front());
            QTest::mouseClick(open,Qt::LeftButton);
            return;
        }
        if (elapsed.elapsed() > 5000) {
            timedOut = true;
            log("DRIVER-TIMEOUT " + run + " | " + title + " | " + file + " | editor=" +
                (edit ? edit->text() : QString("missing")) + " | open=" + QString::number(open && open->isEnabled()) +
                " | selected=" + selected.join(",") + " | pressed=" + QString::number(pressed));
            dialog->reject();
        }
    });
    poll.start(40);
    QTest::mouseClick(button,Qt::LeftButton);
    poll.stop();
    QApplication::processEvents();
    return typed && pressed && !timedOut;
}

int runChecks() {
    const QString run = qEnvironmentVariable("SIX_DIALOG_RUN");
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
    const QString names[]={"w790-rails-refresh.json","board-w890-vrm-ec-refresh.json","board-wrx90e-clocks-refresh.json","board-trx50-loadline-apply.json"};
    const QString values[]={"790","50%","100","Accepted by simulation"};
    for (int i=0; i<4; ++i) {
        if (!choose(open,dir+names[i],run)) return 30+i;
        if (!fields || fields->rowCount()<1 || !fields->item(0,3) || fields->item(0,3)->text()!=values[i]) {
            log("PRODUCT-OUTPUT-MISMATCH " + run + " | " + names[i]); return 40+i;
        }
        log("LOADED " + run + " | " + names[i] + " | " + values[i]);
    }
    tabs->setCurrentIndex(5);
    auto *intelTabs=qobject_cast<QTabWidget *>(tabs->currentWidget());
    if (!intelTabs) return 44;
    intelTabs->setCurrentIndex(5);
    QWidget *memory=intelTabs->currentWidget();
    QApplication::processEvents(); open=nullptr;
    for (auto *b:memory->findChildren<QPushButton *>()) if (b->text().startsWith("Open snapshot")) open=b;
    if (!choose(open,dir+"z790-adl-timings-simulated.json",run)) return 34;
    auto *timings=memory->findChild<QTableWidget *>("imcTable");
    if (!timings || timings->rowCount()!=2 || timings->item(0,1)->text()!="3" || timings->item(1,1)->text()!="18") {
        log("PRODUCT-OUTPUT-MISMATCH " + run + " | Z790"); return 45;
    }
    log("LOADED " + run + " | z790-adl-timings-simulated.json | 3/18");
    tabs->setCurrentIndex(6);
    auto *amdTabs=qobject_cast<QTabWidget *>(tabs->currentWidget());
    if (!amdTabs) return 46;
    amdTabs->setCurrentIndex(0);
    QWidget *amd=amdTabs->currentWidget();
    QApplication::processEvents();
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
