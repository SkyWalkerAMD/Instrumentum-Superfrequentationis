// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "core/r84_s10_i3c.h"
#include "r9_common_ui.h"

#include <QString>
#include <QStringList>
#include <QWidget>

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

class QCheckBox;
class QCloseEvent;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QRadioButton;
class QSpinBox;
class QStackedWidget;
class QTabWidget;
class QTableWidget;
class QTimer;

namespace octool { namespace gui {

// Result of evaluating a spreadsheet cell formula (pure QtCore/C++11, bounded).
struct R9D13FormulaResult {
    bool ok;
    double value;
    QString errorCode;

    R9D13FormulaResult() : ok(false), value(0.0) {}
};

// ============================================================================
// Domain D13 (r84_s10_i3c): I3C Master/Slave Wizard, Bus Analyzer & Spreadsheet
// 1:1 GUI parity with CLI `r9-i3c` covering all 10 subcommands:
//   wizard, master-init, master-tx, master-ccc,
//   slave-status, slave-tx, slave-rx,
//   grid, decode-error, decode-entdaa
//
// Invariants:
//   - ZERO hardware/UART/I2C/file/timer I/O in constructor.
//   - ALL live bus writes gated with r9ConfirmHardwareWrite(...).
//   - Pure QtCore/QtGui/QtWidgets only (Qt 5.12+ safe, strict C++11).
// ============================================================================
class R9D13I3cSuitePanel : public QWidget {
    Q_OBJECT
public:
    enum GridBufferIndex {
        GridMasterWr = 0,
        GridMasterRd = 1,
        GridSlaveTx = 2,
        GridSlaveRx = 3
    };

    explicit R9D13I3cSuitePanel(const R9PanelLiveContext &ctx = R9PanelLiveContext(),
                                 QWidget *parent = nullptr);
    ~R9D13I3cSuitePanel() override;

    // Context, transport injection & headless test hooks
    const R9PanelLiveContext &liveContext() const { return ctx_; }
    void setConfirmHook(R9ConfirmHook hook);
    void setSuppressDialogs(bool suppress);
    void setDefaultConfirmWhenSuppressed(bool allow);
    void setI3cUartTransport(std::shared_ptr<core::R8I3cUartTransport> uart);
    void setI2cDevTransport(std::shared_ptr<core::R8SmbusI2cTransport> i2cDev);
    void setProtocolMode(core::R84S10Mode mode);
    core::R84S10Mode protocolMode() const { return protocolMode_; }
    void setAckWaitBudget(std::uint64_t maxWaitUs,
                          std::uint32_t pollDelayUs = core::R8I3cMasterController::kDefaultAckPollDelayUs);

    // Connection & monitoring state
    bool isUartConnected() const;
    bool isMonitorPollingActive() const;
    QTimer *monitorTimer() const { return monitorTimer_; }
    QString statusText() const;
    QString busLogText() const;
    int lastError() const { return lastError_; }

    // Sub-tab accessors
    QTabWidget *suiteTabs() const { return suiteTabs_; }
    QTableWidget *gridTable() const { return gridTable_; }
    QTableWidget *slaveStatusTable() const { return slaveStatusTable_; }
    QTableWidget *entdaaTable() const { return entdaaTable_; }
    QLabel *statusBanner() const { return statusBanner_; }

    // Core model accessors
    const core::R8I3cSelectionKit &activeKit() const { return activeKit_; }
    const core::R8I3cWizardSession *wizardSession() const { return wizardSession_.get(); }
    const core::R8I3cMasterBusCharacteristics &lastMasterBusChar() const { return lastMasterBusChar_; }
    const core::R8I3cMasterStatus &lastMasterStatus() const { return lastMasterStatus_; }
    const core::R8I3cSlaveStatus &lastSlaveStatus() const { return lastSlaveStatus_; }
    const core::R8I3cErrorDecodeResult &lastErrorDecode() const { return lastErrorDecode_; }
    const core::R8I3cEntdaaDescriptor &lastEntdaaDecode() const { return lastEntdaaDecode_; }
    const core::R8I3cRegisterGrid &registerGrid(int bufferIndex) const;
    int currentGridBufferIndex() const { return currentGridBuffer_; }
    QString cellFormula(int bufferIndex, int row, int col) const;

    // 1. UART Transport & Monitor helpers
    int scanUartDevices();
    int connectUart();
    void disconnectUart();
    void setMonitorPollingEnabled(bool enabled);
    void stepMonitorOnce();

    // 2. Wizard subcommand (`wizard`)
    void resetWizard(core::R8I3cWizardKind kind = core::R8I3cWizardKind::Full);
    core::R8I3cWizardPageId advanceWizard();
    void completeWizard();
    void cancelWizard();
    void applyWizardKitToControllers();
    QString exportWizardKitJson() const;

    // 3. Master Init subcommand (`master-init`, live writes gated)
    int runMasterConfigure();
    int runMasterInitialize();
    int runMasterBusInit34();
    int runMasterCccReset();
    int runMasterSetAasa();
    int runMasterEntdaa();
    int runMasterResetStaticCount();
    int runMasterForceMode(bool enable);
    int runMasterUpdateHjRoleIbi();
    // Read-only Master discovery & status queries
    int runMasterGetBusChar();
    int runMasterUpdateStatus();
    int runMasterStaticScan();
    int runMasterI3cScan();
    int runI2cDevProbe();
    // Role relinquish (S10-B8 RAII SlaveOnly wizard)
    bool requestMasterRoleRelinquish();

    // 4. Master TX subcommand (`master-tx`, live writes gated)
    QString previewMasterTxFrame();
    int executeMasterTx();

    // 5. Master CCC subcommand (`master-ccc`, live writes gated)
    QString previewMasterCccFrame();
    int executeMasterCcc();

    // 6. Slave Status subcommand (`slave-status`, read-only live + offline hex)
    int readLiveSlaveStatus();
    bool decodeOfflineSlaveStatusHex(const QString &hexText);

    // 7. Slave TX & Control subcommand (`slave-tx`, live writes gated)
    QString previewSlaveTxFrame();
    int executeSlaveTxChunk();
    int executeSlaveWriteFullTx256();
    int runSlaveConfigure();
    int runSlaveInitConfig();
    int runSlaveHotJoin(bool enable);
    int runSlaveRequestMastership();
    bool beginSlaveSwitchToMaster();

    // 8. Slave RX subcommand (`slave-rx`, read-only live)
    int readSlaveRxChunk();
    int readSlaveFullRx256();
    int pollSlaveEventsOnce();

    // 9. Spreadsheet & Register Grid subcommand (`grid`, CSV/JSON + formulas)
    void setGridBufferIndex(int bufferIndex);
    void setGridViewMode(core::R8I3cGridViewMode mode);
    bool setGridCellInput(int row, int col, const QString &input);
    void recalculateGridFormulas();
    bool loadGridHexBytes(const QString &hexText);
    QString dumpGridHexBytes() const;
    QString exportGridToCsv() const;
    bool importGridFromCsv(const QString &csvText);
    QString exportGridToJson() const;
    bool importGridFromJson(const QString &jsonText);
    bool exportGridToCsvFile(const QString &filePath = QString());
    bool importGridFromCsvFile(const QString &filePath = QString());
    bool exportGridToJsonFile(const QString &filePath = QString());
    bool importGridFromJsonFile(const QString &filePath = QString());

    // 10. Protocol Decoders (`decode-error`, `decode-entdaa`) & Offline Capture
    bool decodeErrorMaskHex(const QString &maskHex);
    bool decodeEntdaaHex(const QString &frameHex);
    bool decodeRawRxFrameHex(const QString &frameHex);
    bool loadOfflineCaptureJson(const QString &jsonText);
    bool loadOfflineCaptureFile(const QString &filePath = QString());
    QString exportSuiteSnapshotJson() const;

    // Pure formula evaluator helper (also directly unit-testable)
    R9D13FormulaResult evaluateFormulaForActiveGrid(const QString &formulaText,
                                                    int originRow = -1,
                                                    int originCol = -1) const;

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onMonitorTimeout();
    void onProtocolModeChanged(int index);
    void onWizardKindChanged(int index);
    void onWizardRoleToggled();
    void onMasterCccChanged(int index);
    void onMasterModeChanged(int index);
    void onGridBufferChanged(int index);
    void onGridViewModeChanged(int index);
    void onGridCellChanged(int row, int col);
    void onGridCellSelected(int row, int col);
    void onGridFormulaApplyClicked();

private:
    void buildUi();
    QWidget *buildToolbar();
    QWidget *buildWizardTab();
    QWidget *buildMasterTab();
    QWidget *buildSlaveTab();
    QWidget *buildGridTab();
    QWidget *buildDecoderTab();

    bool ensureLiveControllers(QString *reasonOut = nullptr);
    void teardownLiveControllers();
    void recreateControllersKeepingSession();
    bool confirmBusWrite(const QString &actionTitle, const QString &details);
    void setBanner(const QString &text, bool isError = false);
    void appendLog(const QString &line);
    void updateConnectionLabels();

    // Wizard helpers
    void syncUiFromWizard();
    void captureWizardUiIntoKit();
    void updateWizardSummaryText();

    // Master & Slave UI sync helpers
    void updateMasterBusReadout();
    void populateSlaveStatusTable(const core::R8I3cSlaveStatus &st);
    void populateEntdaaTable(const core::R8I3cEntdaaDescriptor &desc);
    void populateErrorReferenceTable();
    void applyMasterEventSummary(const core::R8I3cMasterEventSummary &summary);
    void applySlaveEventSummary(const core::R8I3cSlaveEventSummary &summary);

    // Grid & Formula helpers
    core::R8I3cRegisterGrid &activeGrid();
    const core::R8I3cRegisterGrid &activeGrid() const;
    void syncGridTableFromCore();
    void syncGridToController(int bufferIndex);
    void syncControllerToGrid(int bufferIndex);
    R9D13FormulaResult evalFormulaRecursive(const QString &formulaText,
                                            std::vector<std::pair<int, int> > &stack,
                                            int depth) const;
    R9D13FormulaResult evalCellValueRecursive(int row,
                                              int col,
                                              std::vector<std::pair<int, int> > &stack,
                                              int depth) const;
    static std::uint32_t cellWidthMask(core::R8I3cGridViewMode mode);

    // Context & transport ownership (declared in dependency order: ctx_ destroyed LAST)
    R9PanelLiveContext ctx_;
    bool suppressDialogs_;
    bool defaultConfirmWhenSuppressed_;
    R9ConfirmHook confirmHook_;
    core::R84S10Mode protocolMode_;
    std::uint64_t maxAckWaitUs_;
    std::uint32_t ackPollDelayUs_;

    std::unique_ptr<core::R8I3cUartSession> uartSession_;
    std::unique_ptr<core::R8I3cMasterController> masterCtrl_;
    std::unique_ptr<core::R8I3cSlaveController> slaveCtrl_;

    // Standalone state usable in both live and offline modes
    core::R8I3cSelectionKit activeKit_;
    std::unique_ptr<core::R8I3cWizardSession> wizardSession_;
    core::R8I3cMasterBusCharacteristics lastMasterBusChar_;
    core::R8I3cMasterStatus lastMasterStatus_;
    core::R8I3cSlaveStatus lastSlaveStatus_;
    core::R8I3cErrorDecodeResult lastErrorDecode_;
    core::R8I3cEntdaaDescriptor lastEntdaaDecode_;
    std::vector<std::uint8_t> lastStaticScan_;
    std::vector<std::uint8_t> lastI3cScan_;
    std::vector<std::string> lastBusInitSteps_;

    // 4 register grids (Master Wr/Rd 64 B, Slave TX/RX 256 B) + formula overlays
    core::R8I3cRegisterGrid masterWrGrid_;
    core::R8I3cRegisterGrid masterRdGrid_;
    core::R8I3cRegisterGrid slaveTxGrid_;
    core::R8I3cRegisterGrid slaveRxGrid_;
    std::array<std::map<std::pair<int, int>, QString>, 4> cellFormulas_;
    int currentGridBuffer_;
    bool updatingGridUi_;
    bool updatingWizardUi_;
    int lastError_;

    // Top-level widgets
    QLabel *statusBanner_ = nullptr;
    QLabel *connStateLabel_ = nullptr;
    QComboBox *uartDeviceCombo_ = nullptr;
    QLineEdit *uartVidEdit_ = nullptr;
    QLineEdit *uartPidEdit_ = nullptr;
    QSpinBox *uartBaudSpin_ = nullptr;
    QSpinBox *uartTimeoutSpin_ = nullptr;
    QPushButton *scanUartBtn_ = nullptr;
    QPushButton *connectUartBtn_ = nullptr;
    QPushButton *disconnectUartBtn_ = nullptr;
    QComboBox *policyModeCombo_ = nullptr;
    QCheckBox *monitorEnableCheck_ = nullptr;
    QPushButton *monitorStepBtn_ = nullptr;
    QPushButton *loadCaptureBtn_ = nullptr;
    QPushButton *exportSnapshotBtn_ = nullptr;
    QTabWidget *suiteTabs_ = nullptr;
    QPlainTextEdit *busLogEdit_ = nullptr;
    QTimer *monitorTimer_ = nullptr;

    // Tab 0: Wizard widgets
    QComboBox *wizKindCombo_ = nullptr;
    QLabel *wizPagePathLabel_ = nullptr;
    QLabel *wizLaunchTargetLabel_ = nullptr;
    QStackedWidget *wizStack_ = nullptr;
    QRadioButton *wizMasterRadio_ = nullptr;
    QRadioButton *wizSlaveRadio_ = nullptr;
    QLineEdit *wizStaticStartEdit_ = nullptr;
    QLineEdit *wizStaticEndEdit_ = nullptr;
    QComboBox *wizHjPolicyCombo_ = nullptr;
    QComboBox *wizReqMasterPolicyCombo_ = nullptr;
    QComboBox *wizIbiPolicyCombo_ = nullptr;
    QLineEdit *wizMasterBcrEdit_ = nullptr;
    QComboBox *wizMasterDcrCombo_ = nullptr;
    QLineEdit *wizMasterStaticAddrEdit_ = nullptr;
    QCheckBox *wizEditorialRevCheck_ = nullptr;
    QSpinBox *wizMinorVerSpin_ = nullptr;
    QSpinBox *wizMaxWrSpin_ = nullptr;
    QSpinBox *wizMaxRdSpin_ = nullptr;
    QSpinBox *wizIbiLenSpin_ = nullptr;
    QComboBox *wizSyncUnitCombo_ = nullptr;
    QSpinBox *wizSyncDelaySpin_ = nullptr;
    QSpinBox *wizRepPeriodSpin_ = nullptr;
    QComboBox *wizXsyncOdrCombo_ = nullptr;
    QCheckBox *wizAllowIbiCheck_ = nullptr;
    QCheckBox *wizAllowReqMasterCheck_ = nullptr;
    QCheckBox *wizAllowHjCheck_ = nullptr;
    QCheckBox *wizSpikeFilterCheck_ = nullptr;
    QCheckBox *wizCleanBusInitCheck_ = nullptr;
    QLineEdit *wizSlaveStaticAddrEdit_ = nullptr;
    QCheckBox *wizSlaveHdrDdrCheck_ = nullptr;
    QLineEdit *wizSlaveBcrEdit_ = nullptr;
    QLineEdit *wizSlaveDcrEdit_ = nullptr;
    QSpinBox *wizSlaveIbiLenSpin_ = nullptr;
    QLineEdit *wizSlaveSensorMandEdit_ = nullptr;
    QDoubleSpinBox *wizSlaveIntOscSpin_ = nullptr;
    QDoubleSpinBox *wizSlaveInaccSpin_ = nullptr;
    QSpinBox *wizSlaveMaxWrSpin_ = nullptr;
    QSpinBox *wizSlaveMaxRdSpin_ = nullptr;
    QSpinBox *wizSlaveTurnaroundSpin_ = nullptr;
    QCheckBox *wizSlaveSpikeCheck_ = nullptr;
    QLineEdit *wizPidMfgEdit_ = nullptr;
    QCheckBox *wizPidRandomCheck_ = nullptr;
    QLineEdit *wizPidPartEdit_ = nullptr;
    QSpinBox *wizPidInstSpin_ = nullptr;
    QLineEdit *wizPidDescEdit_ = nullptr;
    QCheckBox *wizImpersonateCheck_ = nullptr;
    QLineEdit *wizImpersonateAddrEdit_ = nullptr;
    QPlainTextEdit *wizSummaryEdit_ = nullptr;
    QPushButton *wizResetBtn_ = nullptr;
    QPushButton *wizNextBtn_ = nullptr;
    QPushButton *wizCompleteBtn_ = nullptr;
    QPushButton *wizCancelBtn_ = nullptr;
    QPushButton *wizApplyKitBtn_ = nullptr;

    // Tab 1: Master Console widgets
    QPushButton *masterCfgBtn_ = nullptr;
    QPushButton *masterInitBtn_ = nullptr;
    QPushButton *masterBusInit34Btn_ = nullptr;
    QPushButton *masterRstdaaBtn_ = nullptr;
    QPushButton *masterSetAasaBtn_ = nullptr;
    QPushButton *masterEntdaaBtn_ = nullptr;
    QPushButton *masterResetStaticBtn_ = nullptr;
    QCheckBox *masterForceModeCheck_ = nullptr;
    QPushButton *masterForceApplyBtn_ = nullptr;
    QPushButton *masterUpdateHjIbiBtn_ = nullptr;
    QPushButton *masterGetBusCharBtn_ = nullptr;
    QPushButton *masterUpdateStatusBtn_ = nullptr;
    QPushButton *masterStaticScanBtn_ = nullptr;
    QPushButton *masterI3cScanBtn_ = nullptr;
    QPushButton *masterI2cProbeBtn_ = nullptr;
    QPushButton *masterRelinquishBtn_ = nullptr;
    QLabel *masterBusReadoutLabel_ = nullptr;

    QComboBox *masterTransportCombo_ = nullptr;
    QComboBox *masterModeCombo_ = nullptr;
    QCheckBox *masterIsI2cCheck_ = nullptr;
    QLineEdit *masterAddrEdit_ = nullptr;
    QLineEdit *masterCmdEdit_ = nullptr;
    QSpinBox *masterWrLenSpin_ = nullptr;
    QSpinBox *masterRdLenSpin_ = nullptr;
    QLineEdit *masterWrPayloadEdit_ = nullptr;
    QLineEdit *masterFramePreviewEdit_ = nullptr;
    QPushButton *masterTxPreviewBtn_ = nullptr;
    QPushButton *masterTxExecBtn_ = nullptr;

    QComboBox *masterCccCombo_ = nullptr;
    QCheckBox *masterUseDefByteCheck_ = nullptr;
    QComboBox *masterDefByteCombo_ = nullptr;
    QLineEdit *masterCccAddrEdit_ = nullptr;
    QSpinBox *masterCccWrLenSpin_ = nullptr;
    QSpinBox *masterCccRdLenSpin_ = nullptr;
    QLineEdit *masterCccPayloadEdit_ = nullptr;
    QLineEdit *masterCccPreviewEdit_ = nullptr;
    QPushButton *masterCccPreviewBtn_ = nullptr;
    QPushButton *masterCccSendBtn_ = nullptr;

    // Tab 2: Slave Console widgets
    QPushButton *slaveCfgBtn_ = nullptr;
    QPushButton *slaveInitCfgBtn_ = nullptr;
    QCheckBox *slaveHotJoinCheck_ = nullptr;
    QPushButton *slaveHotJoinBtn_ = nullptr;
    QPushButton *slaveReqMasterBtn_ = nullptr;
    QPushButton *slaveSwitchMasterBtn_ = nullptr;
    QPushButton *slaveReadStatusBtn_ = nullptr;
    QLineEdit *slaveOfflineStatusHexEdit_ = nullptr;
    QPushButton *slaveDecodeStatusBtn_ = nullptr;
    QTableWidget *slaveStatusTable_ = nullptr;
    QSpinBox *slaveTxOffsetSpin_ = nullptr;
    QLineEdit *slaveTxPayloadEdit_ = nullptr;
    QLineEdit *slaveTxPreviewEdit_ = nullptr;
    QPushButton *slaveTxPreviewBtn_ = nullptr;
    QPushButton *slaveTxWriteBtn_ = nullptr;
    QPushButton *slaveTxWrite256Btn_ = nullptr;
    QSpinBox *slaveRxOffsetSpin_ = nullptr;
    QSpinBox *slaveRxLenSpin_ = nullptr;
    QLineEdit *slaveRxOutputEdit_ = nullptr;
    QPushButton *slaveRxReadBtn_ = nullptr;
    QPushButton *slaveRxRead256Btn_ = nullptr;
    QPushButton *slavePollEventsBtn_ = nullptr;

    // Tab 3: Spreadsheet & Register Grid widgets
    QComboBox *gridBufferCombo_ = nullptr;
    QComboBox *gridViewModeCombo_ = nullptr;
    QLabel *gridCellCoordLabel_ = nullptr;
    QLineEdit *gridFormulaEdit_ = nullptr;
    QPushButton *gridFormulaApplyBtn_ = nullptr;
    QPushButton *gridRecalcBtn_ = nullptr;
    QLineEdit *gridRawHexEdit_ = nullptr;
    QPushButton *gridLoadHexBtn_ = nullptr;
    QPushButton *gridDumpHexBtn_ = nullptr;
    QPushButton *gridImportCsvBtn_ = nullptr;
    QPushButton *gridExportCsvBtn_ = nullptr;
    QPushButton *gridImportJsonBtn_ = nullptr;
    QPushButton *gridExportJsonBtn_ = nullptr;
    QTableWidget *gridTable_ = nullptr;

    // Tab 4: Protocol Decoder widgets
    QLineEdit *errMaskEdit_ = nullptr;
    QPushButton *errDecodeBtn_ = nullptr;
    QPlainTextEdit *errResultEdit_ = nullptr;
    QTableWidget *errRefTable_ = nullptr;
    QLineEdit *entdaaHexEdit_ = nullptr;
    QPushButton *entdaaSampleBtn_ = nullptr;
    QPushButton *entdaaDecodeBtn_ = nullptr;
    QTableWidget *entdaaTable_ = nullptr;
    QPlainTextEdit *entdaaLogEdit_ = nullptr;
    QLineEdit *rawRxFrameEdit_ = nullptr;
    QPushButton *rawRxDecodeBtn_ = nullptr;
    QPlainTextEdit *rawRxResultEdit_ = nullptr;
};

// Convenience tab-mount helper for Wave 3 integrator.
R9D13I3cSuitePanel *addR9D13Tabs(QTabWidget *tabs, const R9PanelLiveContext &ctx);

} } // namespace octool::gui
