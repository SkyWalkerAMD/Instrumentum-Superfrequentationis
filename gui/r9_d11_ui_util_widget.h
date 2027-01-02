// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "core/board_panel.h"
#include "core/r84_s07_ui_util.h"
#include "r9_common_ui.h"

#include <QString>
#include <QVector>
#include <QWidget>

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

class QCheckBox;
class QCloseEvent;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSlider;
class QSpinBox;
class QTabWidget;
class QTableWidget;
class QTimer;

namespace octool { namespace gui {

// ============================================================================
// Domain D11 (r84_s07_ui_util) — Monitoring & Utility Workbench
// 1:1 GUI parity with CLI command `r9-ui-util` covering all 8 subcommands:
//   font-size, plot-export, affinity-list, affinity-apply, affinity-oc,
//   pf-monitor, vclamp-monitor, intel-temp-freq.
// Pure QtCore/QtGui/QtWidgets only (no extra Qt add-on modules),
// ZERO hardware/timer/file I/O in constructor, explicit write gates on
// affinity-apply and affinity-oc via r9ConfirmHardwareWrite().
// ============================================================================
class R9D11UiUtilPanel : public QWidget {
    Q_OBJECT
public:
    struct IntelSamplePoint {
        double sampleIndex;
        int avgTempC;
        int maxTempC;
        double avgFreqMhz;
        double minFreqMhz;
        double maxFreqMhz;
        double exactAvgFreqMhz;
        double bclkMhz;

        IntelSamplePoint()
            : sampleIndex(0.0),
              avgTempC(0),
              maxTempC(0),
              avgFreqMhz(0.0),
              minFreqMhz(0.0),
              maxFreqMhz(0.0),
              exactAvgFreqMhz(0.0),
              bclkMhz(100.0) {}
    };

    explicit R9D11UiUtilPanel(const R9PanelLiveContext &ctx, QWidget *parent = nullptr);
    ~R9D11UiUtilPanel() override;

    // Dialog / write-confirmation test hooks (zero hardware I/O)
    void setSuppressDialogs(bool suppress) { suppressDialogs_ = suppress; }
    bool suppressDialogs() const { return suppressDialogs_; }
    void setConfirmHook(R9ConfirmHook hook) { confirmHook_ = std::move(hook); }

    // Optional live/mock hardware sinks for Affinity OC (CTL+D/E/F)
    void setAffinityOcSink(core::R84AffinityOcSink *sink) { ocSink_ = sink; }
    void setVrmController(core::R8VrmController *vrm) { vrmController_ = vrm; }
    void setAmdMmioClock(std::shared_ptr<core::R84AmdMmioClock> amdMmio);
    void setDmiSysRootForTest(const std::string &sysRoot) { dmiSysRoot_ = sysRoot; }

    // Direct widget & model accessors
    QTabWidget *tabs() const { return tabs_; }
    QLabel *statusBanner() const { return statusBanner_; }
    QString statusText() const;

    R9SimpleCurveWidget *exportCurveWidget() const { return exportCurvePlot_; }
    R9SimpleCurveWidget *pfCurveWidget() const { return pfCurveWidget_; }
    R9SimpleCurveWidget *vclampCurveWidget() const { return vclampCurveWidget_; }
    R9SimpleCurveWidget *intelCurveWidget() const { return intelCurveWidget_; }

    QTimer *pfTimer() const { return pfTimer_; }
    QTimer *vclampTimer() const { return vclampTimer_; }
    QTimer *intelTimer() const { return intelTimer_; }

    const core::R84FontControlModel &fontModel() const { return fontModel_; }
    const core::R84FontApplyResult &lastFontResult() const { return lastFontResult_; }
    const core::R84AffinityApplyResult &lastAffinityResult() const { return lastAffinityResult_; }
    const core::R84OcProfileResult &lastOcResult() const { return lastOcResult_; }
    const core::R84MainWindow2Model &pfModel() const { return pfModel_; }
    const core::R84PfVrmReading &lastPfVrmReading() const { return lastPfVrmReading_; }
    const core::R84PfLiveCpuTelemetryResult &lastPfTelemetryResult() const {
        return lastPfTelemetryResult_;
    }
    const core::R84DynamicVClampCurves &lastVClampCurves() const { return lastVClampCurves_; }
    const core::R84DynamicVClampSample &lastVClampSample() const { return lastVClampSample_; }
    const core::R84IntelTjTempResult &lastIntelTempResult() const { return lastIntelTempResult_; }
    const core::R84IntelAvgMinMaxFreqResult &lastIntelMinMaxFreqResult() const {
        return lastIntelMinMaxFreqResult_;
    }
    const core::R84IntelAvgFreqResult &lastIntelAvgFreqResult() const {
        return lastIntelAvgFreqResult_;
    }
    const core::BoardPanelResult &lastCaptureResult() const { return lastCaptureResult_; }

    // 1. font-size
    core::R84FontApplyResult applyFontSizeFromUi();
    core::R84FontApplyResult applyFontSizeValue(int pointSize,
                                                bool clampOutOfRange,
                                                bool applyToQApp);

    // 2. plot-export
    void loadPlotPreset(int presetIndex);
    bool loadPlotCurves(const QString &title,
                        const QString &xLabel,
                        const QString &yLabel,
                        const QVector<R9SimpleCurveWidget::Series> &series);
    QString buildPlotExportCsv() const;
    QString buildPlotExportJson() const;
    bool exportPlotCsv(const QString &directPath = QString());
    bool exportPlotJson(const QString &directPath = QString());
    bool importPlotJsonText(const QString &jsonText);
    bool importPlotJsonFile(const QString &filePath);

    // 3. affinity-list
    int refreshProcessList();

    // 4. affinity-apply (explicit r9ConfirmHardwareWrite gate)
    core::R84AffinityApplyResult applyAffinityFromUi();

    // 5. affinity-oc (explicit r9ConfirmHardwareWrite gate)
    core::R84OcProfileResult applyOcProfileFromUi();

    // 6. pf-monitor
    int samplePfMonitorOnce();
    void startPfPolling();
    void stopPfPolling();
    void clearPfMonitor();

    // 7. vclamp-monitor
    bool detectVClampHost();
    int evaluateVClampLive();
    int evaluateVClampOffline();
    void startVClampPolling();
    void stopVClampPolling();
    void clearVClampMonitor();

    // 8. intel-temp-freq
    int sampleIntelTempFreqOnce();
    void startIntelPolling();
    void stopIntelPolling();
    void clearIntelMonitor();

    // Offline capture JSON loader (supports all S07 global capture actions)
    bool loadOfflineCaptureJson(const QString &jsonText);
    bool loadOfflineCaptureFile(const QString &filePath);

    // Stops all optional polling timers and joins any affinity worker threads
    void stopAllMonitoring();

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onFontSliderChanged(int value);
    void onFontSpinChanged(int value);
    void onApplyFontClicked();
    void onResetFontClicked();

    void onLoadPlotPresetClicked();
    void onImportPlotJsonClicked();
    void onExportPlotCsvClicked();
    void onExportPlotJsonClicked();

    void onAffinityRefreshClicked();
    void onAffinityFilterChanged(const QString &text);
    void onAffinityProcessCellClicked(int row, int column);
    void onAffinityThreadsEdited(const QString &text);
    void onAffinityApplyClicked();
    void onOcApplyClicked();

    void onPfSampleOnceClicked();
    void onPfToggleTimerToggled(bool checked);
    void onPfClearClicked();
    void onPfSendToExportClicked();
    void onPfChannelToggled();
    void onPfTimerTick();

    void onVClampDetectHostClicked();
    void onVClampLiveClicked();
    void onVClampOfflineClicked();
    void onVClampToggleTimerToggled(bool checked);
    void onVClampClearClicked();
    void onVClampSendToExportClicked();
    void onVClampTimerTick();

    void onIntelSampleOnceClicked();
    void onIntelToggleTimerToggled(bool checked);
    void onIntelClearClicked();
    void onIntelPlotMetricChanged(int index);
    void onIntelSendToExportClicked();
    void onIntelTimerTick();

    void onLoadCaptureClicked();

private:
    QWidget *buildFontTab();
    QWidget *buildPlotExportTab();
    QWidget *buildAffinityTab();
    QWidget *buildPfMonitorTab();
    QWidget *buildVClampTab();
    QWidget *buildIntelTempFreqTab();

    void setStatus(const QString &message, bool isError = false);
    void updateAffinityProcessTable();
    void updateAffinityMaskPreview();
    void ensureAffinitySession(unsigned logicalCpus, bool isTr5Es);
    void rebuildPfPlot();
    void autoDetectVClampHostIfUnset();
    int evaluateVClampWithEc(core::R8EcTransport &ec, bool isLive);
    void rebuildIntelPlot();

    R9PanelLiveContext ctx_;
    bool suppressDialogs_;
    R9ConfirmHook confirmHook_;

    core::R84AffinityOcSink *ocSink_;
    core::R8VrmController *vrmController_;
    std::shared_ptr<core::R84AmdMmioClock> amdMmio_;

    core::R84FontControlModel fontModel_;
    core::R84FontApplyResult lastFontResult_;
    core::R84AffinityApplyResult lastAffinityResult_;
    core::R84OcProfileResult lastOcResult_;
    core::R84MainWindow2Model pfModel_;
    std::uint32_t lastPfVrmCode_;
    bool lastPfCpuOnlyMode_;
    core::R84PfVrmReading lastPfVrmReading_;
    core::R84PfLiveCpuTelemetryResult lastPfTelemetryResult_;
    std::string dmiSysRoot_;
    bool vclampAmdUserSet_;
    bool vclampBoardUserSet_;
    std::unique_ptr<core::R84MainWindow2Model> vclampModel_;
    core::R84DynamicVClampCurves lastVClampCurves_;
    core::R84DynamicVClampSample lastVClampSample_;
    core::R84IntelTjTempResult lastIntelTempResult_;
    core::R84IntelAvgMinMaxFreqResult lastIntelMinMaxFreqResult_;
    core::R84IntelAvgFreqResult lastIntelAvgFreqResult_;
    core::BoardPanelResult lastCaptureResult_;

    std::unique_ptr<core::R84AffinitySession> affinitySession_;
    unsigned sessionLogicalCpus_;
    bool sessionTr5Es_;
    std::vector<core::R84ProcessEntry> cachedProcesses_;
    std::vector<IntelSamplePoint> intelSamples_;
    QString exportPlotTitle_;
    QString exportPlotXLabel_;
    QString exportPlotYLabel_;
    QVector<R9SimpleCurveWidget::Series> exportPlotSeries_;

    // Shared header & status controls
    QTabWidget *tabs_;
    QLabel *statusBanner_;
    QLineEdit *capturePathEdit_;
    QPushButton *loadCaptureBtn_;

    // Tab 1: Font Size controls
    QSlider *fontSlider_;
    QSpinBox *fontSpinBox_;
    QCheckBox *fontClampCheck_;
    QCheckBox *fontApplyAppCheck_;
    QPushButton *fontApplyBtn_;
    QPushButton *fontResetBtn_;
    QLabel *fontPreviewSans_;
    QLabel *fontPreviewBold_;
    QLabel *fontPreviewMono_;
    QLabel *fontResultLabel_;

    // Tab 2: Plot & Export controls
    R9SimpleCurveWidget *exportCurvePlot_;
    QComboBox *plotPresetCombo_;
    QPushButton *plotLoadPresetBtn_;
    QPushButton *plotImportJsonBtn_;
    QPushButton *plotExportCsvBtn_;
    QPushButton *plotExportJsonBtn_;
    QTableWidget *plotDataTable_;
    QLabel *plotBoundsLabel_;

    // Tab 3: Affinity & OC controls
    QLineEdit *affinityFilterEdit_;
    QSpinBox *affinityLogicalCpusSpin_;
    QPushButton *affinityRefreshBtn_;
    QTableWidget *affinityProcTable_;
    QComboBox *affinityModeCombo_;
    QLineEdit *affinityTargetProcEdit_;
    QLineEdit *affinityThreadsEdit_;
    QLabel *affinityMaskPreviewLabel_;
    QPushButton *affinityApplyBtn_;

    QComboBox *ocProfileCombo_;
    QComboBox *ocPlatformCombo_;
    QCheckBox *ocTr5EsCheck_;
    QSpinBox *ocEclkModeSpin_;
    QSpinBox *ocCurrentRatioSpin_;
    QSpinBox *ocCurrentVcoreSpin_;
    QCheckBox *ocEnableRatioCheck_;
    QDoubleSpinBox *ocTargetRatioSpin_;
    QCheckBox *ocEnableVcoreCheck_;
    QSpinBox *ocTargetVcoreSpin_;
    QCheckBox *ocEnableBclkCheck_;
    QDoubleSpinBox *ocTargetBclkSpin_;
    QCheckBox *ocHasSprBdfCheck_;
    QSpinBox *ocSprBusSpin_;
    QSpinBox *ocSprDevSpin_;
    QSpinBox *ocSprFnSpin_;
    QPushButton *ocApplyBtn_;
    QLabel *ocResultLabel_;

    // Tab 4: PF Monitor controls
    R9SimpleCurveWidget *pfCurveWidget_;
    QSpinBox *pfVrmCodeSpin_;
    QDoubleSpinBox *pfVrmVoltSpin_;
    QDoubleSpinBox *pfVrmPowerSpin_;
    QDoubleSpinBox *pfVrmTempSpin_;
    QDoubleSpinBox *pfSioVcoreSpin_;
    QCheckBox *pfSioFlag23bCheck_;
    QCheckBox *pfSioFlag23cCheck_;
    QCheckBox *pfUseLiveMsrCheck_;
    QCheckBox *pfManualVrmCheck_;
    QCheckBox *pfProbeLiveVrmCheck_;
    QLineEdit *pfCoresEdit_;
    QSpinBox *pfTjMaxSpin_;
    QDoubleSpinBox *pfBclkSpin_;
    std::array<QCheckBox *, 8> pfChannelChecks_;
    QPushButton *pfSampleOnceBtn_;
    QPushButton *pfToggleTimerBtn_;
    QSpinBox *pfPollMsSpin_;
    QPushButton *pfClearBtn_;
    QPushButton *pfSendToExportBtn_;
    QTableWidget *pfTable_;
    QLabel *pfTooltipLabel_;
    QTimer *pfTimer_;

    // Tab 5: Dynamic VClamp controls
    R9SimpleCurveWidget *vclampCurveWidget_;
    QCheckBox *vclampIsAmdCheck_;
    QLineEdit *vclampBoardProductEdit_;
    QDoubleSpinBox *vclampColdTempSpin_;
    QDoubleSpinBox *vclampHotTempSpin_;
    QDoubleSpinBox *vclampSampleTempSpin_;
    QDoubleSpinBox *vclampSioVcoreMvSpin_;
    std::array<QSpinBox *, 6> vclampEcByteSpins_;
    QPushButton *vclampDetectHostBtn_;
    QPushButton *vclampReadLiveBtn_;
    QPushButton *vclampEvalOfflineBtn_;
    QPushButton *vclampToggleTimerBtn_;
    QSpinBox *vclampPollMsSpin_;
    QPushButton *vclampClearBtn_;
    QPushButton *vclampSendToExportBtn_;
    QLabel *vclampSummaryLabel_;
    QTableWidget *vclampTable_;
    QTimer *vclampTimer_;

    // Tab 6: Intel Temp & Freq controls
    R9SimpleCurveWidget *intelCurveWidget_;
    QLineEdit *intelCoresEdit_;
    QSpinBox *intelTjMaxSpin_;
    QDoubleSpinBox *intelBclkSpin_;
    QCheckBox *intelArlNvlCheck_;
    QLineEdit *intelGranularEdit_;
    QComboBox *intelPlotMetricCombo_;
    QPushButton *intelSampleOnceBtn_;
    QPushButton *intelToggleTimerBtn_;
    QSpinBox *intelPollMsSpin_;
    QPushButton *intelClearBtn_;
    QPushButton *intelSendToExportBtn_;
    QLabel *intelSummaryLabel_;
    QTableWidget *intelTable_;
    QTimer *intelTimer_;
};

} } // namespace octool::gui
