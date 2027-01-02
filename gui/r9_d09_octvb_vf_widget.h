// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "r9_common_ui.h"
#include "core/board_panel.h"
#include "core/r84_s05_octvb_vf.h"

#include <QString>
#include <QWidget>

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

class QCheckBox;
class QCloseEvent;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QSpinBox;
class QTabWidget;
class QTableWidget;
class QTimer;

namespace octool { namespace gui {

// ============================================================================
// Domain D09 (r84_s05_octvb_vf): Intel OCTVB (1-5), V/F Points (Client/ARL/NVL),
// Target DieSense Proposal, V/F Curve Sweep, Live V/F Trace & OC Gate Workbench.
// 1:1 GUI parity with CLI command `r9-octvb-vf` (all 9 subcommands):
//   octvb-read, octvb-write, octvb-boost, vf-read, vf-write,
//   diesense-propose, vf-curve, vf-trace, oc-gate.
// ============================================================================
class R9D09OctvbVfPanel : public QWidget {
    Q_OBJECT
public:
    explicit R9D09OctvbVfPanel(const R9PanelLiveContext &ctx = R9PanelLiveContext(),
                               QWidget *parent = nullptr);
    ~R9D09OctvbVfPanel() override;

    // Context & safety/test hooks
    void setLiveContext(const R9PanelLiveContext &ctx);
    void setConfirmHook(R9ConfirmHook hook);
    void setSuppressDialogs(bool suppress);
    void setDefaultConfirmWhenSuppressed(bool allow);

    // Current workbench selection helpers
    core::S05IntelGen currentGen() const;
    core::S05ExecutionMode currentMode() const;
    unsigned currentCpu() const;
    int currentComputeUnit() const;

    // Status & state inspection
    QString statusText() const;
    bool hasError() const { return lastError_; }
    int lastErrorCode() const { return lastErrorCode_; }
    bool isLiveTraceActive() const;

    R9SimpleCurveWidget *vfCurvePlot() const { return vfCurvePlot_; }
    QTabWidget *subTabs() const { return subTabs_; }
    QTableWidget *octvbTable() const { return octvbTable_; }
    QTableWidget *vfTable() const { return vfTable_; }
    QTableWidget *dieSenseTable() const { return dieSenseTable_; }
    QTableWidget *curveTable() const { return curveTable_; }
    QTableWidget *traceTable() const { return traceTable_; }
    QTableWidget *ocGateTable() const { return ocGateTable_; }
    QTableWidget *captureTable() const { return captureTable_; }

    const std::vector<core::OctvbEntry> &octvbEntries() const { return octvbEntries_; }
    const core::OctvbBoostPlan &lastBoostPlan() const { return lastBoostPlan_; }
    const std::vector<core::VfPointEntry> &vfPoints() const { return vfPoints_; }
    const std::vector<core::DieSenseProposalRow> &dieSenseProposal() const { return dieSenseProposal_; }
    const core::VfCurveSweepResult &lastSweepResult() const { return lastSweepResult_; }
    const std::vector<core::VfCurveSample> &traceSamples() const { return traceSamples_; }
    const core::OcGateStatus &lastOcGate() const { return lastOcGate_; }
    const core::BoardPanelResult &lastCaptureResult() const { return lastCaptureResult_; }

    // Programmatic offline capture load & workbench export
    bool loadCaptureJson(const QString &jsonText);
    bool loadCaptureFile(const QString &filePath = QString());
    QString exportWorkbenchJson() const;
    bool exportSnapshotToFile(const QString &filePath = QString());
    bool exportActiveTableCsvToFile(const QString &filePath = QString());
    bool exportCurveCsvToFile(const QString &filePath = QString());

public slots:
    // 1. OCTVB (octvb-read, octvb-write, octvb-boost)
    bool readOctvb();
    bool writeOctvb();
    bool readBclkFromOcmb();
    bool previewOctvbBoost();
    bool applyOctvbBoost();

    // 2. V/F Points (vf-read, vf-write)
    bool readVfPoints();
    bool writeVfPoint();
    bool readVfTelemetry();

    // 3. Target DieSense (diesense-propose)
    bool readAcDcLoadline();
    bool computeDieSenseProposal();

    // 4. V/F Curve & Live Trace (vf-curve, vf-trace)
    bool runVfCurveSweep();
    void cancelVfCurveSweep();
    bool pollVfTraceOnce();
    void startLiveTrace();
    void stopLiveTrace();
    void clearTrace();

    // 5. OC Gate & Launch/Telemetry Diagnostics (oc-gate)
    bool readOcGate();

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onGenOrModeChanged();
    void onTraceConfigChanged();
    void onAddOctvbRow();
    void onRemoveOctvbRow();
    void onVfRowSelected();
    void onUpdateVfCodecPreview();
    void onDieSenseLlcChanged(int llcLevel);
    void onToggleLiveTrace();
    void onTraceTimerTick();
    void onLoadCaptureClicked();
    void onExportJsonClicked();
    void onExportCsvClicked();
    void onExportCurveCsvClicked();

private:
    void buildUi();
    QWidget *buildOctvbTab();
    QWidget *buildVfPointsTab();
    QWidget *buildDieSenseTab();
    QWidget *buildCurveTraceTab();
    QWidget *buildOcGateTab();

    void setStatus(const QString &text, bool isError, int errorCode = 0);
    bool requireLiveBus(const QString &operationName, bool checkIntelHost = true);
    bool parseCoreIds(std::vector<std::uint32_t> &out, QString &errorOut) const;
    bool parseIntCsv(const QString &text, int minVal, int maxVal,
                     std::vector<int> &out, QString &errorOut) const;
    bool parseDoubleCsv(const QString &text, double minVal, double maxVal,
                        std::vector<double> &out, QString &errorOut) const;
    bool parseOctvbTableRows(std::vector<core::OctvbEntry> &out, QString &errorOut) const;
    bool computeBoostPlanInternal(core::OctvbBoostPlan &planOut, QString &errorOut);
    core::VfCodecVariant activeVfCodecVariant() const;

    void populateOctvbTable(const std::vector<core::OctvbEntry> &entries);
    void populateVfTable(const std::vector<core::VfPointEntry> &points);
    void populateDieSenseUi(const std::vector<core::DieSenseProposalRow> &rows);
    void populateCurveTableAndPlot();
    void populateTraceTableAndPlot();
    void populateOcGateUi(const core::OcGateStatus &gate,
                          bool haveOctvbSupport,
                          bool octvbSupported,
                          std::uint32_t capid0B,
                          bool haveCapid);
    void populateCaptureTable(const core::BoardPanelResult &res);
    void updateCurvePlot();
    void hydrateFromBoardCapture(const core::BoardPanelResult &res,
                                 const QJsonObject &inputsObj);
    bool loadWorkbenchSnapshotObject(const QJsonObject &root);
    QTableWidget *activeExportTable() const;

    R9PanelLiveContext ctx_;
    R9ConfirmHook confirmHook_;
    bool suppressDialogs_;
    bool defaultConfirmWhenSuppressed_;
    bool lastError_;
    int lastErrorCode_;

    // Backing domain state
    std::vector<core::OctvbEntry> octvbEntries_;
    core::OctvbBoostPlan lastBoostPlan_;
    std::vector<core::VfPointEntry> vfPoints_;
    std::vector<core::DieSenseProposalRow> dieSenseProposal_;
    core::VfCurveSweepResult lastSweepResult_;
    std::vector<core::VfCurveSample> traceSamples_;
    core::OcGateStatus lastOcGate_;
    core::BoardPanelResult lastCaptureResult_;
    std::atomic<bool> sweepCancelled_;
    std::unique_ptr<core::S05VfTraceSession> traceSession_;
    core::S05IntelGen traceSessionGen_;
    core::S05ExecutionMode traceSessionMode_;
    unsigned traceSessionCpu_;
    double traceSessionBclk_;
    QTimer *traceTimer_;

    // Top bar & shared status
    QComboBox *genCombo_;
    QComboBox *modeCombo_;
    QSpinBox *cpuSpin_;
    QComboBox *cuCombo_;
    QLineEdit *coreIdsEdit_;
    QPushButton *loadCaptureBtn_;
    QPushButton *exportJsonBtn_;
    QPushButton *exportCsvBtn_;
    QLabel *statusBanner_;
    QTabWidget *subTabs_;

    // Tab 1: OCTVB & Boost
    QSpinBox *octvbSelectorSpin_;
    QPushButton *octvbReadBtn_;
    QPushButton *octvbAddRowBtn_;
    QPushButton *octvbRemoveRowBtn_;
    QPushButton *octvbWriteBtn_;
    QLabel *octvbAuditLabel_;
    QTableWidget *octvbTable_;

    QComboBox *boostKindCombo_;
    QDoubleSpinBox *boostBclkSpin_;
    QPushButton *readBclkBtn_;
    QDoubleSpinBox *boostTargetMhzSpin_;
    QCheckBox *boostRplCheck_;
    QLineEdit *boostTrlEdit_;
    QLineEdit *boostPerCoreEdit_;
    QLineEdit *boostGranularEdit_;
    QPushButton *boostPreviewBtn_;
    QPushButton *boostApplyBtn_;
    QLabel *boostSummaryLabel_;

    // Tab 2: V/F Points
    QComboBox *vfDomainCombo_;
    QCheckBox *vfPerCoreCheck_;
    QSpinBox *vfCoreOrTileSpin_;
    QSpinBox *vfRowSpin_;
    QSpinBox *vfOffsetSpin_;
    QPushButton *vfReadBtn_;
    QPushButton *vfWriteBtn_;
    QPushButton *vfTelemetryBtn_;
    QLabel *vfCodecPreviewLabel_;
    QLabel *vfTelemetryLabel_;
    QTableWidget *vfTable_;

    // Tab 3: DieSense Propose
    QSpinBox *dieSenseLlcSpin_;
    QLabel *dieSenseVrmLlLabel_;
    QDoubleSpinBox *dieSenseAcLlSpin_;
    QDoubleSpinBox *dieSenseDcLlSpin_;
    QPushButton *readAcDcLlBtn_;
    QSpinBox *dieSenseRowSpin_;
    QSpinBox *dieSenseTargetMvSpin_;
    QPushButton *dieSenseComputeBtn_;
    QTableWidget *dieSenseTable_;
    QPlainTextEdit *dieSenseText_;

    // Tab 4: V/F Curve & Live Trace
    R9SimpleCurveWidget *vfCurvePlot_;
    QLineEdit *curveRatiosEdit_;
    QDoubleSpinBox *curveBclkSpin_;
    QCheckBox *curvePerCoreCheck_;
    QLineEdit *curveCoresEdit_;
    QCheckBox *curveRingCheck_;
    QCheckBox *curveAtomCheck_;
    QPushButton *curveRunBtn_;
    QPushButton *curveCancelBtn_;
    QPushButton *curveExportCsvBtn_;
    QLabel *curveMetaLabel_;
    QTableWidget *curveTable_;

    QSpinBox *traceIntervalSpin_;
    QPushButton *tracePollOnceBtn_;
    QPushButton *traceToggleBtn_;
    QPushButton *traceClearBtn_;
    QTableWidget *traceTable_;

    // Tab 5: OC Gate & Offline Capture Inspector
    QCheckBox *readCapidPciCheck_;
    QLineEdit *capidEdit_;
    QPushButton *ocGateReadBtn_;
    QLabel *ocGateStatusLabel_;
    QLabel *ocLockLabel_;
    QLabel *ocEnableLabel_;
    QLabel *ocOptInLabel_;
    QLabel *octvbSupportLabel_;
    QTableWidget *ocGateTable_;
    QTableWidget *captureTable_;
};

} } // namespace octool::gui
