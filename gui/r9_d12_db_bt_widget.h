// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "r9_common_ui.h"
#include "core/r84_s08_s09_db_bt.h"

#include <QString>
#include <QWidget>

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
// Domain D12 Panel 1: R9D12DbQueryPanel
// 1:1 GUI parity with `r9-db-query`:
//   diesense, eff-eval, intelvf, hedt-query, intel-client
// Pure QtCore / QtGui / QtWidgets ONLY (zero external chart/BT/serial modules).
// ZERO hardware, file, or timer I/O during construction.
// ============================================================================
class R9D12DbQueryPanel : public QWidget {
    Q_OBJECT
public:
    explicit R9D12DbQueryPanel(const R9PanelLiveContext &ctx = R9PanelLiveContext(),
                               QWidget *parent = nullptr);
    ~R9D12DbQueryPanel() override;

    // Headless testing & live/offline injection hooks.
    void setConfirmHook(R9ConfirmHook hook);
    void setSuppressDialogs(bool suppress);
    void setDefaultConfirmWhenSuppressed(bool allow);
    void setSampleSource(std::shared_ptr<core::R8SampleSource> sampler);
    void setCsvSource(std::shared_ptr<core::R8CsvFileSource> csvSource);

    // State & diagnostic accessors.
    core::R84S08S09Policy currentPolicy() const;
    bool isLiveHardwareMode() const;
    QString statusText() const;
    QString logText() const;
    const QString &lastDialogTitle() const { return lastDialogTitle_; }
    const QString &lastDialogMessage() const { return lastDialogMessage_; }
    const QString &lastGeneratedVidCsv() const { return lastGeneratedVidCsv_; }
    R9SimpleCurveWidget *curveWidget() const { return curveWidget_; }
    QTableWidget *resultsTable() const { return resultsTable_; }
    QTabWidget *subTabs() const { return subTabs_; }

    // Programmatic parity operations (1:1 with r9-db-query subcommands).
    core::R84DieSenseResult runDieSensePredict();
    int runDieSenseSweep();
    core::R84EffResult runEffEval();
    core::R84IntelVfPlotResult runIntelVf(bool avxOverride, bool useAvxOverride = false);
    int runIntelVfCompare();
    core::R84HedtOutputsResult runHedtOutputs();
    core::R84HedtVfCurveResult runHedtCheckVfs();
    core::R84HedtX2999Result runHedtX2999(core::R84HedtX2999Mode mode);
    void clearHedtDisplays();
    core::R84IntelClientGetResult runIntelClientGet();
    core::R84IntelClientPlotResult runIntelClientPlot();
    void resetIntelClientSession();

    // Local CSV / JSON dataset loader & table exporters.
    bool loadDatasetFile(const QString &filePath);
    bool loadDatasetJsonText(const QString &jsonText, const QString &sourceLabel = QString());
    bool loadDatasetCsvText(const QString &csvText, const QString &sourceLabel = QString());
    bool loadHedtCsvDirectory(const QString &dirPath);
    bool exportResultsCsv(const QString &filePath = QString());
    bool exportResultsJson(const QString &filePath = QString());

private slots:
    void onLoadDatasetClicked();
    void onLoadHedtDirClicked();
    void onExportCsvClicked();
    void onExportJsonClicked();
    void onDieSenseRunClicked();
    void onDieSenseSweepClicked();
    void onEffBenchmarkChanged(int index);
    void onEffRunClicked();
    void onIntelVfRunClicked();
    void onIntelVfCompareClicked();
    void onHedtOutputsClicked();
    void onHedtCheckVfsClicked();
    void onHedtMode0Clicked();
    void onHedtMode1Clicked();
    void onHedtMode2Clicked();
    void onHedtClearClicked();
    void onClientGetClicked();
    void onClientPlotClicked();
    void onClientResetClicked();

private:
    struct LocalCsvSource;

    void buildUi();
    QWidget *buildDieSenseTab(QWidget *parent);
    QWidget *buildEffEvalTab(QWidget *parent);
    QWidget *buildIntelVfTab(QWidget *parent);
    QWidget *buildHedtQueryTab(QWidget *parent);
    QWidget *buildIntelClientTab(QWidget *parent);

    void setTableHeaders(const QStringList &headers);
    void appendTableRow(const QStringList &cells);
    void setStatus(const QString &text, bool isError = false);
    void recordDialogNotice(const core::R84S08S09Status &st);
    bool confirmLiveHardwareAction(const QString &title, const QString &details);
    core::R84HedtQueryInputs readHedtInputs() const;
    core::R84HedtX2999Context readHedtContext(const core::R84HedtQueryInputs &in) const;
    core::R84IntelClientConfig readIntelClientConfig() const;

    R9PanelLiveContext ctx_;
    R9ConfirmHook confirmHook_;
    bool suppressDialogs_;
    bool defaultConfirmWhenSuppressed_;
    std::shared_ptr<core::R8SampleSource> customSampler_;
    std::shared_ptr<LocalCsvSource> builtInCsvSource_;
    std::shared_ptr<core::R8CsvFileSource> activeCsvSource_;
    std::vector<int> loadedDatasetVids_;
    std::vector<int> loadedDatasetCurrents_;
    std::unique_ptr<core::R8LowLevelBus> clientCachedBus_;
    std::unique_ptr<core::R8SampleSource> clientCachedSampler_;
    std::unique_ptr<core::R84IntelClientController> clientController_;
    QString lastDialogTitle_;
    QString lastDialogMessage_;
    QString lastGeneratedVidCsv_;

    // Shared top toolbar & outputs
    QComboBox *policyCombo_;
    QCheckBox *liveModeCheck_;
    QPushButton *loadDatasetBtn_;
    QPushButton *loadHedtDirBtn_;
    QPushButton *exportCsvBtn_;
    QPushButton *exportJsonBtn_;
    QLabel *statusBanner_;
    QTabWidget *subTabs_;
    R9SimpleCurveWidget *curveWidget_;
    QTableWidget *resultsTable_;
    QPlainTextEdit *logView_;

    // Tab 0: DieSense
    QLineEdit *dsFreqEdit_;
    QLineEdit *dsVidEdit_;
    QLineEdit *dsAcdcEdit_;
    QLineEdit *dsVrmEdit_;
    QLineEdit *dsCoresEdit_;
    QLineEdit *dsTpcEdit_;
    QLineEdit *dsCoolerEdit_;
    QPushButton *dsRunBtn_;
    QPushButton *dsSweepBtn_;

    // Tab 1: Eff Eval
    QComboBox *effBenchCombo_;
    QComboBox *effVendorCombo_;
    QLineEdit *effCoresEdit_;
    QLineEdit *effFreqEdit_;
    QLineEdit *effScoreEdit_;
    QLineEdit *effMinutesEdit_;
    QLineEdit *effSecondsEdit_;
    QPushButton *effRunBtn_;

    // Tab 2: Intel VF
    QCheckBox *vfIsAdlCheck_;
    QCheckBox *vfAvxCheck_;
    QLineEdit *vfBrandEdit_;
    QSpinBox *vfVrmTypeSpin_;
    QSpinBox *vfVrmLevelSpin_;
    QDoubleSpinBox *vfAcLlSpin_;
    QDoubleSpinBox *vfDcLlSpin_;
    QSpinBox *vfSimVidSpin_;
    QSpinBox *vfSimCurrentSpin_;
    QPushButton *vfRunBtn_;
    QPushButton *vfCompareBtn_;

    // Tab 3: HEDT Query
    QLineEdit *hedtMoboEdit_;
    QLineEdit *hedtBrandEdit_;
    QComboBox *hedtScalerCombo_;
    QSpinBox *hedtP0Spin_;
    QSpinBox *hedtP1Spin_;
    QSpinBox *hedtTargetSpin_;
    QSpinBox *hedtCoolerSpin_;
    QSpinBox *hedtCoresSpin_;
    QSpinBox *hedtWorstVidSpin_;
    QSpinBox *hedtAvgVidSpin_;
    QCheckBox *hedtHtCheck_;
    QLineEdit *hedtEcRam45Edit_;
    QCheckBox *hedtArmWriteCheck_;
    QPushButton *hedtOutputsBtn_;
    QPushButton *hedtCheckVfsBtn_;
    QPushButton *hedtMode0Btn_;
    QPushButton *hedtMode1Btn_;
    QPushButton *hedtMode2Btn_;
    QPushButton *hedtClearBtn_;

    // Tab 4: Intel Client
    QCheckBox *clientIsAmdCheck_;
    QCheckBox *clientIsAdlCheck_;
    QLineEdit *clientBrandEdit_;
    QDoubleSpinBox *clientCoolerSpin_;
    QDoubleSpinBox *clientLoadlineSpin_;
    QSpinBox *clientPCoresSpin_;
    QSpinBox *clientSamplesSpin_;
    QSpinBox *clientSimVidSpin_;
    QPushButton *clientGetBtn_;
    QPushButton *clientPlotBtn_;
    QPushButton *clientResetBtn_;
};

// ============================================================================
// Domain D12 Panel 2: R9D12BtRemotePanel
// 1:1 GUI parity with `r9-bt-remote`:
//   status, encode, decode, session
// Pure QtCore / QtGui / QtWidgets over abstract `core::R8BluetoothTransport`
// (ZERO external Bluetooth library / BlueZ linkage dependency!).
// ZERO hardware, discovery, server bind, or timer I/O during construction.
// ============================================================================
class R9D12BtRemotePanel : public QWidget {
    Q_OBJECT
public:
    explicit R9D12BtRemotePanel(const R9PanelLiveContext &ctx = R9PanelLiveContext(),
                                QWidget *parent = nullptr);
    ~R9D12BtRemotePanel() override;

    // Transport / clock injection for live or deterministic headless testing.
    void setSuppressDialogs(bool suppress);
    void setBluetoothTransport(std::shared_ptr<core::R8BluetoothTransport> transport);
    void setClock(std::shared_ptr<core::R8Clock> clock);

    // State & diagnostic accessors.
    core::R84S08S09Policy currentPolicy() const;
    bool hasBoundBluetoothTransport() const;
    bool isSessionActive() const;
    bool isAutoPollRunning() const;
    core::R8BtSessionState sessionState() const;
    QString statusText() const;
    QString logText() const;
    const std::vector<std::uint8_t> &lastEncodedFrame() const { return lastEncodedFrame_; }
    const core::R8BtCloseResult &lastCloseResult() const { return lastCloseResult_; }
    QTableWidget *resultsTable() const { return resultsTable_; }
    QTabWidget *subTabs() const { return subTabs_; }
    QTimer *pollTimer() const { return pollTimer_; }

    // Programmatic parity operations (1:1 with r9-bt-remote subcommands).
    int refreshStatus();
    int encodeCurrentPacket();
    int decodeHexFrame(const QString &hexText, int opcodeMode = -1);
    int initializeSession();
    int switchSelectedAdapter(int adapterIndex);
    int stepSessionTick();
    bool injectDiscoveredService(const core::R8BtServiceRecord &service);
    int dispatchClientRequestOpcode(std::uint16_t opcode,
                                    std::vector<std::uint8_t> *responseOut = nullptr);
    int injectRawIncomingFrame(const std::vector<std::uint8_t> &frame,
                               std::vector<std::uint8_t> *responseOut = nullptr);
    int simulateSocketError(const QString &errorText);
    int disconnectActiveClient();
    core::R8BtCloseResult closeSession();

    // Offline JSON loader & table exporters.
    bool loadOfflineJsonFile(const QString &filePath);
    bool loadOfflineJsonText(const QString &jsonText);
    bool exportResultsCsv(const QString &filePath = QString());
    bool exportResultsJson(const QString &filePath = QString());

signals:
    void panelSessionClosed(bool requestsApplicationQuit);

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onRefreshStatusClicked();
    void onLoadJsonClicked();
    void onExportCsvClicked();
    void onExportJsonClicked();
    void onEncodeClicked();
    void onCopyEncodedToDecodeClicked();
    void onDecodeClicked();
    void onInitSessionClicked();
    void onSwitchAdapterClicked();
    void onStepTickClicked();
    void onAutoPollToggled(bool checked);
    void onDiscoverPeerClicked();
    void onDispatchOpcodeClicked();
    void onOversizedTestClicked();
    void onSocketErrorClicked();
    void onDisconnectPeerClicked();
    void onCloseSessionClicked();

private:
    class LoopbackBtTransport;
    class VirtualSessionClock;

    void buildUi();
    QWidget *buildStatusTab(QWidget *parent);
    QWidget *buildEncodeTab(QWidget *parent);
    QWidget *buildDecodeTab(QWidget *parent);
    QWidget *buildSessionTab(QWidget *parent);

    core::R8BtTelemetryProvider buildTelemetrySnapshot() const;
    void setTableHeaders(const QStringList &headers);
    void appendTableRow(const QStringList &cells);
    void setStatus(const QString &text, bool isError = false);
    void appendLog(const QString &line);
    void syncSessionSummaryUi();

    // Lifetime ordering: transports & clock MUST outlive `session_`.
    R9PanelLiveContext ctx_;
    bool suppressDialogs_;
    std::shared_ptr<core::R8BluetoothTransport> btTransport_;
    std::shared_ptr<LoopbackBtTransport> loopbackTransport_;
    std::shared_ptr<core::R8Clock> clock_;
    std::unique_ptr<core::R84BtRemoteSession> session_;
    bool usingLoopbackSession_;
    std::vector<std::uint8_t> lastEncodedFrame_;
    core::R8BtCloseResult lastCloseResult_;
    QTimer *pollTimer_;

    // Shared top toolbar & outputs
    QComboBox *policyCombo_;
    QPushButton *refreshStatusBtn_;
    QPushButton *loadJsonBtn_;
    QPushButton *exportCsvBtn_;
    QPushButton *exportJsonBtn_;
    QLabel *statusBanner_;
    QTabWidget *subTabs_;
    QTableWidget *resultsTable_;
    QPlainTextEdit *logView_;

    // Tab 0: Status
    QLabel *statusTransportLabel_;
    QLabel *statusAdapterLabel_;
    QLabel *statusStateLabel_;
    QLabel *statusSdpLabel_;
    QLabel *statusSafetyLabel_;

    // Tab 1: Encode
    QComboBox *encOpcodeCombo_;
    QCheckBox *encIsAmdCheck_;
    QSpinBox *encLogicalCoresSpin_;
    QSpinBox *encPhysicalCoresSpin_;
    QSpinBox *encFreqSpin_;
    QSpinBox *encEffClkSpin_;
    QSpinBox *encVoltSpin_;
    QCheckBox *encUseDtsCheck_;
    QLineEdit *encMsr19cEdit_;
    QSpinBox *encTccSpin_;
    QSpinBox *encVrmRailsSpin_;
    QPushButton *encRunBtn_;
    QPushButton *encCopyToDecBtn_;
    QPlainTextEdit *encHexView_;

    // Tab 2: Decode
    QComboBox *decOpcodeCombo_;
    QPlainTextEdit *decHexEdit_;
    QPushButton *decRunBtn_;

    // Tab 3: Session
    QCheckBox *sessAllowLoopbackCheck_;
    QCheckBox *sessDiscoverableSingleCheck_;
    QSpinBox *sessRfcommPortSpin_;
    QComboBox *sessAdapterCombo_;
    QPushButton *sessInitBtn_;
    QPushButton *sessSwitchAdapterBtn_;
    QPushButton *sessTickBtn_;
    QCheckBox *sessAutoPollCheck_;
    QLineEdit *sessPeerNameEdit_;
    QLineEdit *sessPeerAddrEdit_;
    QPushButton *sessDiscoverPeerBtn_;
    QComboBox *sessDispatchOpcodeCombo_;
    QPushButton *sessDispatchBtn_;
    QPushButton *sessOversizedBtn_;
    QPushButton *sessSocketErrBtn_;
    QPushButton *sessDisconnectBtn_;
    QPushButton *sessCloseBtn_;
};

// Convenience tab-mount helper for Wave 3 integration (mounts both D12 panels).
void addR9D12Tabs(QTabWidget *tabs, const R9PanelLiveContext &ctx);

} } // namespace octool::gui
