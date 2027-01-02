// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "core/r84_s02a_board_vrm.h"
#include "r9_common_ui.h"

#include <QString>
#include <QVector>
#include <QWidget>

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

class QCheckBox;
class QCloseEvent;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;
class QTabWidget;
class QTableWidget;
class QTimer;

namespace octool { namespace gui {

// ============================================================================
// 1. R9D04VrmMonitorPanel -- Strictly Read-Only Raw VRM Telemetry Monitor
//    1:1 parity with `r9-vrm-monitor`:
//    vrmread, vrmread-am5, vrmread-free, vrmread-ecram, vrmzenith
// ============================================================================

class R9D04VrmMonitorPanel : public QWidget {
    Q_OBJECT
public:
    enum Mode {
        ModeVrmRead = 0,
        ModeVrmReadAm5 = 1,
        ModeVrmReadFree = 2,
        ModeVrmReadEcram = 3,
        ModeVrmZenith = 4
    };

    explicit R9D04VrmMonitorPanel(const R9PanelLiveContext &ctx = R9PanelLiveContext(),
                                  QWidget *parent = nullptr);
    ~R9D04VrmMonitorPanel() override;

    void setSuppressDialogs(bool suppress) { suppressDialogs_ = suppress; }
    bool suppressDialogs() const { return suppressDialogs_; }

    // Optional controller overrides for deterministic testing or custom VRM binding.
    void setVrmControllerOverrides(
        const std::shared_ptr<core::R8VrmController> &primary,
        const std::shared_ptr<core::R8VrmController> &secondary = std::shared_ptr<core::R8VrmController>(),
        const std::shared_ptr<core::R8VrmController> &tertiary = std::shared_ptr<core::R8VrmController>(),
        const std::shared_ptr<core::R8VrmController> &quaternary = std::shared_ptr<core::R8VrmController>());

    Mode currentMode() const;
    void setCurrentMode(Mode mode);
    bool isPolling() const;

    QTimer *pollTimer() const { return pollTimer_; }
    QTableWidget *resultsTable() const { return resultsTable_; }
    R9SimpleCurveWidget *trendPlot() const { return trendPlot_; }
    QLabel *statusBanner() const { return statusBanner_; }
    QString statusText() const;

    const std::vector<core::s02a::VrmTelemetrySample> &lastSamples() const { return lastSamples_; }
    int historyPointCount() const { return static_cast<int>(history_.size()); }

    // Always rejects writes with -EPERM (ReadOnly parity invariant).
    core::s02a::S02aStatus rejectWriteAttempt() const;

    QString exportedJsonText() const;
    QString exportedCsvText() const;

public slots:
    bool pollOnce();
    bool probeVrmCode();
    void startPolling();
    void stopPolling();
    void clearHistory();
    bool loadOfflineCaptureJson(const QString &jsonText);
    bool loadOfflineCaptureFile(const QString &directPath = QString());
    bool exportJson(const QString &directPath = QString());
    bool exportCsv(const QString &directPath = QString());

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onModeChanged(int index);
    void onMetricPlotChanged(int index);
    void onPollToggleClicked();
    void onPollTick();
    void onLoadCaptureClicked();
    void onExportJsonClicked();
    void onExportCsvClicked();

private:
    struct HistoryEntry {
        int sampleIndex = 0;
        std::vector<core::s02a::VrmTelemetrySample> samples;
    };

    void updateModeControls();
    core::R8ExecutionMode selectedExecMode() const;
    core::s02a::S02aExecMode selectedS02aExecMode() const;
    bool requireIntelLiveHostForVrm3701(std::uint16_t typeId);
    bool requireAmdLiveHost(const QString &actionLabel);
    void applySamples(const std::vector<core::s02a::VrmTelemetrySample> &samples,
                      const QString &modeTag,
                      const QString &statusDetail);
    void refreshTrendPlot();
    std::shared_ptr<core::R8VrmController> resolveController(
        int slotIndex,
        std::uint16_t fallbackTypeId,
        std::uint8_t fallbackVrmCode,
        bool hasAddrOverride = false,
        std::uint8_t addrOverride = 0u) const;

    R9PanelLiveContext ctx_;
    bool suppressDialogs_;
    std::array<std::shared_ptr<core::R8VrmController>, 4> overrideVrms_;
    std::vector<core::s02a::VrmTelemetrySample> lastSamples_;
    std::vector<HistoryEntry> history_;
    int sampleCounter_;

    QLabel *statusBanner_;
    QComboBox *modeCombo_;
    QComboBox *execModeCombo_;
    QSpinBox *vrmCodeSpin_;
    QCheckBox *adlEcramCheck_;
    QCheckBox *probeStrixHaloCheck_;
    QLineEdit *probeMoboEdit_;
    QComboBox *vrmTypeCombo_;
    QSpinBox *freeChannelCountSpin_;
    QCheckBox *free4LoopCheck_;
    QLineEdit *ecramRailsEdit_;
    QComboBox *plotMetricCombo_;
    QSpinBox *pollIntervalSpin_;
    QPushButton *probeBtn_;
    QPushButton *pollOnceBtn_;
    QPushButton *pollToggleBtn_;
    QPushButton *clearHistoryBtn_;
    QPushButton *loadCaptureBtn_;
    QPushButton *exportJsonBtn_;
    QPushButton *exportCsvBtn_;
    QTableWidget *resultsTable_;
    R9SimpleCurveWidget *trendPlot_;
    QTimer *pollTimer_;
};

// ============================================================================
// 2. R9D04BoardVrmTuningPanel -- Interactive Board / VRM / Clamp / DOS / Fan
//    1:1 parity with `r9-board-vrm`:
//    asusvrm, vclamp, vlatch, dos, heavy-dos, ring-dos, dyn-edc,
//    fan-read, fan-apply, adl-mb, arl-mb, nvl-mb
// ============================================================================

class R9D04BoardVrmTuningPanel : public QWidget {
    Q_OBJECT
public:
    explicit R9D04BoardVrmTuningPanel(const R9PanelLiveContext &ctx = R9PanelLiveContext(),
                                      QWidget *parent = nullptr);
    ~R9D04BoardVrmTuningPanel() override;

    void setSuppressDialogs(bool suppress) { suppressDialogs_ = suppress; }
    bool suppressDialogs() const { return suppressDialogs_; }
    void setDefaultConfirmWhenSuppressed(bool allow) { defaultConfirmWhenSuppressed_ = allow; }
    void setConfirmHook(R9ConfirmHook hook) { confirmHook_ = std::move(hook); }

    void setVrmControllerOverrides(
        const std::shared_ptr<core::R8VrmController> &primary,
        const std::shared_ptr<core::R8VrmController> &secondary = std::shared_ptr<core::R8VrmController>(),
        const std::shared_ptr<core::R8VrmController> &tertiary = std::shared_ptr<core::R8VrmController>());

    QTabWidget *tabWidget() const { return tabs_; }
    QLabel *statusBanner() const { return statusBanner_; }
    QString statusText() const;
    R9SimpleCurveWidget *vclampCurvePlot() const { return vclampCurvePlot_; }
    R9SimpleCurveWidget *fanCurvePlot() const { return fanCurvePlot_; }
    QTableWidget *captureTable() const { return captureTable_; }
    QTimer *vlatchPollTimer() const { return vlatchPollTimer_; }
    bool isVlatchPolling() const;

    const core::s02a::NvlMbProbeResult &lastNvlProbe() const { return lastNvlProbe_; }
    const core::s02a::FanChannelSettings &fanChannelCache(std::size_t idx) const;

    QString exportFanProfileCsvText() const;
    QString exportNvlVroCsvText() const;
    QString exportNvlMb2VroCsvText() const;

public slots:
    // 1. asusvrm
    bool initAndReadAsusVrm();
    bool applyAsusVrmVcore();
    bool applyAsusVrmLoadline();
    bool disableAsusVrmOcp();
    bool applyAsusVrmZenithDramAb();
    bool applyAsusVrmZenithDramCd();
    bool maxAsusVrmZenithOcp();

    // 2. vclamp
    bool readVClamp();
    bool readVClampLiveTemp();
    bool applyVClampStaticAction();
    bool applyVClampDynamicAction();

    // 3. vlatch
    bool readVLatchOnce();
    bool startVLatch();
    bool stopVLatch();
    void toggleVLatchPolling();

    // 4. dos & 5. heavy-dos
    bool readDosAction();
    bool applyDosAction();
    bool readHeavyDosAction();
    bool applyHeavyDosAction();

    // 6. ring-dos & 7. dyn-edc
    bool readRingDosAction();
    bool applyRingDosAction();
    bool readDynEdcAction();
    bool applyDynEdcAction();

    // 8. fan-read & 9. fan-apply
    bool probeFanSio();
    bool readFanChannelAction();
    bool readAllFanChannelsAction();
    bool applyFanChannelAction();
    bool importFanProfileCsv(const QString &csvText);
    bool applyFanProfileCsvAction(const QString &csvText = QString());
    bool saveFanProfileCsvFile(const QString &directPath = QString());
    bool loadFanProfileCsvFile(const QString &directPath = QString());

    // 10. adl-mb
    bool readAdlMbAction();
    bool applyAdlMbVoltagesAction();
    bool applyAdlMbTuningAction();

    // 11. arl-mb
    bool readArlMbAction();
    bool applyArlMbVoltagesAction();
    bool applyArlMbTuningAction();

    // 12. nvl-mb (+ companion nvl-tuners & nvl-vrm-module)
    bool probeNvlMbAction();
    bool readNvlCascaded1v8SocAction();
    bool applyNvlMbVoltagesAction();
    bool applyNvlMbTuningAction();
    bool applyNvlMbVLimitsAction();
    bool loadAndApplyNvlVroCsv(const QString &csvText);
    bool applyNvlMb2VoltagesAction();
    bool applyNvlMb2TuningAction();
    bool loadAndApplyNvlMb2VroCsv(const QString &csvText);
    bool saveNvlVroFile(const QString &directPath = QString());
    bool loadNvlVroFile(const QString &directPath = QString());
    bool readNvlTunersAction();
    bool applyNvlTunersAction();
    bool readNvlVrmModuleAction();
    bool applyNvlVrmModuleAction();

    // Offline Capture JSON load & export
    bool loadOfflineCaptureJson(const QString &jsonText);
    bool loadOfflineCaptureFile(const QString &directPath = QString());
    bool exportCaptureJson(const QString &directPath = QString());
    bool exportCaptureCsv(const QString &directPath = QString());

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onVClampModeToggled();
    void onVClampCurveInputChanged();
    void onVLatchPollTick();
    void onFanChannelComboChanged(int index);
    void onFanCurveInputChanged();
    void onAdlBoardKindChanged(int index);
    void onNvlVzedcModeToggled();
    void onLoadCaptureClicked();
    void onExportCaptureJsonClicked();
    void onExportCaptureCsvClicked();
    void onLoadFanCsvClicked();
    void onSaveFanCsvClicked();
    void onApplyFanCsvClicked();
    void onLoadNvlVroClicked();
    void onSaveNvlVroClicked();

private:
    QWidget *buildAsusVrmTab();
    QWidget *buildVClampVLatchTab();
    QWidget *buildDosHeavyDosTab();
    QWidget *buildRingDosDynEdcTab();
    QWidget *buildFanControlTab();
    QWidget *buildAdlMbTab();
    QWidget *buildArlMbTab();
    QWidget *buildNvlMbTab();
    QWidget *buildOfflineCaptureTab();

    bool confirmWrite(const QString &title, const QString &details);
    bool isAmdHostFromContext() const;
    bool requireIntelLiveHost(const QString &actionLabel);
    bool requireIntelLiveGen(std::uint32_t allowedMask, const QString &actionLabel);
    bool requireAmdLiveHost(const QString &actionLabel);
    void autoDetectVClampHostIfNeeded();
    void setStatus(const QString &text, bool isError);
    void updateVClampCurvePlot();
    void loadFanChannelToUi(const core::s02a::FanChannelSettings &cfg);
    core::s02a::FanChannelSettings readFanChannelFromUi() const;
    void updateFanCurvePlot();
    void applyNvlQuietVisibility(bool hideQuiet);
    std::shared_ptr<core::R8VrmController> resolveController(
        int slotIndex,
        std::uint16_t fallbackTypeId,
        std::uint8_t fallbackVrmCode,
        bool hasAddrOverride = false,
        std::uint8_t addrOverride = 0u,
        bool useMbSmb = false) const;

    R9PanelLiveContext ctx_;
    bool suppressDialogs_;
    bool defaultConfirmWhenSuppressed_;
    R9ConfirmHook confirmHook_;
    std::array<std::shared_ptr<core::R8VrmController>, 3> overrideVrms_;
    bool asusVrmCodeUserOverridden_;
    bool asusAmdUserOverridden_;
    bool asusAutoProbed_;
    bool vclampAmdUserOverridden_;
    bool vclampBank1UserOverridden_;

    core::s02a::AsusVrmController asusVrmCtrl_;
    core::s02a::FanControlSession fanSession_;
    core::s02a::FanChannelSettings fanChannels_[7];
    core::s02a::NvlMbProbeResult lastNvlProbe_;

    QLabel *statusBanner_;
    QTabWidget *tabs_;

    // Tab 0: ASUS VRM
    QSpinBox *asusVrmCodeSpin_;
    QLineEdit *asusMoboEdit_;
    QCheckBox *asusAmdCheck_;
    QCheckBox *asusAywOcCheck_;
    QLabel *asusResolvedCodeLabel_;
    QLabel *asusVcoreReadout_;
    QLabel *asusDramAbReadout_;
    QLabel *asusDramCdReadout_;
    QLineEdit *asusVcoreEdit_;
    QLineEdit *asusLoadlineEdit_;
    QLineEdit *asusDramAbEdit_;
    QLineEdit *asusDramCdEdit_;
    QWidget *asusZenithGroup_;

    // Tab 1: VClamp & VLatch
    QCheckBox *vclampArl3Check_;
    QCheckBox *vclampAmdCheck_;
    QComboBox *vclampBank1BaseCombo_;
    QLineEdit *vclampVMinEdit_;
    QLineEdit *vclampVMaxEdit_;
    QLabel *vclampCoMitigatorLabel_;
    QLineEdit *vclampCoMitigatorEdit_;
    QCheckBox *vclampStaticEnableCheck_;
    QDoubleSpinBox *vclampCeilLowSpin_;
    QDoubleSpinBox *vclampCeilHighSpin_;
    QSpinBox *vclampCeilColdSpin_;
    QSpinBox *vclampCeilHotSpin_;
    QDoubleSpinBox *vclampFloorLowSpin_;
    QDoubleSpinBox *vclampFloorHighSpin_;
    QSpinBox *vclampFloorColdSpin_;
    QSpinBox *vclampFloorHotSpin_;
    QCheckBox *vclampDynamicEnableCheck_;
    QLabel *vclampTempPreviewLabel_;
    R9SimpleCurveWidget *vclampCurvePlot_;
    QLabel *vlatchVMinLabel_;
    QLabel *vlatchVMaxLabel_;
    QLabel *vlatchPkToPkLabel_;
    QPushButton *vlatchPollToggleBtn_;
    QTimer *vlatchPollTimer_;

    // Tab 2: DOS & Heavy DOS
    QSpinBox *dosCurrentSpin_;
    QSpinBox *dosTempSpin_;
    QSpinBox *dosHystSpin_;
    QSpinBox *heavyDosCurrentSpin_;
    QSpinBox *heavyDosTempSpin_;
    QSpinBox *heavyDosHystSpin_;
    QCheckBox *heavyDosDynCoCheck_;
    QCheckBox *heavyDosPeakEnableCheck_;
    QSpinBox *heavyDosPeakSpin_;

    // Tab 3: Ring DOS & Dyn EDC
    QSpinBox *ringDosECoresSpin_;
    QSpinBox *ringDosPThreadsSpin_;
    QCheckBox *ringDosHtCheck_;
    QLineEdit *ringDosCurrentEdit_;
    QLineEdit *ringDosLowRatioEdit_;
    QLineEdit *ringDosHighRatioEdit_;
    QLineEdit *ringDosSleepThreadsEdit_;
    QLineEdit *ringDosLowMvEdit_;
    QLineEdit *ringDosHighMvEdit_;
    QSpinBox *dynEdcSlotSpin_;
    QCheckBox *dynEdcEnableCheck_;
    QSpinBox *dynEdcCondSpin_;
    QSpinBox *dynEdcActionSpin_;
    QLabel *dynEdcCurrentLevelLabel_;
    QSpinBox *dynEdcT1Spin_;
    QSpinBox *dynEdcT2Spin_;
    QSpinBox *dynEdcV1Spin_;
    QSpinBox *dynEdcV2Spin_;
    QSpinBox *dynEdcV3Spin_;

    // Tab 4: Fan Control
    QLineEdit *fanHwmPortEdit_;
    QLabel *fanSioStatusLabel_;
    QComboBox *fanChannelCombo_;
    QLabel *fanLiveDutyLabel_;
    QLabel *fanLiveRpmLabel_;
    QLabel *fanLiveTempLabel_;
    QSpinBox *fanModeSpin_;
    QSpinBox *fanManualDutySpin_;
    QLabel *fanManualPctLabel_;
    std::array<QSpinBox *, 3> fanTempSrcSpins_;
    QCheckBox *fanTempCompCheck_;
    QCheckBox *fanSmartFan4Check_;
    std::array<QSpinBox *, 4> fanTempSpins_;
    std::array<QSpinBox *, 4> fanPwmSpins_;
    QSpinBox *fanCritTempSpin_;
    QSpinBox *fanCritDutySpin_;
    QCheckBox *fanCritDutyEnableCheck_;
    QSpinBox *fanTempTolSpin_;
    QSpinBox *fanCritTolSpin_;
    QSpinBox *fanStepUpTimeSpin_;
    QLabel *fanStepUpSpeedPctLabel_;
    QSpinBox *fanStepUpValSpin_;
    QSpinBox *fanStepDownTimeSpin_;
    QLabel *fanStepDownSpeedPctLabel_;
    QSpinBox *fanStepDownValSpin_;
    R9SimpleCurveWidget *fanCurvePlot_;

    // Tab 5: ADL MB
    QComboBox *adlBoardKindCombo_;
    std::array<QLabel *, 10> adlRailReadouts_;
    std::array<QLineEdit *, 10> adlRailEdits_;
    QLabel *adlTxVddqNameLabel_;
    std::array<QLabel *, 4> adlTuningReadouts_;
    std::array<QLineEdit *, 4> adlTuningEdits_;

    // Tab 6: ARL MB
    std::array<QLabel *, 11> arlRailReadouts_;
    std::array<QLineEdit *, 11> arlRailEdits_;
    std::array<QLabel *, 4> arlTuningReadouts_;
    std::array<QLineEdit *, 4> arlTuningEdits_;

    // Tab 7: NVL MB (+ VZEDC nvl_mb2, Tuners & VRM Module)
    QSpinBox *nvlCheckVrmSpin_;
    QCheckBox *nvlMaximusCheck_;
    QCheckBox *nvlMultiRailCheck_;
    QCheckBox *nvlVzedcModeCheck_;
    QLabel *nvlProbeStatusLabel_;
    QLabel *nvlCascaded1v8SocLabel_;
    std::array<QLineEdit *, 14> nvlRailEdits_;
    QLabel *nvlVccioQuietNameLabel_;
    QLabel *nvlVccioQuietValLabel_;
    QLabel *nvlVnnQuietNameLabel_;
    QLabel *nvlVnnQuietValLabel_;
    std::array<QLineEdit *, 5> nvlTuningEdits_;
    QLineEdit *nvlVMaxEdit_;
    QLineEdit *nvlVMinEdit_;
    QCheckBox *nvlTunerCuDie1Check_;
    QCheckBox *nvlTunerCuDie0Check_;
    QCheckBox *nvlTunerHubDieCheck_;
    QCheckBox *nvlTunerLn2Check_;
    QSpinBox *nvlTunerCuDie0BoostSpin_;
    QSpinBox *nvlTunerHubDieBoostSpin_;
    QSpinBox *nvlTunerCuDie1BoostSpin_;
    QSpinBox *nvlModVMinSpin_;
    QSpinBox *nvlModVMaxSpin_;
    QDoubleSpinBox *nvlModGamerLlSpin_;
    QSpinBox *nvlModIoutScaleSpin_;
    QSpinBox *nvlModTempScaleSpin_;
    QSpinBox *nvlModSlewUpSpin_;
    QSpinBox *nvlModSlewDownSpin_;

    // Tab 8: Offline Capture Table
    QTableWidget *captureTable_;
    QLabel *captureMetaLabel_;
};

// Convenience helper to mount both D04 panels into a QTabWidget.
void addR9D04Tabs(QTabWidget *tabs, const R9PanelLiveContext &ctx);

} } // namespace octool::gui
