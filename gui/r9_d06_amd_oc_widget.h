// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "core/r84_s03_amd_oc.h"
#include "core/r8_amd_gaps.h"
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
class QPlainTextEdit;
class QPushButton;
class QSpinBox;
class QTableWidget;
class QTabWidget;

namespace octool { namespace gui {

// Domain D06 GUI workbench (1:1 parity with `r9-amd-oc` across all 11 subcommands:
// detect, strix-pm, cpufunctions, percore-cppc, clkstretch, slip, bycore,
// xfr-sim, amdvf, granite-audit, tr5-fallback).
//
// Invariants:
// - ZERO hardware, file, or timer I/O during construction.
// - EVERY hardware write is gated by r9ConfirmHardwareWrite(...).
// - granite-audit ALWAYS displays and exports same_boot_verified=false and
//   mp5_commit_verified=false explicitly.
class R9D06AmdOcPanel : public QWidget {
    Q_OBJECT
public:
    explicit R9D06AmdOcPanel(const R9PanelLiveContext &ctx = R9PanelLiveContext(),
                             QWidget *parent = nullptr);
    ~R9D06AmdOcPanel() override;

    // Test & integration hooks (zero hardware I/O)
    void setSuppressDialogs(bool suppress);
    void setDefaultConfirmWhenSuppressed(bool allow);
    void setConfirmHook(R9ConfirmHook hook);
    void setSmuTransport(std::shared_ptr<core::R8AmdSmuTransport> smu);
    void setExecutionMode(core::R84S03Mode mode);
    void setLinuxSysCpuRoot(const QString &path);

    core::R84S03Mode executionMode() const;
    core::R8AmdExecMode gapsExecMode() const;

    // State & widget accessors
    QString statusText() const;
    int lastError() const { return lastError_; }
    QTabWidget *tabs() const { return tabs_; }
    R9SimpleCurveWidget *vfCurveWidget() const { return amdVfPlot_; }

    const core::R8AmdPlatformContext &platformContext() const { return platformCtx_; }
    const core::R8StrixHaloPmSnapshot &lastStrixPmSnapshot() const { return lastStrixPm_; }
    const core::R8AmdAm3View &lastAm3View() const { return lastAm3View_; }
    const core::PercoreCppcState &lastCppcState() const { return lastCppc_; }
    const core::ClkStretchDetector &clkStretchDetector() const { return stretchDetector_; }
    const core::SlipProfile &lastSlipProfile() const { return lastSlipProfile_; }
    bool slipOcActive() const { return slipOcActive_; }
    const core::XfrSimState &xfrSimState() const { return xfrState_; }
    const core::GranitePmRawAudit &lastGraniteAudit() const { return lastGraniteAudit_; }
    QString lastGraniteAuditJson() const { return lastGraniteAuditJson_; }
    const core::AmdVfWorkerPool &amdVfWorkerPool() const { return amdVfPool_; }
    const core::R8Tr5MbFirstResult &lastTr5FirstResult() const { return lastTr5First_; }
    const core::R8Tr5MbSecondResult &lastTr5SecondResult() const { return lastTr5Second_; }
    const core::R8Tr5MbBclkResult &lastTr5BclkResult() const { return lastTr5Bclk_; }
    const core::R8RwEcramWriteResult &lastRwEcramResult() const { return lastRwEcram_; }
    const core::PerCcxOcImaxWarnResult &lastImaxWarnResult() const { return lastImaxWarn_; }

    // Offline capture JSON load & workbench export
    bool loadOfflineCaptureJson(const QString &jsonText);
    bool loadOfflineCaptureFile(const QString &filePath);
    QString exportStateJson() const;
    bool exportStateJsonToFile(const QString &filePath = QString());

    // Direct programmatic helpers for Strix PM, Granite Audit & AMD V/F CSV
    bool exportStrixPmJson(const QString &filePath = QString());
    bool runGraniteAuditFromBytes(const std::vector<std::uint8_t> &bytes, std::uint32_t version);
    bool exportGraniteAuditJson(const QString &filePath = QString());
    core::AmdVfCsvExportResult exportAmdVfCsv(const QString &filePath = QString());

public slots:
    // Global toolbar
    void onModeChanged(int index);
    void onLoadCaptureClicked();
    void onExportStateClicked();

    // 1. detect
    bool probePlatformLive();
    void auditLaunchSlots();

    // 2. strix-pm
    bool readStrixHaloPmLive();

    // 3. cpufunctions
    bool applyCpuFuncTdcThm();
    bool applyCpuFuncLimits();
    bool applyCpuFuncOcEnable3();
    bool readCpuFuncImaxWarn();
    bool applyCpuFuncCurveOpt();
    bool applyCpuFuncFmax();
    bool toggleCpuFuncDynamicMem();
    bool applyCpuFuncOneCoreValid();
    bool sendCpuFuncSmnMailbox();
    bool triggerCpuFuncHotkey();
    void previewCpuFuncPerfBias();
    bool applyCpuFuncPerfBias();
    bool flushCpuFuncX3dCache();
    bool applyCpuFuncSkewRatios();
    bool applyCpuFuncCcxProfile();
    bool readCpuFuncFchBclk();
    bool applyCpuFuncFchBclk();
    bool applyCpuFuncPState();
    bool applyCpuFuncSmuio();
    bool runCpuFuncSmbusOp();
    bool applyCpuFuncAsusDram();

    // 4. percore-cppc
    bool readPercoreCppcLive();
    bool decodePercoreCppcOffline();
    bool writePercoreCppcLive();

    // 5. clkstretch
    void startClkStretch();
    void stopClkStretch();
    void resetClkStretch();
    bool sampleClkStretchLive();
    bool ingestClkStretchSample();
    bool ingestClkStretchBatch();

    // 6. slip
    bool parseSlipSavText();
    void serializeSlipSavText();
    bool stepSlipGovernorLive();

    // 7. bycore
    bool validateByCoreRules();
    bool evaluateByCoreLive();

    // 8. xfr-sim
    bool stepXfrTempGuardLive();
    void evaluateXfrModelsOffline();
    bool closeXfrSimAction();

    // 9. amdvf
    void updateAmdVfDispatchInfo();
    bool sampleAmdVfMsrLive();
    bool decodeAndPlotAmdVfMsrOffline();
    void evaluateAmdVfModelsOffline();
    void clearAmdVfCurve();
    void shutdownAmdVfPoolAction();
    void onExportAmdVfCsvClicked();

    // 10. granite-audit
    bool runGraniteAuditFromUi();
    void loadSyntheticGraniteZeroTable();
    void populateGraniteAuditTable();
    void onExportGraniteAuditClicked();

    // 11. tr5-fallback
    bool applyTr5FirstLive();
    bool applyTr5SecondLive();
    bool applyTr5BclkLive();
    bool applyRwEcramWriteLive();
    void showMbec1405Boundaries();

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    struct VfPlotPoint {
        QString label;
        QString rawHex;
        double freqMhz = 0.0;
        double vidMv = 0.0;
    };

    QWidget *buildDetectTab();
    QWidget *buildStrixPmTab();
    QWidget *buildCpuFunctionsTab();
    QWidget *buildPercoreCppcTab();
    QWidget *buildClkStretchTab();
    QWidget *buildSlipTab();
    QWidget *buildByCoreTab();
    QWidget *buildXfrSimTab();
    QWidget *buildAmdVfTab();
    QWidget *buildGraniteAuditTab();
    QWidget *buildTr5FallbackTab();

    core::R8AmdSmuTransport &activeSmu();
    bool confirmWrite(const QString &title, const QString &details);
    void setStatus(const QString &text, int err = 0);
    void updateTransportBadge();
    void syncPlatformContextFromUi();
    void syncPlatformContextToUi();
    void populateStrixPmTable();
    void updateCppcWriteFieldStates();
    void updateClkStretchUi();
    void updatePStatePreview();
    void rebuildAmdVfCurvePlot();
    void updateGraniteHonestyUi();
    void populateTr5FieldEvents(const QString &opName,
                                const std::vector<core::R8Tr5FieldEvent> &events,
                                const QString &summary);

    R9PanelLiveContext ctx_;
    bool defaultConfirmWhenSuppressed_ = true;
    R9ConfirmHook confirmHook_;
    std::shared_ptr<core::R8AmdSmuTransport> injectedSmu_;
    std::shared_ptr<core::R8AmdSmuTransport> busSmu_;
    bool hasLinuxSysCpuRootOverride_ = false;
    std::string linuxSysCpuRootOverride_;
    int lastError_ = 0;

    // Domain runtime states
    core::R8AmdPlatformContext platformCtx_;
    core::R8StrixHaloPmSnapshot lastStrixPm_;
    core::R8AmdAm3View lastAm3View_;
    bool dynamicMemState_ = false;
    core::PercoreCppcState lastCppc_;
    core::ClkStretchDetector stretchDetector_;
    core::SlipProfile lastSlipProfile_;
    bool slipOcActive_ = false;
    core::ByCoreGovernorState byCoreState_;
    core::PerCcxOcImaxWarnResult lastImaxWarn_;
    core::XfrSimState xfrState_;
    QVector<VfPlotPoint> amdVfPoints_;
    core::AmdVfWorkerPool amdVfPool_;
    core::GranitePmRawAudit lastGraniteAudit_;
    QString lastGraniteAuditJson_;
    core::R8Tr5MbFirstResult lastTr5First_;
    core::R8Tr5MbSecondResult lastTr5Second_;
    core::R8Tr5MbBclkResult lastTr5Bclk_;
    core::R8RwEcramWriteResult lastRwEcram_;

    // Top-level chrome
    QComboBox *modeCombo_ = nullptr;
    QSpinBox *cpuSpin_ = nullptr;
    QPushButton *loadCaptureBtn_ = nullptr;
    QPushButton *exportStateBtn_ = nullptr;
    QLabel *transportBadge_ = nullptr;
    QTabWidget *tabs_ = nullptr;
    QLabel *statusBanner_ = nullptr;

    // 1. detect tab widgets
    QPushButton *detectProbeBtn_ = nullptr;
    QPushButton *detectAuditBtn_ = nullptr;
    QCheckBox *detectIsAmdCheck_ = nullptr;
    QCheckBox *detectIsStrixCheck_ = nullptr;
    QCheckBox *detectIsGptCheck_ = nullptr;
    QCheckBox *detectIsShimadaCheck_ = nullptr;
    QCheckBox *detectIsGraniteCheck_ = nullptr;
    QCheckBox *detectIsPhoenixCheck_ = nullptr;
    QCheckBox *detectIsRaphaelCheck_ = nullptr;
    QCheckBox *detectIsTr5Check_ = nullptr;
    QSpinBox *detectLogicalCpusSpin_ = nullptr;
    QSpinBox *detectPhysicalCoresSpin_ = nullptr;
    QSpinBox *detectCcxCountSpin_ = nullptr;
    QLineEdit *detectBrandEdit_ = nullptr;
    QTableWidget *detectTable_ = nullptr;

    // 2. strix-pm tab widgets
    QLabel *strixHonestyBanner_ = nullptr;
    QLineEdit *strixPhysBaseEdit_ = nullptr;
    QSpinBox *strixCoresSpin_ = nullptr;
    QLineEdit *strixVersionEdit_ = nullptr;
    QPushButton *strixReadBtn_ = nullptr;
    QPushButton *strixExportJsonBtn_ = nullptr;
    QTableWidget *strixTable_ = nullptr;

    // 3. cpufunctions tab widgets
    QTabWidget *cpuFuncSubTabs_ = nullptr;
    // 3a. Per-CCX OC / CO / Fmax / One-Core
    QCheckBox *cfThmPathCheck_ = nullptr;
    QSpinBox *cfTdcValueSpin_ = nullptr;
    QPushButton *cfApplyTdcBtn_ = nullptr;
    QCheckBox *cfCoPerCoreCheck_ = nullptr;
    QSpinBox *cfCoCcdSpin_ = nullptr;
    QSpinBox *cfCoCoreSpin_ = nullptr;
    QSpinBox *cfCoValueSpin_ = nullptr;
    QPushButton *cfApplyCoBtn_ = nullptr;
    QSpinBox *cfFmaxSpin_ = nullptr;
    QPushButton *cfApplyFmaxBtn_ = nullptr;
    QPushButton *cfDynMemBtn_ = nullptr;
    QLabel *cfDynMemLbl_ = nullptr;
    // Wave 2 D06-R10-12 + R10-D0708-20: 6-field limits, oc-enable3, IMax rail warn
    QCheckBox *cfLimPptCheck_ = nullptr;
    QSpinBox *cfLimPptSpin_ = nullptr;
    QCheckBox *cfLimTdcCheck_ = nullptr;
    QSpinBox *cfLimTdcSpin_ = nullptr;
    QCheckBox *cfLimEdcCheck_ = nullptr;
    QSpinBox *cfLimEdcSpin_ = nullptr;
    QCheckBox *cfLimThmCheck_ = nullptr;
    QSpinBox *cfLimThmSpin_ = nullptr;
    QCheckBox *cfLimFmaxCheck_ = nullptr;
    QSpinBox *cfLimFmaxSpin_ = nullptr;
    QCheckBox *cfLimScalarCheck_ = nullptr;
    QSpinBox *cfLimScalarSpin_ = nullptr;
    QPushButton *cfApplyLimitsBtn_ = nullptr;
    QPushButton *cfOcEnable3Btn_ = nullptr;
    QLineEdit *cfImaxVrmTypeEdit_ = nullptr;
    QLineEdit *cfImaxAddrEdit_ = nullptr;
    QPushButton *cfReadImaxWarnBtn_ = nullptr;
    QLabel *cfImaxWarnLbl_ = nullptr;
    QSpinBox *cfOneCcdSpin_ = nullptr;
    QSpinBox *cfOneCcxSpin_ = nullptr;
    QSpinBox *cfOneCoreSpin_ = nullptr;
    QSpinBox *cfOneFreqSpin_ = nullptr;
    QCheckBox *cfOneSetVidCheck_ = nullptr;
    QSpinBox *cfOneVidSpin_ = nullptr;
    QPushButton *cfOneApplyBtn_ = nullptr;
    // 3b. SMN Mailbox & Hotkey
    QComboBox *cfSmnSubpanelCombo_ = nullptr;
    QComboBox *cfSmnPresetCombo_ = nullptr;
    QSpinBox *cfSmnComboIdxSpin_ = nullptr;
    QLineEdit *cfSmnCustomCmdEdit_ = nullptr;
    QLineEdit *cfSmnArgEdit_ = nullptr;
    QCheckBox *cfSmnFlagCheck_ = nullptr;
    QSpinBox *cfSmnCcdSpin_ = nullptr;
    QSpinBox *cfSmnCcxSpin_ = nullptr;
    QSpinBox *cfSmnCoreSpin_ = nullptr;
    QPushButton *cfSmnSendBtn_ = nullptr;
    QLabel *cfSmnReplyLbl_ = nullptr;
    QComboBox *cfHotkeyCombo_ = nullptr;
    QSpinBox *cfHotkeyMhzSpin_ = nullptr;
    QPushButton *cfHotkeyBtn_ = nullptr;
    // 3c. Perf Bias (16 presets) & standalone X3D Cache Flush
    QComboBox *cfPerfBiasCombo_ = nullptr;
    QPushButton *cfPerfBiasPreviewBtn_ = nullptr;
    QPushButton *cfPerfBiasApplyBtn_ = nullptr;
    QTableWidget *cfPerfBiasTable_ = nullptr;
    QSpinBox *cfFlushX3dWordsSpin_ = nullptr;
    QPushButton *cfFlushX3dBtn_ = nullptr;
    QLabel *cfFlushX3dLbl_ = nullptr;
    // 3d. Skew Ratios & CCX Profiles
    std::array<QSpinBox *, 4> cfSkewSpins_{{nullptr, nullptr, nullptr, nullptr}};
    QPushButton *cfApplySkewBtn_ = nullptr;
    QPlainTextEdit *cfCcxProfileEdit_ = nullptr;
    QPushButton *cfApplyCcxProfileBtn_ = nullptr;
    // 3e. BCLK / PStates / SMUIO / SMBus / ASUS DRAM
    QComboBox *cfBclkBackendCombo_ = nullptr;
    QDoubleSpinBox *cfBclkTargetSpin_ = nullptr;
    QDoubleSpinBox *cfBclkCurrentSpin_ = nullptr;
    QPushButton *cfBclkReadBtn_ = nullptr;
    QPushButton *cfBclkApplyBtn_ = nullptr;
    QSpinBox *cfPStateIdxSpin_ = nullptr;
    QCheckBox *cfPStateEnableCheck_ = nullptr;
    QSpinBox *cfPStateFidSpin_ = nullptr;
    QSpinBox *cfPStateDidSpin_ = nullptr;
    QSpinBox *cfPStateVidSpin_ = nullptr;
    QSpinBox *cfPStateFreqMhzSpin_ = nullptr;
    QSpinBox *cfPStateVidMvSpin_ = nullptr;
    QSpinBox *cfPStateIddSpin_ = nullptr;
    QLabel *cfPStatePreviewLbl_ = nullptr;
    QCheckBox *cfPStateCpbCheck_ = nullptr;
    QPushButton *cfPStateApplyBtn_ = nullptr;
    QSpinBox *cfSmuioBusSpin_ = nullptr;
    QSpinBox *cfSmuioDevSpin_ = nullptr;
    QSpinBox *cfSmuioFnSpin_ = nullptr;
    QLineEdit *cfSmuioOffEdit_ = nullptr;
    QSpinBox *cfSmuioBitPosSpin_ = nullptr;
    QSpinBox *cfSmuioBitWidthSpin_ = nullptr;
    QLineEdit *cfSmuioValEdit_ = nullptr;
    QPushButton *cfSmuioApplyBtn_ = nullptr;
    QComboBox *cfSmbPortCombo_ = nullptr;
    QCheckBox *cfSmbWriteCheck_ = nullptr;
    QLineEdit *cfSmbAddrEdit_ = nullptr;
    QLineEdit *cfSmbRegEdit_ = nullptr;
    QLineEdit *cfSmbValEdit_ = nullptr;
    QPushButton *cfSmbExecBtn_ = nullptr;
    QComboBox *cfAsusDramRailCombo_ = nullptr;
    QSpinBox *cfAsusDramMvSpin_ = nullptr;
    QPushButton *cfAsusDramApplyBtn_ = nullptr;

    // 4. percore-cppc tab widgets
    QSpinBox *cppcCpuSpin_ = nullptr;
    QPushButton *cppcReadBtn_ = nullptr;
    QLineEdit *cppcP0MsrEdit_ = nullptr;
    QLineEdit *cppcReqMsrEdit_ = nullptr;
    QCheckBox *cppcOfflineZen5Check_ = nullptr;
    QPushButton *cppcDecodeOfflineBtn_ = nullptr;
    QCheckBox *cppcUpdateMaxPerfCheck_ = nullptr;
    QCheckBox *cppcUseTargetMhzCheck_ = nullptr;
    QCheckBox *cppcUpdateNomPerfCheck_ = nullptr;
    QCheckBox *cppcUpdateDesPerfCheck_ = nullptr;
    QCheckBox *cppcUpdateEppCheck_ = nullptr;
    QSpinBox *cppcTargetMhzSpin_ = nullptr;
    QSpinBox *cppcMaxPerfSpin_ = nullptr;
    QSpinBox *cppcNomPerfSpin_ = nullptr;
    QSpinBox *cppcDesPerfSpin_ = nullptr;
    QSpinBox *cppcEppSpin_ = nullptr;
    QPushButton *cppcWriteBtn_ = nullptr;
    QLabel *cppcReadoutLbl_ = nullptr;

    // 5. clkstretch tab widgets
    QSpinBox *stretchCpuSpin_ = nullptr;
    QSpinBox *stretchLiveSamplesSpin_ = nullptr;
    QSpinBox *stretchLiveIntervalSpin_ = nullptr;
    QPushButton *stretchSampleLiveBtn_ = nullptr;
    QPushButton *stretchStartBtn_ = nullptr;
    QPushButton *stretchStopBtn_ = nullptr;
    QPushButton *stretchResetBtn_ = nullptr;
    QDoubleSpinBox *stretchC0Spin_ = nullptr;
    QDoubleSpinBox *stretchSetSpin_ = nullptr;
    QDoubleSpinBox *stretchEffSpin_ = nullptr;
    QPushButton *stretchIngestBtn_ = nullptr;
    QPlainTextEdit *stretchBatchEdit_ = nullptr;
    QPushButton *stretchBatchBtn_ = nullptr;
    QLabel *stretchSummaryLbl_ = nullptr;
    QTableWidget *stretchTable_ = nullptr;

    // 6. slip tab widgets
    QPlainTextEdit *slipSavEdit_ = nullptr;
    QSpinBox *slipVoltSpin_ = nullptr;
    QSpinBox *slipLoadThreshSpin_ = nullptr;
    QSpinBox *slipTempThreshSpin_ = nullptr;
    QCheckBox *slipManualCheck_ = nullptr;
    QPushButton *slipParseBtn_ = nullptr;
    QPushButton *slipSerializeBtn_ = nullptr;
    QDoubleSpinBox *slipLiveLoadSpin_ = nullptr;
    QDoubleSpinBox *slipLiveTempSpin_ = nullptr;
    QPushButton *slipStepBtn_ = nullptr;
    QLabel *slipReadoutLbl_ = nullptr;

    // 7. bycore tab widgets
    QPlainTextEdit *byCoreRulesEdit_ = nullptr;
    QPlainTextEdit *byCorePowerRulesEdit_ = nullptr;
    QPlainTextEdit *byCoreTempRulesEdit_ = nullptr;
    QSpinBox *byCoreCountSpin_ = nullptr;
    QDoubleSpinBox *byCorePowerSpin_ = nullptr;
    QLineEdit *byCoreC0Edit_ = nullptr;
    QLineEdit *byCoreTempsEdit_ = nullptr;
    QPushButton *byCoreValidateBtn_ = nullptr;
    QPushButton *byCoreEvalBtn_ = nullptr;
    QPlainTextEdit *byCoreLogEdit_ = nullptr;

    // 8. xfr-sim tab widgets
    QDoubleSpinBox *xfrTempSpin_ = nullptr;
    QPushButton *xfrStepGuardBtn_ = nullptr;
    QPushButton *xfrCloseBtn_ = nullptr;
    QCheckBox *xfrGt8Check_ = nullptr;
    QLineEdit *xfrFeaturesEdit_ = nullptr;
    QPushButton *xfrEvalBtn_ = nullptr;
    QLabel *xfrStateLbl_ = nullptr;
    QTableWidget *xfrModelTable_ = nullptr;

    // 9. amdvf tab widgets
    QComboBox *amdVfButtonCombo_ = nullptr;
    QLabel *amdVfDispatchLbl_ = nullptr;
    QPushButton *amdVfReadMsrBtn_ = nullptr;
    QLineEdit *amdVfRawMsrEdit_ = nullptr;
    QCheckBox *amdVfOfflineZen5Check_ = nullptr;
    QPushButton *amdVfDecodeMsrBtn_ = nullptr;
    QPushButton *amdVfClearPlotBtn_ = nullptr;
    QDoubleSpinBox *amdVfElapsedSpin_ = nullptr;
    QLineEdit *amdVfFeaturesEdit_ = nullptr;
    QPushButton *amdVfEvalModelsBtn_ = nullptr;
    QPushButton *amdVfShutdownWorkersBtn_ = nullptr;
    QPushButton *amdVfExportCsvBtn_ = nullptr;
    QLabel *amdVfModelLbl_ = nullptr;
    R9SimpleCurveWidget *amdVfPlot_ = nullptr;
    QTableWidget *amdVfTable_ = nullptr;

    // 10. granite-audit tab widgets
    QLabel *graniteHonestyBanner_ = nullptr;
    QLabel *graniteSameBootLbl_ = nullptr;
    QLabel *graniteMp5CommitLbl_ = nullptr;
    QComboBox *graniteVersionCombo_ = nullptr;
    QComboBox *graniteFilterCombo_ = nullptr;
    QPlainTextEdit *graniteRawHexEdit_ = nullptr;
    QPushButton *graniteAuditBtn_ = nullptr;
    QPushButton *graniteSynthZeroBtn_ = nullptr;
    QPushButton *graniteExportJsonBtn_ = nullptr;
    QLabel *graniteSummaryLbl_ = nullptr;
    QTableWidget *graniteTable_ = nullptr;

    // 11. tr5-fallback tab widgets
    QCheckBox *tr5UseMb2Check_ = nullptr;
    QCheckBox *tr5Probe6cCheck_ = nullptr;
    QCheckBox *tr5ProbeD2Check_ = nullptr;
    QCheckBox *tr5Probe88Check_ = nullptr;
    QCheckBox *tr5ProbeA0Check_ = nullptr;
    QCheckBox *tr5ParentLlCheck_ = nullptr;
    QCheckBox *tr5EnableCheck_ = nullptr;
    std::array<QLineEdit *, 12> tr5FirstEdits_{{nullptr, nullptr, nullptr, nullptr,
                                                nullptr, nullptr, nullptr, nullptr,
                                                nullptr, nullptr, nullptr, nullptr}};
    std::array<QLineEdit *, 8> tr5SecondEdits_{{nullptr, nullptr, nullptr, nullptr,
                                                nullptr, nullptr, nullptr, nullptr}};
    QLineEdit *tr5BclkClk1Edit_ = nullptr;
    QLineEdit *tr5BclkClk0Edit_ = nullptr;
    QLineEdit *tr5EcramOffEdit_ = nullptr;
    QLineEdit *tr5EcramValEdit_ = nullptr;
    QLineEdit *tr5EcramBankEdit_ = nullptr;
    QPushButton *tr5ApplyFirstBtn_ = nullptr;
    QPushButton *tr5ApplySecondBtn_ = nullptr;
    QPushButton *tr5ApplyBclkBtn_ = nullptr;
    QPushButton *tr5EcramWriteBtn_ = nullptr;
    QPushButton *tr5ShowMbecBtn_ = nullptr;
    QTableWidget *tr5ResultTable_ = nullptr;
};

} } // namespace octool::gui
