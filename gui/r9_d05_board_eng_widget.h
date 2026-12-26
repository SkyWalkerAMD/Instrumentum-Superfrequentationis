// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "core/r84_s02b_board_eng.h"
#include "r9_common_ui.h"

#include <QString>
#include <QWidget>

#include <array>
#include <cstddef>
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
class QTabWidget;
class QTableWidget;
class QTimer;

namespace octool { namespace gui {

// ============================================================================
// 1. R9D05BoardEngPanel (r9-board-eng: 15 Engineering/Bus/SIO/PECI/OSC Tools)
// ============================================================================
class R9D05BoardEngPanel : public QWidget {
    Q_OBJECT
public:
    explicit R9D05BoardEngPanel(const R9PanelLiveContext &ctx,
                                QWidget *parent = nullptr);
    ~R9D05BoardEngPanel() override;

    void setSuppressDialogs(bool suppress) { suppressDialogs_ = suppress; }
    void setConfirmHook(R9ConfirmHook hook) { confirmHook_ = std::move(hook); }

    // Optional transport/backend overrides for deterministic testing or custom adapters.
    void setEcSmbusOverride(core::IR84EcSmbusTransport *transport) { ecSmbOverride_ = transport; }
    void setPchSmbusOverride(core::IR84PchSmbusTransport *transport) { pchSmbOverride_ = transport; }
    void setSioOverride(core::IR84SioTransport *transport) { sioOverride_ = transport; }
    void setPeciOverride(core::IR84PeciTransport *transport) { peciOverride_ = transport; }
    void setSbRmiOverride(core::IR84SbRmiTransport *transport) { sbRmiOverride_ = transport; }
    void setLegacyVrmOverride(core::IR84LegacyVrmBackend *backend) { legacyVrmOverride_ = backend; }
    void setUsbOscOverride(core::IR84UsbOscTransport *osc);
    void setGetAcLlPlatformOverride(core::IR84GetAcLlPlatform *platform) { getAcLlPlatformOverride_ = platform; }

    // Offline capture JSON decoder (supports all 20 S02b actions + r9-board-eng aliases).
    bool loadOfflineCaptureJson(const QString &jsonText, QString *errorOut = nullptr);
    bool loadOfflineCaptureFile(const QString &path, QString *errorOut = nullptr);

    QString exportResultsCsv() const;
    QString exportResultsJson() const;

    // Programmatic offline helpers (also invoked by UI buttons).
    int loadUsbOscPlaybackCsvText(const QString &csvText, QString *detailOut = nullptr);
    int compareUsbOscCsvTexts(const QString &csvA, const QString &csvB, QString *detailOut = nullptr);
    int runBiosCapBuild(const QString &headerPath,
                        const QString &biosPath,
                        const QString &outPath,
                        std::size_t *writtenBytesOut = nullptr);
    int runSlipstreamInspect(const QString &biosPath, core::R84SlipstreamResult *out = nullptr);
    int runSlipstreamExtract(const QString &biosPath, const QString &ecOutPath);
    int runSlipstreamPatch(const QString &biosPath,
                           const QString &ecPath,
                           const QString &outPath,
                           const QString &overrideVer,
                           int overrideBrd,
                           core::R84SlipstreamResult *out = nullptr);
    int computeGetAcLlOffline(int targetVMv,
                              int minOscMv,
                              int minSioRawMv,
                              double maxCurrentA,
                              double *dcLlOut = nullptr,
                              double *acLlOut = nullptr);

    // Optional user-started telemetry poll timer (OFF by default, zero ctor I/O).
    void startTelemetryPoll(int intervalMs = 500);
    void stopTelemetryPoll();
    bool isPollingActive() const;

    int lastError() const { return lastError_; }
    QString statusText() const;
    QTabWidget *subTabs() const { return subTabs_; }
    QTableWidget *resultsTable() const { return resultsTable_; }
    R9SimpleCurveWidget *usbOscCurve() const { return usbOscCurve_; }
    R9SimpleCurveWidget *oscClampCurve() const { return oscClampCurve_; }
    QTimer *pollTimer() const { return pollTimer_; }
    const core::R84OscClampCurve &lastOscClampCurve() const { return lastOscClampCurve_; }
    const core::R84GetAcLlResult &lastGetAcLlResult() const { return lastGetAcLlResult_; }

public slots:
    // Top toolbar actions
    void onLoadCaptureClicked();
    void onExportJsonClicked();
    void onExportCsvClicked();
    void onTogglePollClicked();

    // 1. ecsmb
    int onEcSmbScan();
    int onEcSmbRead();
    int onEcSmbWrite();
    void onEcSmbSetBlockByte();

    // 2. pchsmb
    int onPchSmbScan();
    int onPchSmbRead();
    int onPchSmbWrite();
    void onPchSmbSetBlockByte();

    // 3. nct-sio
    int onNctSioInitAndPoll();
    int onNctSioReadCfg();
    int onNctSioWriteCfg();
    int onNctSioReadHwm();
    int onNctSioWriteHwm();
    int onNctSioScanSmb();
    int onNctSioReadSmb();
    int onNctSioWriteSmb();
    int onNctSioReadSmbCfg();
    int onNctSioWriteSmbCfg();

    // 4. peci
    void onPeciPresetChanged();
    int onPeciInit();
    int onPeciGetDib();
    int onPeciGetTemp();
    int onPeciCustomRead();
    int onPeciCustomWrite();
    int onPeciScanMsrs();

    // 5. sbrmi
    void onSbRmiProcessPresetChanged();
    void onSbRmiMailboxPresetChanged();
    int onSbRmiInit();
    int onSbRmiToggleTsi();
    int onSbRmiReadByte();
    int onSbRmiWriteByte();
    int onSbRmiSendMailbox();
    int onSbRmiSendProcessCall();
    int onSbRmiScanAddrs();

    // 6. clkgen
    int onClkGenRead();
    int onClkGenApplyN();
    int onClkGenApplyDiv();

    // 7. fivr
    int onFivrRefresh();
    int onFivrApplyTarget();

    // 8. ezvalues
    int onEzValuesExtract();
    int onEzValuesInsert();

    // 9. bios-cap
    void onBiosCapBrowseHeader();
    void onBiosCapBrowseBios();
    void onBiosCapBrowseOut();
    int onBiosCapBuild();

    // 10. legacy-vrm
    void onLegacyVrmModeChanged();
    int onLegacyVrmRefresh();
    int onLegacyVrmWriteEntry();

    // 11. mps2971
    void onMps2971LoadlineSpinChanged(int level);
    int onMps2971CheckGate();
    int onMps2971SetLoadline();
    int onMps2971SetVcore();
    int onMps2971DisableOcp();
    int onMps2971DisableOtp();

    // 12. usb-osc
    void onUsbOscSampleRateChanged(double rate);
    int onUsbOscProbeOpen();
    int onUsbOscSetSampleRate();
    int onUsbOscAcquire();
    int onUsbOscClose();
    void onUsbOscClearStats();
    void onUsbOscLoadPlaybackCsv();
    void onUsbOscFilterNotice();

    // 13. osc-clamp
    void onOscClampCheckBoardGate();
    int onOscClampComputeCurve();
    int onOscClampApplyDynamic();

    // 14. get-ac-ll
    int onGetAcLlLookupCometi();
    int onGetAcLlCompute();
    int onGetAcLlRunLive();

    // 15. slipstream-ec
    void onSlipstreamBrowseBios();
    void onSlipstreamBrowseEc();
    void onSlipstreamBrowseOut();
    int onSlipstreamInspect();
    int onSlipstreamExtract();
    int onSlipstreamPatch();

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onPollTimerTick();

private:
    bool confirmWrite(const QString &title, const QString &details);
    void setStatus(const QString &text, bool isError);
    void clearResults();
    void appendResultRow(const QString &subcommand,
                         const QString &field,
                         const QString &value,
                         const QString &detail = QString());

    core::R8Clock &activeClock();
    core::IR84EcSmbusTransport *activeEcSmbus();
    core::IR84PchSmbusTransport *activePchSmbus();
    core::IR84SioTransport *activeSio(int *initErrOut = nullptr);
    core::IR84PeciTransport *activePeci(int *initErrOut = nullptr);
    core::IR84SbRmiTransport *activeSbRmi(int *initErrOut = nullptr);
    core::IR84LegacyVrmBackend *activeLegacyVrm();
    core::IR84UsbOscTransport *activeUsbOsc();

    QWidget *buildEcSmbTab();
    QWidget *buildPchSmbTab();
    QWidget *buildNctSioTab();
    QWidget *buildPeciTab();
    QWidget *buildSbRmiTab();
    QWidget *buildClkGenTab();
    QWidget *buildFivrTab();
    QWidget *buildEzValuesTab();
    QWidget *buildBiosCapTab();
    QWidget *buildLegacyVrmTab();
    QWidget *buildMps2971Tab();
    QWidget *buildUsbOscTab();
    QWidget *buildOscClampTab();
    QWidget *buildGetAcLlTab();
    QWidget *buildSlipstreamTab();

    void refreshEcSmbBlockPreview();
    void refreshPchSmbBlockPreview();
    void updateUsbOscStatsUi();

    R9PanelLiveContext ctx_;
    bool suppressDialogs_;
    R9ConfirmHook confirmHook_;
    int lastError_;
    bool liveSioInitialized_;
    bool liveSbRmiInitialized_;

    core::R8SystemClock fallbackClock_;
    std::unique_ptr<core::IR84EcSmbusTransport> liveEcSmbAdapter_;
    std::unique_ptr<core::IR84PchSmbusTransport> livePchSmbAdapter_;
    std::unique_ptr<core::R84SioLowLevelTransport> liveSioTransport_;
    std::unique_ptr<core::R84SioPeciTransport> livePeciTransport_;
    std::unique_ptr<core::R84SioSbRmiTransport> liveSbRmiTransport_;
    std::unique_ptr<core::IR84LegacyVrmBackend> liveLegacyVrmAdapter_;
    std::unique_ptr<core::IR84UsbOscTransport> liveUsbOscAdapter_;

    core::IR84EcSmbusTransport *ecSmbOverride_;
    core::IR84PchSmbusTransport *pchSmbOverride_;
    core::IR84SioTransport *sioOverride_;
    core::IR84PeciTransport *peciOverride_;
    core::IR84SbRmiTransport *sbRmiOverride_;
    core::IR84LegacyVrmBackend *legacyVrmOverride_;
    core::IR84UsbOscTransport *usbOscOverride_;
    core::IR84GetAcLlPlatform *getAcLlPlatformOverride_;

    std::unique_ptr<core::R84UsbOscController> usbOscController_;
    std::array<std::uint8_t, 32> ecSmbBlockBuf_;
    std::array<std::uint8_t, 32> pchSmbBlockBuf_;
    core::R84OscClampCurve lastOscClampCurve_;
    core::R84GetAcLlResult lastGetAcLlResult_;

    // Shared shell widgets
    QLabel *statusBanner_;
    QPushButton *pollToggleBtn_;
    QTabWidget *subTabs_;
    QTableWidget *resultsTable_;
    QTimer *pollTimer_;

    // 1. EC SMBus widgets
    QComboBox *ecSmbPortCombo_;
    QComboBox *ecSmbProtoCombo_;
    QLineEdit *ecSmbAddrEdit_;
    QLineEdit *ecSmbCmdEdit_;
    QLineEdit *ecSmbValEdit_;
    QSpinBox *ecSmbCountSpin_;
    QCheckBox *ecSmbHexCheck_;
    QSpinBox *ecSmbBlockRowSpin_;
    QLineEdit *ecSmbBlockValEdit_;
    QPlainTextEdit *ecSmbBlockView_;

    // 2. PCH SMBus widgets
    QComboBox *pchSmbProtoCombo_;
    QLineEdit *pchSmbAddrEdit_;
    QLineEdit *pchSmbCmdEdit_;
    QLineEdit *pchSmbValEdit_;
    QSpinBox *pchSmbCountSpin_;
    QCheckBox *pchSmbHexCheck_;
    QSpinBox *pchSmbBlockRowSpin_;
    QLineEdit *pchSmbBlockValEdit_;
    QPlainTextEdit *pchSmbBlockView_;

    // 3. NCT SIO widgets
    QCheckBox *sioNvlCheck_;
    QCheckBox *sioEcPresentCheck_;
    QCheckBox *sioKoopCheck_;
    QCheckBox *sioItAsusCheck_;
    QLineEdit *sioLdnEdit_;
    QLineEdit *sioCfgRegEdit_;
    QLineEdit *sioCfgValEdit_;
    QSpinBox *sioHwmBankSpin_;
    QLineEdit *sioHwmRegEdit_;
    QLineEdit *sioHwmValEdit_;
    QComboBox *sioSmbProtoCombo_;
    QLineEdit *sioSmbAddrEdit_;
    QLineEdit *sioSmbRegEdit_;
    QLineEdit *sioSmbValEdit_;
    QComboBox *sioSmbCfgCombo_;
    QLineEdit *sioSmbCfgValEdit_;

    // 4. PECI widgets
    QComboBox *peciPresetCombo_;
    QCheckBox *peciWriteDirCheck_;
    QLineEdit *peciAddrEdit_;
    QLineEdit *peciCmdEdit_;
    QSpinBox *peciWrLenSpin_;
    QSpinBox *peciRdLenSpin_;
    QLineEdit *peciWrDataEdit_;
    QLineEdit *peciScanStartMsrEdit_;
    QLineEdit *peciScanEndMsrEdit_;
    QLabel *peciReplyLabel_;

    // 5. SB-RMI widgets
    QLineEdit *sbRmiAddrEdit_;
    QLineEdit *sbRmiRegEdit_;
    QLineEdit *sbRmiValEdit_;
    QSpinBox *sbRmiTsiMaskSpin_;
    QComboBox *sbRmiMbPresetCombo_;
    QLineEdit *sbRmiMbCmdEdit_;
    QLineEdit *sbRmiMbDataEdit_;
    QComboBox *sbRmiPcPresetCombo_;
    QLineEdit *sbRmiPcCmdEdit_;
    QLineEdit *sbRmiPcDataEdit_;
    QLabel *sbRmiReplyLabel_;

    // 6. ClockGen widgets
    QComboBox *clkGenModeCombo_;
    QSpinBox *clkGenNSpin_;
    QDoubleSpinBox *clkGenDivSpin_;
    QCheckBox *clkGenImmediateCheck_;
    QLabel *clkGenReadoutLabel_;

    // 7. FIVR VTargets widgets
    QComboBox *fivrDomainCombo_;
    QDoubleSpinBox *fivrTargetMvSpin_;
    QCheckBox *fivrResetRegCheck_;
    QLabel *fivrSummaryLabel_;

    // 8. EZ Values widgets
    QLineEdit *ezDwordEdit_;
    QSpinBox *ezStartBitSpin_;
    QSpinBox *ezEndOrWidthSpin_;
    QCheckBox *ezUseWidthCheck_;
    QLineEdit *ezInsertValEdit_;
    QLabel *ezOutputLabel_;

    // 9. BIOS CAP widgets
    QLineEdit *biosHeaderPathEdit_;
    QLineEdit *biosBinPathEdit_;
    QLineEdit *biosOutPathEdit_;
    QLabel *biosCapStatusLabel_;

    // 10. Legacy VRM widgets
    QComboBox *legacyVrmModeCombo_;
    QLineEdit *legacyVrmBoardEdit_;
    QSpinBox *legacyVrmPageSpin_;
    QSpinBox *legacyVrmCodeSpin_;
    QSpinBox *legacyVrmEntryIdxSpin_;
    QLineEdit *legacyVrmEntryValEdit_;
    QPushButton *legacyVrmWriteBtn_;
    QLabel *legacyVrmReadoutLabel_;

    // 11. MPS2971 widgets
    QSpinBox *mpsCheckVrmSpin_;
    QLineEdit *mpsAddrEdit_;
    QSpinBox *mpsLoadlineSpin_;
    QLabel *mpsLutLabel_;
    QSpinBox *mpsVcoreMvSpin_;

    // 12. USB OSC widgets
    QDoubleSpinBox *usbOscRateSpin_;
    QLabel *usbOscPrescalerLabel_;
    QSpinBox *usbOscSamplesSpin_;
    QDoubleSpinBox *usbOscMinThreshSpin_;
    QDoubleSpinBox *usbOscMaxThreshSpin_;
    QLabel *usbOscStatsLabel_;
    R9SimpleCurveWidget *usbOscCurve_;

    // 13. OSC-Clamp widgets
    QLineEdit *oscClampBoardEdit_;
    QCheckBox *oscClampAmdCheck_;
    QCheckBox *oscClampAdcFallbackCheck_;
    QDoubleSpinBox *oscClampColdMarginSpin_;
    QDoubleSpinBox *oscClampHotMarginSpin_;
    QDoubleSpinBox *oscClampHighVMarginSpin_;
    QDoubleSpinBox *oscClampLowVMarginSpin_;
    QLineEdit *oscClampLightVEdit_;
    QLineEdit *oscClampLightTEdit_;
    QLineEdit *oscClampHeavyVEdit_;
    QLineEdit *oscClampHeavyTEdit_;
    R9SimpleCurveWidget *oscClampCurve_;

    // 14. Get AC-LL widgets
    QSpinBox *acLlCheckVrmSpin_;
    QLineEdit *acLlEcF1Edit_;
    QSpinBox *acLlVrmRdLlSpin_;
    QSpinBox *acLlTargetVMvSpin_;
    QSpinBox *acLlMinOscMvSpin_;
    QSpinBox *acLlMinSioMvSpin_;
    QDoubleSpinBox *acLlMaxCurrentSpin_;
    QSpinBox *acLlPulseCountSpin_;
    QLabel *acLlResultLabel_;

    // 15. Slipstream EC widgets
    QLineEdit *slipBiosPathEdit_;
    QLineEdit *slipEcPathEdit_;
    QLineEdit *slipOutPathEdit_;
    QLineEdit *slipVerEdit_;
    QSpinBox *slipBrdSpin_;
    QLabel *slipStatusLabel_;
};

// ============================================================================
// 2. R9D05FlashEcPanel (r9-flashec: H01 Hard-Blocked Live Flash; Offline Only)
// ============================================================================
class R9D05FlashEcPanel : public QWidget {
    Q_OBJECT
public:
    explicit R9D05FlashEcPanel(const R9PanelLiveContext &ctx,
                               QWidget *parent = nullptr);
    ~R9D05FlashEcPanel() override;

    void setSuppressDialogs(bool suppress) { suppressDialogs_ = suppress; }

    int refreshPolicyStatus();
    int inspectRomBytes(const std::vector<std::uint8_t> &image, QString *errorOut = nullptr);
    int inspectRomFile(const QString &path, QString *errorOut = nullptr);
    int patchRomBytesOffline(const std::vector<std::uint8_t> &imageIn,
                             const std::string &overrideVer,
                             int overrideBrd,
                             bool setDontUpdateFlag,
                             std::vector<std::uint8_t> &imageOut,
                             core::R84FlashEcPatchResult *diagOut = nullptr);
    int patchRomFileOffline(const QString &inPath,
                            const QString &outPath,
                            QString *errorOut = nullptr);
    bool loadOfflineCaptureJson(const QString &jsonText, QString *errorOut = nullptr);

    // Explicitly verifies core H01 enforcement against any IR84VirtualFlashDevice.
    // Returns -EPERM with ZERO writes whenever !device.isOfflineMockDevice().
    int attemptFlashOnDevice(core::IR84VirtualFlashDevice &device,
                             const std::vector<std::uint8_t> &imageIn);

    QString exportResultsCsv() const;
    QString exportResultsJson() const;

    int lastError() const { return lastError_; }
    unsigned liveBlockAttempts() const { return liveBlockAttempts_; }
    QString statusText() const;
    QLabel *safetyBanner() const { return safetyBanner_; }
    QPushButton *liveFlashButton() const { return liveFlashBtn_; }
    QTableWidget *resultsTable() const { return resultsTable_; }

public slots:
    // H01 CRITICAL INVARIANT: ALWAYS returns -EPERM with ZERO bus calls!
    int attemptLiveHardwareFlash();

    void onStatusClicked();
    void onBrowseInputClicked();
    void onBrowseOutputClicked();
    void onInspectClicked();
    void onPatchOfflineClicked();
    void onLoadCaptureClicked();
    void onExportJsonClicked();
    void onExportCsvClicked();

private:
    void setStatus(const QString &text, bool isError);
    void clearResults();
    void appendResultRow(const QString &section,
                         const QString &field,
                         const QString &value,
                         const QString &detail = QString());

    R9PanelLiveContext ctx_;
    bool suppressDialogs_;
    int lastError_;
    unsigned liveBlockAttempts_;

    QLabel *safetyBanner_;
    QLabel *statusBanner_;
    QLineEdit *inputRomPathEdit_;
    QLineEdit *outputRomPathEdit_;
    QLineEdit *overrideVerEdit_;
    QSpinBox *overrideBrdSpin_;
    QCheckBox *dontUpdateCheck_;
    QPushButton *liveFlashBtn_;
    QTableWidget *resultsTable_;
};

// Convenience mount helper for Wave 3 integration.
void addR9D05Tabs(QTabWidget *tabs, const R9PanelLiveContext &ctx);

} } // namespace octool::gui
