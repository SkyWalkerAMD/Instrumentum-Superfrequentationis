// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "r9_common_ui.h"
#include "core/r84_s04b_xoc_pm_tools.h"
#include "core/r8_bus_vrm.h"
#include "core/r8_unported_panels.h"

#include <QString>
#include <QWidget>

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
// Domain D08 (r84_s04b_xoc_pm_tools) -- 1:1 GUI Parity Workbench for
// `r9-intel-xoc-pm`:
//   adl-xoc, arl-xoc, gnr-xoc, nvl-xoc, pm0, pm2, pm3,
//   perfbias, arc-oc, hgs, perf-metrics, hedt-tools
//
// Invariants:
// - ZERO hardware, file, device, or timer I/O in constructor.
// - ALL hardware writes gated through r9ConfirmHardwareWrite(...).
// - Live transport wired via ctx.transports (lowLevel, ecSmbus, igcl) plus
//   clean offline capture JSON decode and CSV/JSON table export.
// - Pure QtCore / QtGui / QtWidgets (Qt 5.12+ safe, QPainter-only plots).
// ============================================================================
class R9D08XocPmToolsPanel : public QWidget {
    Q_OBJECT

public:
    enum TabIndex {
        TabAdlXoc = 0,
        TabArlXoc = 1,
        TabGnrXoc = 2,
        TabNvlXoc = 3,
        TabPm0 = 4,
        TabPm2 = 5,
        TabPm3 = 6,
        TabPerfBias = 7,
        TabArcOc = 8,
        TabHgs = 9,
        TabPerfMetrics = 10,
        TabHedtTools = 11,
        TabCount = 12
    };

    explicit R9D08XocPmToolsPanel(const R9PanelLiveContext &ctx = R9PanelLiveContext(),
                                  QWidget *parent = nullptr);
    ~R9D08XocPmToolsPanel() override;

    // Context, safety gate & test-seam injection (zero hardware I/O)
    void setLiveContext(const R9PanelLiveContext &ctx);
    const R9PanelLiveContext &liveContext() const { return ctx_; }
    void setSuppressDialogs(bool suppress) { suppressDialogs_ = suppress; }
    void setDefaultConfirmWhenSuppressed(bool allow) { defaultConfirmWhenSuppressed_ = allow; }
    void setConfirmHook(R9ConfirmHook hook) { confirmHook_ = std::move(hook); }
    void setExecutionMode(core::r84_s04b::ExecutionMode mode);
    core::r84_s04b::ExecutionMode executionMode() const;

    void setCoreDescriptors(const std::vector<core::r84_s04b::CoreDescriptor> &cores);
    void clearCustomCoreDescriptors();
    std::vector<core::r84_s04b::CoreDescriptor> currentCoreDescriptors() const;
    std::vector<unsigned> currentCpuIndices() const;

    void setVrmOverrides(std::shared_ptr<core::R8VrmController> primaryVrm,
                         std::shared_ptr<core::R8VrmController> auxVrm =
                             std::shared_ptr<core::R8VrmController>());
    void setMemCfgSeamOverride(std::shared_ptr<core::r84_s04b::PlatformMemCfgSeam> seam);
    void setIgclAdapterOverride(std::shared_ptr<core::r84_s04b::IgclAdapter> adapter);
    void setPlatformEnvOverride(std::shared_ptr<core::r84_s04b::PlatformEnv> env);
    void setProfileStoreOverride(std::shared_ptr<core::r84_s04b::ProfileStore> store);

    // Inspection accessors
    QTabWidget *subcommandTabs() const { return tabs_; }
    QTableWidget *activeTable() const;
    QTableWidget *tableForTab(int tabIndex) const;
    R9SimpleCurveWidget *gnrCurveWidget() const { return gnrCurveWidget_; }
    QLabel *statusBanner() const { return statusBanner_; }
    QString statusText() const;
    int lastError() const { return lastError_; }
    bool isPollingActive() const;

    QTimer *pm0Timer() const { return pm0Timer_; }
    QTimer *pm2Timer() const { return pm2Timer_; }
    QTimer *pm3Timer() const { return pm3Timer_; }
    QTimer *perfMetricTimer() const { return perfMetricTimer_; }

    const core::r84_s04b::AdlXocController &adlController() const { return adlCtl_; }
    const core::r84_s04b::ArlXocController &arlController() const { return arlCtl_; }
    const core::r84_s04b::GnrXocController &gnrController() const { return gnrCtl_; }
    const core::r84_s04b::NvlXocController &nvlController() const { return nvlCtl_; }
    const core::r84_s04b::IntelPm0Monitor &pm0Monitor() const { return pm0Mon_; }
    const core::r84_s04b::IntelPm2Monitor &pm2Monitor() const { return pm2Mon_; }
    const core::r84_s04b::IntelPm3Monitor &pm3Monitor() const { return pm3Mon_; }
    const core::r84_s04b::IntelPerfMetricTool &perfMetricTool() const { return perfMetricTool_; }
    const core::r84_s04b::FreqValidTool &freqValidTool() const { return freqValidTool_; }
    const core::r84_s04b::ArcOcTool &arcOcTool() const { return arcOcTool_; }

    // Headless-friendly offline capture decode, table export & profile file helpers
    bool loadOfflineCaptureJson(const QString &jsonText,
                                const QString &actionOverride = QString(),
                                const QString &boardOverride = QString());
    bool loadOfflineCaptureFile(const QString &filePath,
                                const QString &actionOverride = QString(),
                                const QString &boardOverride = QString());
    bool exportCurrentTableCsv(const QString &directPath = QString());
    bool exportCurrentTableJson(const QString &directPath = QString());

    bool saveAdlProfileFile(const QString &filePath);
    bool loadAdlProfileFile(const QString &filePath, bool applyToHardware);
    bool saveArlProfileFile(const QString &filePath);
    bool loadArlProfileFile(const QString &filePath, bool applyToHardware = false);
    bool saveNvlProfileFile(const QString &filePath);
    bool loadNvlProfileFile(const QString &filePath);
    bool saveIntelReportFile(const QString &filePath);

    void stopAllPolling();

public slots:
    // Shared toolbar
    void onLoadOfflineCaptureClicked();
    void onExportCsvClicked();
    void onExportJsonClicked();

    // 1. adl-xoc
    void onAdlStepPMinus();
    void onAdlStepPPlus();
    void onAdlStepEMinus();
    void onAdlStepEPlus();
    void onAdlStepRingMinus();
    void onAdlStepRingPlus();
    void onAdlApplyVoltages();
    void onAdlSaveProfile();
    void onAdlLoadProfile();

    // 2. arl-xoc
    void onArlInit();
    void onArlStepPMinus();
    void onArlStepPPlus();
    void onArlStepEMinus();
    void onArlStepEPlus();
    void onArlStepRingMinus();
    void onArlStepRingPlus();
    void onArlApplyVoltages();
    void onArlSaveProfile();
    void onArlLoadProfile();

    // 3. gnr-xoc
    void onGnrInit();
    void onGnrStepCoreMinus();
    void onGnrStepCorePlus();
    void onGnrStepRingMinus();
    void onGnrStepRingPlus();
    void onGnrApplyManualVoltages();
    void onGnrPreviewR23Curve();
    void onGnrApplyR23Config();

    // 4. nvl-xoc
    void onNvlInit();
    void onNvlRefreshVcore();
    void onNvlStepPMinus();
    void onNvlStepPPlus();
    void onNvlStepEMinus();
    void onNvlStepEPlus();
    void onNvlStepRingMinus();
    void onNvlStepRingPlus();
    void onNvlApplyVoltages();
    void onNvlSaveProfile();
    void onNvlLoadProfile();

    // 5. pm0
    void onPm0Init();
    void onPm0SampleTick();
    void onPm0TogglePoll(bool checked);

    // 6. pm2
    void onPm2SampleTick();
    void onPm2TogglePoll(bool checked);

    // 7. pm3
    void onPm3Init();
    void onPm3SampleTick();
    void onPm3TogglePoll(bool checked);

    // 8. perfbias
    void onPerfBiasReadIntel();
    void onPerfBiasApplyIntel();
    void onPerfBiasApplyArl();
    void onPerfBiasPreviewGnr();
    void onPerfBiasApplyGnr();

    // 9. arc-oc
    void onArcOcInit();
    void onArcOcRefresh();
    void onArcOcApply();
    void onArcOcClose();

    // 10. hgs
    void onHgsProbeSupport();
    void onHgsReadRow();
    void onHgsReadAllRows();
    void onHgsWriteRow();

    // 11. perf-metrics
    void onPerfMetricsCheckAvail();
    void onPerfMetricsEnable();
    void onPerfMetricsDisable();
    void onPerfMetricsSample();
    void onPerfMetricsClearStats();
    void onPerfMetricsTogglePoll(bool checked);

    // 12. hedt-tools
    void onHedtApplyVoltageSkew();
    void onHedtApplyRatioSkew();
    void onHedtTestHotkeyLoop();
    void onFreqValidInit();
    void onFreqValidApply();
    void onFreqValidCloseRestore();
    void onIntelReportGenerate();
    void onIntelReportSave();
    void onLaunchAuditRun();

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    QWidget *buildAdlXocTab();
    QWidget *buildArlXocTab();
    QWidget *buildGnrXocTab();
    QWidget *buildNvlXocTab();
    QWidget *buildPm0Tab();
    QWidget *buildPm2Tab();
    QWidget *buildPm3Tab();
    QWidget *buildPerfBiasTab();
    QWidget *buildArcOcTab();
    QWidget *buildHgsTab();
    QWidget *buildPerfMetricsTab();
    QWidget *buildHedtToolsTab();

    void updateTransportBadge();
    void setStatus(const QString &message, bool isError, int errCode = 0);
    bool confirmWrite(const QString &title, const QString &details);

    core::R8LowLevelBus *liveLowLevelBus() const;
    bool requireIntelLiveHost(const QString &opLabel);
    core::R8LowLevelBus *requireIntelLiveBus(const QString &opLabel);
    std::shared_ptr<core::R8VrmController> resolvePrimaryVrm(std::uint16_t preferredTypeId) const;
    std::shared_ptr<core::R8VrmController> resolveAuxVrm() const;
    std::shared_ptr<core::R8SmbusI2cTransport> resolveEcSmbus() const;
    std::shared_ptr<core::r84_s04b::PlatformMemCfgSeam> resolveMemCfgSeam() const;
    std::shared_ptr<core::r84_s04b::IgclAdapter> resolveIgclAdapter();
    std::shared_ptr<core::r84_s04b::PlatformEnv> resolvePlatformEnv() const;
    std::shared_ptr<core::r84_s04b::ProfileStore> resolveProfileStore() const;

    void populateKeyValueTable(QTableWidget *table,
                               const std::vector<std::pair<QString, QString> > &rows);
    void populateBoardResultTable(QTableWidget *table,
                                  const core::BoardPanelResult &res);
    void appendOpsLogRows(QTableWidget *table,
                          const QString &opName,
                          const core::r84_s04b::ActionStatus &st);

    void doAdlStepP(int delta);
    void doAdlStepE(int delta);
    void doAdlStepRing(int delta);
    void doArlStepP(int sign);
    void doArlStepE(int delta);
    void doArlStepRing(int delta);
    void doGnrStepCore(int delta);
    void doGnrStepRing(int delta);
    void doNvlStepP(int sign);
    void doNvlStepE(int sign);
    void doNvlStepRing(int delta);

    R9PanelLiveContext ctx_;
    bool suppressDialogs_;
    bool defaultConfirmWhenSuppressed_;
    R9ConfirmHook confirmHook_;
    int lastError_;

    bool hasCustomCores_;
    std::vector<core::r84_s04b::CoreDescriptor> customCores_;

    // Optional test/platform seam overrides
    std::shared_ptr<core::R8VrmController> vrmPrimaryOverride_;
    std::shared_ptr<core::R8VrmController> vrmAuxOverride_;
    std::shared_ptr<core::r84_s04b::PlatformMemCfgSeam> memCfgOverride_;
    std::shared_ptr<core::r84_s04b::IgclAdapter> igclOverride_;
    std::shared_ptr<core::r84_s04b::IgclAdapter> igclCachedBridge_;
    std::shared_ptr<core::r84_s04b::PlatformEnv> platformEnvOverride_;
    std::shared_ptr<core::r84_s04b::ProfileStore> profileStoreOverride_;

    // Stateful S04b domain controllers
    core::r84_s04b::AdlXocController adlCtl_;
    core::r84_s04b::ArlXocController arlCtl_;
    core::r84_s04b::GnrXocController gnrCtl_;
    core::r84_s04b::NvlXocController nvlCtl_;
    core::r84_s04b::IntelPm0Monitor pm0Mon_;
    core::r84_s04b::IntelPm2Worker pm2Worker1_;
    core::r84_s04b::IntelPm2Worker2 pm2Worker2_;
    core::r84_s04b::IntelPm2Monitor pm2Mon_;
    core::r84_s04b::IntelPm3Worker pm3Worker1_;
    core::r84_s04b::IntelPm3Worker2 pm3Worker2_;
    core::r84_s04b::IntelPm3Monitor pm3Mon_;
    core::r84_s04b::IntelPerfMetricTool perfMetricTool_;
    core::r84_s04b::FreqValidTool freqValidTool_;
    core::r84_s04b::ArcOcTool arcOcTool_;

    // Top bar & shared widgets
    QLabel *transportBadge_;
    QComboBox *execModeCombo_;
    QSpinBox *baseCpuSpin_;
    QSpinBox *pCoreCountSpin_;
    QSpinBox *eCoreCountSpin_;
    QTabWidget *tabs_;
    QLabel *statusBanner_;

    // 1. adl-xoc controls
    QCheckBox *adlRiskyCheck_;
    QSpinBox *adlCore0TempSpin_;
    QSpinBox *adlVcoreSpin_;
    QCheckBox *adlApplyVcoreCheck_;
    QSpinBox *adlVrm2940Spin_;
    QCheckBox *adlApplyVrm2940Check_;
    QSpinBox *adlIvrSaSpin_;
    QCheckBox *adlApplyIvrSaCheck_;
    QSpinBox *adlIvrL2Spin_;
    QCheckBox *adlApplyIvrL2Check_;
    QSpinBox *adlPRatioSpin_;
    QSpinBox *adlERatioSpin_;
    QSpinBox *adlRingRatioSpin_;
    QCheckBox *adlLoadApplyCheck_;
    QTableWidget *adlTable_;

    // 2. arl-xoc controls
    QLineEdit *arlVcoreEdit_;
    QLineEdit *arlPCoreVEdit_;
    QLineEdit *arlECoreVEdit_;
    QLineEdit *arlV1p8Edit_;
    QLineEdit *arlRingVEdit_;
    QDoubleSpinBox *arlPRatioSpin_;
    QDoubleSpinBox *arlERatioSpin_;
    QSpinBox *arlRingRatioSpin_;
    QLabel *arlGranularStepLabel_;
    QTableWidget *arlTable_;

    // 3. gnr-xoc controls
    QSpinBox *gnrVcoreSpin_;
    QCheckBox *gnrApplyVcoreCheck_;
    QSpinBox *gnrPerCoreSpin_;
    QCheckBox *gnrApplyPerCoreCheck_;
    QSpinBox *gnrRingVSpin_;
    QCheckBox *gnrApplyRingVCheck_;
    QSpinBox *gnrCcdCountSpin_;
    QDoubleSpinBox *gnrOptScaleSpin_;
    QSpinBox *gnrMaxVoltSpin_;
    QSpinBox *gnrMaxFreqSpin_;
    QSpinBox *gnrMinFreqSpin_;
    QDoubleSpinBox *gnrLowThreshSpin_;
    QDoubleSpinBox *gnrMidThreshSpin_;
    QLabel *gnrXocEmitLabel_;
    R9SimpleCurveWidget *gnrCurveWidget_;
    QTableWidget *gnrTable_;

    // 4. nvl-xoc controls
    QComboBox *nvlCheckVrmCombo_;
    QSpinBox *nvlCcdCountSpin_;
    QLineEdit *nvlVcoreEdit_;
    QLineEdit *nvlPCoreVEdit_;
    QLineEdit *nvlECoreVEdit_;
    QLineEdit *nvlV1p8Edit_;
    QLineEdit *nvlRingVEdit_;
    QDoubleSpinBox *nvlPRatioSpin_;
    QDoubleSpinBox *nvlERatioSpin_;
    QSpinBox *nvlRingRatioSpin_;
    QLabel *nvlVrmIdLabel_;
    QLabel *nvlLabel14Readout_;
    QLabel *nvlStepdownLabel_;
    QTableWidget *nvlTable_;

    // 5. pm0 controls
    QCheckBox *pm0IsArlCheck_;
    QDoubleSpinBox *pm0BclkSpin_;
    QSpinBox *pm0TccSpin_;
    QDoubleSpinBox *pm0EnergyUnitSpin_;
    QPushButton *pm0PollBtn_;
    QLabel *pm0SummaryLabel_;
    QTableWidget *pm0Table_;
    QTimer *pm0Timer_;

    // 6. pm2 controls
    QDoubleSpinBox *pm2BclkSpin_;
    QSpinBox *pm2TccSpin_;
    QSpinBox *pm2MaxPollsSpin_;
    QPushButton *pm2PollBtn_;
    QLabel *pm2SummaryLabel_;
    QTableWidget *pm2Table_;
    QTimer *pm2Timer_;

    // 7. pm3 controls
    QLineEdit *pm3MoboEdit_;
    QCheckBox *pm3UseAdcCheck_;
    QDoubleSpinBox *pm3BclkSpin_;
    QSpinBox *pm3TccSpin_;
    QSpinBox *pm3CcdCountSpin_;
    QPushButton *pm3PollBtn_;
    QLabel *pm3SummaryLabel_;
    QTableWidget *pm3Table_;
    QTimer *pm3Timer_;

    // 8. perfbias controls
    QCheckBox *pbIntelEnableCheck_;
    QLabel *pbIntelStateLabel_;
    QComboBox *pbArlPresetCombo_;
    QComboBox *pbGnrPresetCombo_;
    QTableWidget *pbTable_;

    // 9. arc-oc controls
    QDoubleSpinBox *arcFreqOffsetSpin_;
    QDoubleSpinBox *arcVoltOffsetSpin_;
    QDoubleSpinBox *arcLockFreqSpin_;
    QDoubleSpinBox *arcLockVoltSpin_;
    QDoubleSpinBox *arcPowerLimitSpin_;
    QDoubleSpinBox *arcTempLimitSpin_;
    QCheckBox *arcUseLockCheck_;
    QLabel *arcSummaryLabel_;
    QTableWidget *arcTable_;

    // 10. hgs controls
    QSpinBox *hgsRowSpin_;
    QSpinBox *hgsClassSpin_;
    QSpinBox *hgsMaxPollsSpin_;
    QSpinBox *hgsPerfValSpin_;
    QSpinBox *hgsEeValSpin_;
    QCheckBox *hgsPerfNoOvCheck_;
    QCheckBox *hgsEeNoOvCheck_;
    QLabel *hgsSupportLabel_;
    QTableWidget *hgsTable_;

    // 11. perf-metrics controls
    QPushButton *perfMetricPollBtn_;
    QLabel *perfMetricSummaryLabel_;
    QTableWidget *perfMetricTable_;
    QTimer *perfMetricTimer_;

    // 12. hedt-tools controls (HEDT Skew + FreqValid + Intel Report + Launch Audit)
    QDoubleSpinBox *hedtTargetMvSpin_;
    QComboBox *hedtSkewModeCombo_;
    QSpinBox *hedtBaseRatioSpin_;
    QSpinBox *hedtPctWorstSpin_;
    QSpinBox *fvTargetCpuSpin_;
    QSpinBox *fvBaseRatioSpin_;
    QSpinBox *fvValidRatioSpin_;
    QCheckBox *fvHybridCheck_;
    QLineEdit *fvWindowNameEdit_;
    QCheckBox *fvRestoreRingDbCheck_;
    QLineEdit *repCpuBrandEdit_;
    QLineEdit *repMoboEdit_;
    QCheckBox *repGnrSpCheck_;
    QSpinBox *repVrVoltLimitSpin_;
    QCheckBox *repPl1MaxedCheck_;
    QCheckBox *repPl2MaxedCheck_;
    QCheckBox *repTauMaxedCheck_;
    QCheckBox *repIccmaxDisCheck_;
    QCheckBox *repIccmaxMaxedCheck_;
    QCheckBox *repHgsEnCheck_;
    QCheckBox *repRthDisCheck_;
    QCheckBox *repDynMemCheck_;
    QCheckBox *repVrIccMaxedCheck_;
    QCheckBox *repVrFastIccMaxedCheck_;
    QCheckBox *repVrTdcEnCheck_;
    QCheckBox *repPppOverrideCheck_;
    QCheckBox *repEeTurboDisCheck_;
    QCheckBox *repRingEeDisCheck_;
    QCheckBox *repIaCepDisCheck_;
    QComboBox *launchPlatformCombo_;
    QPlainTextEdit *repTextView_;
    QTableWidget *hedtTable_;
    QString lastReportText_;
};

// Convenience factory mirroring D01/D02 tab-mount helpers.
R9D08XocPmToolsPanel *addR9D08Tab(QTabWidget *tabs, const R9PanelLiveContext &ctx);

} } // namespace octool::gui
