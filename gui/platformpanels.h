// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "access.h"
#include "core/intel_controls.h"
#include "core/amd_curve.h"
#include "core/amd_pbo.h"
#include "core/amd_granite_core_status.h"
#include <QWidget>
#include <array>
#include <map>
#include <string>
#include <vector>
class QCheckBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QTableWidget;
class QTabWidget;
class QComboBox;
class QSpinBox;
namespace octool { namespace core { struct BoardPanelResult; } }

class IntelControlsPanel : public QWidget {
public:
    IntelControlsPanel(std::shared_ptr<HardwareAccess> access, QWidget *parent = nullptr, unsigned cpu = 0);
    ~IntelControlsPanel() override;
private:
    void refresh();
    void apply();
    void present(const octool::core::IntelSnapshot &snapshot);
    void invalidate();
    std::shared_ptr<HardwareAccess> access_;
    std::shared_ptr<std::atomic<bool>> cancelled_;
    octool::core::IntelSnapshot snapshot_;
    unsigned revision_ = 0;
    QLineEdit *cpu_, *value_;
    QComboBox *field_;
    QTableWidget *table_;
    QLabel *status_;
};
class AmdTuningPanel : public QWidget {
public:
    AmdTuningPanel(std::shared_ptr<HardwareAccess> access, QWidget *parent = nullptr, unsigned cpu = 0);
    ~AmdTuningPanel() override;
    bool loadTopologyRecord(const QString &path, const QString &descriptorPath = QString());
    bool loadCoreStatusRecord(const QString &path, const QString &pmPath = QString());
    bool loadShaperConfiguration(const QString &path, const QString &mp5Path = QString(),
                                 const QString &hostPath = QString());
private:
    enum class SmuAction { Probe, Read, Send };
    void submit(SmuAction action);
    void readTopology();
    void readTopologyCatalog();
    void compareTopologyRecord();
    void readCurve();
    void applyCurve();
    void applyAllCoreCurve();
    void invalidateCurve();
    void readCurveShaper();
    void applyCurveShaper();
    void readPboScalar();
    void applyPboScalar();
    void readPboCapabilities();
    void readPboFmax();
    void readPboQuery();
    void readPowerAdjustment();
    void applyPowerAdjustment();
    void applyPboFmax();
    void applyPboLimit();
    void applyOcMode();
    void applyOcFrequency();
    std::shared_ptr<HardwareAccess> access_;
    std::shared_ptr<std::atomic<bool>> cancelled_;
    QLineEdit *cpu_, *bus_, *device_, *function_, *args_[6];
    QLineEdit *curveCcd_, *curveCore_, *curveMargin_, *allCurveMargin_;
    QLineEdit *pboScalar_, *pboFmax_, *pboLimitValue_;
    QComboBox *pboLimit_;
    QComboBox *pboQuery_;
    QLineEdit *pboQueryIndex_;
    QLineEdit *powerAdjustment_;
    octool::core::AmdPowerAdjustment powerSnapshot_;
    octool::core::AmdPboFmax fmaxSnapshot_;
    octool::core::AmdCurveShaper shaperSnapshot_;
    octool::core::SmuTarget shaperTarget_;
    QComboBox *shaperTier_;
    QLineEdit *shaperCounts_[3];
    QComboBox *shaperFormat_;
    QString shaperSummary_;
    QComboBox *ocMode_, *ocFrequencyScope_;
    QLineEdit *ocCcd_, *ocCore_, *ocMHz_;
    octool::core::AmdPboScalar pboSnapshot_;
    octool::core::AmdPboCapabilities pboCaps_;
    octool::core::SmuTarget pboTarget_;
    octool::core::AmdCurveSnapshot curveSnapshot_;
    octool::core::SmuTarget curveTarget_;
    QLineEdit *topologyInstance_;
    std::vector<std::uint8_t> topologyRecord_;
    std::uint32_t topologyRecordInstance_ = 0;
    QComboBox *coreStatusPmVersion_, *coreStatusPmRowType_;
    QComboBox *coreStatusInput_;
    QSpinBox *coreStatusPmRow_;
    octool::core::AmdGraniteCoreStatus coreStatusRecord_;
    std::vector<std::uint8_t> coreStatusPmBytes_;
    int coreStatusRecordOffset_ = -1;
    bool showCoreStatusRecord();
    QString coreStatusSummary_;
    QString coreStatusLookupSummary_;
    unsigned curveRevision_ = 0;
    QPushButton *shaperApply_ = nullptr, *allCurveApply_ = nullptr, *pboFmaxApply_ = nullptr;
    QPushButton *pboLimitApply_ = nullptr, *ocModeApply_ = nullptr, *pboScalarApply_ = nullptr;
    QComboBox *profile_, *command_;
    QLabel *status_;
    QTableWidget *table_;
};
class MemoryBoardPanel : public QWidget {
public:
    explicit MemoryBoardPanel(QWidget *parent = nullptr);
    bool loadSpdFile(const QString &path);
    bool loadBoardPanelCapture(const QString &path);
private:
    void refresh();
    void showSpd(const QString &path, const QByteArray &bytes, const QString &error = QString());
    void clearBoardEditors();
    void updateBoardCoreEdit();
    void showBoardPanelResult(const octool::core::BoardPanelResult &result);
    QTableWidget *table_;
    QLabel *status_;
    QTabWidget *pages_;
    QTableWidget *boardFields_;
    QPlainTextEdit *boardBankGrid_;
    QLabel *boardStatus_;
    QWidget *boardLoadlineEditor_;
    static constexpr std::size_t BoardTextEditorCount = 16;
    std::array<QLineEdit *, BoardTextEditorCount> boardInputs_;
    std::array<QLabel *, BoardTextEditorCount> boardInputLabels_;
    std::string boardW790Action_;
    std::vector<std::string> boardPanelControls_;
    QWidget *boardMcSelectors_;
    QCheckBox *boardPanelEnableCheck_;
    std::array<QComboBox *, 4> boardMcCombos_;
    std::array<QLabel *, 4> boardChoiceLabels_;
    std::vector<std::string> boardChoiceControls_;
    std::map<std::string, std::string> boardOriginalValues_;
    QWidget *boardFirstEditor_;
    QCheckBox *boardFirstEnable_, *boardReadTmcGrid_;
    std::map<std::string, QLineEdit *> boardFirstFields_;
    std::string boardCapture_;
};
