// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "r9_common_ui.h"
#include "core/board_panel.h"
#include "core/r84_s06_ddr5_mem.h"

#include <QString>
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
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QSpinBox;
class QTabWidget;
class QTableWidget;
class QTimer;

namespace octool { namespace gui {

// ============================================================================
// Domain D10: R8.4-S06 DDR5 Memory Subsystem Workbench
// 1:1 GUI parity with `r9-ddr5-mem` covering all 14 subcommands:
//   spd-read, spd-write, spd-decode, pmic-read, pmic-write, pmic-raw,
//   ckd-read, ckd-write, rcd-read, rcd-write, rcd-errors,
//   dimm-flex, memtime, dram-tuners
//
// Safety invariants:
//   - ZERO hardware, file, or timer I/O during construction.
//   - ALL hardware writes gated via r9ConfirmHardwareWrite(...).
//   - Any outb(0xCF9, 0x0E) cold-reset trigger requires BOTH an explicit
//     unchecked-by-default "Allow Cold Reset (0xCF9)" checkbox AND double
//     confirmation via r9ConfirmHardwareWrite(...).
// ============================================================================
class R9D10Ddr5MemPanel : public QWidget {
    Q_OBJECT
public:
    explicit R9D10Ddr5MemPanel(const R9PanelLiveContext &ctx = R9PanelLiveContext(),
                               QWidget *parent = nullptr);
    ~R9D10Ddr5MemPanel() override;

    void setConfirmHook(R9ConfirmHook hook);
    void setSuppressDialogs(bool suppress);
    void setDefaultConfirmWhenSuppressed(bool allow);
    void setSpdTransportOverride(std::shared_ptr<core::R8Spd5118Transport> transport);

    const R9PanelLiveContext &liveContext() const { return ctx_; }
    QString statusText() const;
    int lastError() const { return lastError_; }
    QTabWidget *subTabs() const { return subTabs_; }

    struct PmicDimmReading {
        std::uint8_t addr;
        core::PmicSettings settings;
        core::PmicTelemetry telemetry;
        PmicDimmReading() : addr(0u), settings(), telemetry() {}
    };

    const core::Ddr5SpdSession &spdSession() const { return spdSession_; }
    const core::PmicSettings &lastPmicSettings() const { return lastPmicSettings_; }
    const core::PmicTelemetry &lastPmicTelemetry() const { return lastPmicTelemetry_; }
    const std::vector<PmicDimmReading> &lastPmicReadings() const { return lastPmicReadings_; }
    const core::PmicRawController &pmicRawController() const { return pmicRawCtrl_; }
    const std::array<std::uint8_t, 25> &lastCkdRegs() const { return lastCkdRegs_; }
    const core::Ddr5RcdSnapshot &lastRcdSnapshot() const { return lastRcdSnap_; }
    const core::RcdPanelCoordinator &rcdCoordinator() const { return rcdCoord_; }
    const core::DimmFlexStatus &lastDimmFlexStatus() const { return lastFlexStatus_; }
    const core::GnrChannelTrainingRegs &lastGnrTraining() const { return lastGnrTraining_; }
    const core::SprImcTopology &lastSprImcTopology() const { return lastSprImcTopology_; }
    const std::vector<core::MrcRegDefineEntry> &lastMrcDefines() const { return lastMrcDefines_; }
    const core::BoardPanelResult &lastCaptureResult() const { return lastCaptureResult_; }

    // SPD (`spd-read`, `spd-write`, `spd-decode`)
    bool readSpdLive();
    bool writeSpdLive();
    bool decodeSpdHexText(const QString &hexText);
    bool loadSpdBinBytes(const std::vector<std::uint8_t> &raw);
    bool loadSpdFromFile(const QString &path);
    bool exportSpdBinToFile(const QString &path);

    // PMIC & EC_PMIC2 (`pmic-read`, `pmic-write`)
    bool readPmicLive();
    bool applyPmicLive();
    bool syncAllPmicRail(bool isSwb);
    bool executePmicMaxoutLive();
    bool applyEcPmic2Live();
    bool clearEcPmic2VbootLive();
    bool detectEcPmic2RenHackLive();

    // PMIC Raw (`pmic-raw`)
    bool readPmicRawLive();
    bool writePmicRawLive();

    // DDR5 CKD (`ckd-read`, `ckd-write`)
    bool discoverCkdLive();
    bool readCkdLive();
    bool writeCkdLive();

    // DDR5 RCD & DFE Errors (`rcd-read`, `rcd-write`, `rcd-errors`)
    bool discoverRcdLive();
    bool readRcdLive();
    bool writeRcdLive();
    bool readRcdDwordLive();
    bool writeRcdDwordLive();
    bool executeRcdCommandLive();
    bool pollRcdErrorsLive();

    // DIMM Flex (`dimm-flex`)
    bool readDimmFlexLive();
    bool applyDimmFlexLive();
    bool decodeDimmFlexCsvText(const QString &csv);
    QString encodeDimmFlexCsvFromTable() const;

    // Memory Timings (`memtime`)
    bool resolveMchbarLive();
    bool readAmdUmcLive();
    bool readSprImcTopologyLive();
    bool readMemFreqAndOdtLive();
    bool readSagvPointLive();
    bool writeSagvPointLive();
    bool readNvlTimingLive();
    bool writeTimingLive();
    bool writeSplitTrdpdenLive();
    bool computeGnrActualTimingOffline();
    bool readGnrTrainingLive();

    // DRAM Tuners & Offline Capture (`dram-tuners`)
    bool normalizeTunerPathOffline();
    bool parseMrcDefinesOffline();
    bool loadMrcDefinesFromFile(const QString &path);
    bool decodeOfflineCaptureJson(const QString &jsonText);
    bool loadOfflineCaptureFromFile(const QString &path);

    // Export active tab's result table to JSON or CSV
    bool exportActiveTableJson(const QString &directPath = QString());
    bool exportActiveTableCsv(const QString &directPath = QString());

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onSpdReadClicked();
    void onSpdWriteClicked();
    void onSpdDecodeClicked();
    void onSpdLoadFileClicked();
    void onSpdExportClicked();

    void onPmicReadClicked();
    void onPmicWriteClicked();
    void onPmicSyncSwaClicked();
    void onPmicSyncSwbClicked();
    void onPmicMaxoutClicked();
    void onPmicAutoPollToggled(bool checked);
    void onPmicPollTimeout();

    void onAllowColdResetToggled(bool checked);
    void onEcPmic2ApplyClicked();
    void onEcClearVbootClicked();
    void onEcDetectRenHackClicked();

    void onPmicRawReadClicked();
    void onPmicRawWriteClicked();

    void onCkdDiscoverClicked();
    void onCkdReadClicked();
    void onCkdWriteClicked();

    void onRcdDiscoverClicked();
    void onRcdReadClicked();
    void onRcdWriteClicked();
    void onRcdDwordReadClicked();
    void onRcdDwordWriteClicked();
    void onRcdExecCmdClicked();
    void onRcdErrorsClicked();
    void onRcdAutoPollToggled(bool checked);
    void onRcdPollTimeout();

    void onFlexReadClicked();
    void onFlexApplyClicked();
    void onFlexCsvDecodeClicked();
    void onFlexCsvEncodeClicked();

    void onMemtimeResolveBarClicked();
    void onMemtimeReadFreqClicked();
    void onSagvReadClicked();
    void onSagvWriteClicked();
    void onTimingReadClicked();
    void onTimingWriteClicked();
    void onTrdpdenWriteClicked();
    void onGnrCalcClicked();
    void onGnrTrainReadClicked();

    void onTunerNormalizeClicked();
    void onTunerParseClicked();
    void onTunerLoadFileClicked();
    void onCaptureDecodeClicked();
    void onLoadCaptureFileClicked();
    void onExportJsonClicked();
    void onExportCsvClicked();

private:
    QWidget *buildSpdTab();
    QWidget *buildPmicTab();
    QWidget *buildPmicRawTab();
    QWidget *buildCkdTab();
    QWidget *buildRcdTab();
    QWidget *buildDimmFlexTab();
    QWidget *buildMemtimeTab();
    QWidget *buildDramTunersTab();

    void setStatus(const QString &text, bool isError = false, int errCode = 0);
    bool confirmWrite(const QString &title, const QString &details);
    bool confirmColdResetDouble(const QString &details);

    core::R8SmbusI2cTransport *activeSmbusTransport() const;
    core::R8SmbusI2cTransport *activeRcdSmbusTransport(QString &refusalOut) const;
    core::R8Clock &activeClock();
    std::unique_ptr<core::R8Spd5118Transport> createSpdTransport(QString &errorOut);
    QTableWidget *activeExportTable() const;

    void populateSpdTableFromImage(const core::Ddr5SpdImage &img, const core::SpdSnapshot &snap);
    void populateSpdHexPreview(const core::Ddr5SpdImage &img);
    void appendPmicTableRows(std::uint8_t addr, const core::PmicSettings &set,
                             const core::PmicTelemetry &tel, bool prefixAddr);
    void populatePmicTable(const core::PmicSettings &set, const core::PmicTelemetry &tel);
    void populatePmicTableMulti(const std::vector<PmicDimmReading> &readings,
                                const std::vector<std::uint8_t> &detectedAddrs);
    void populatePmicRawTable(const std::vector<std::uint8_t> &regs);
    void populateCkdTable(const std::array<std::uint8_t, 25> &regs);
    void populateRcdErrorsTable(const std::array<std::uint16_t, 8> &chA,
                                const std::array<std::uint16_t, 8> &chB);
    void populateFlexTableFromStatus(const core::DimmFlexStatus &st, std::uint8_t tempReg);
    void populateTunerStaticMeta();
    void stopAllTimers();

    R9PanelLiveContext ctx_;
    R9ConfirmHook confirmHook_;
    bool suppressDialogs_;
    bool defaultConfirmWhenSuppressed_;
    int lastError_;
    core::R8SystemClock fallbackClock_;
    std::shared_ptr<core::R8Spd5118Transport> spdTransportOverride_;

    // Core stateful models (no I/O in ctors)
    core::Ddr5SpdSession spdSession_;
    core::PmicSettings lastPmicSettings_;
    core::PmicTelemetry lastPmicTelemetry_;
    std::vector<PmicDimmReading> lastPmicReadings_;
    core::PmicRawController pmicRawCtrl_;
    std::array<std::uint8_t, 25> lastCkdRegs_;
    core::Ddr5RcdSnapshot lastRcdSnap_;
    core::RcdPanelCoordinator rcdCoord_;
    core::DimmFlexStatus lastFlexStatus_;
    core::GnrChannelTrainingRegs lastGnrTraining_;
    core::SprImcTopology lastSprImcTopology_;
    std::vector<core::MrcRegDefineEntry> lastMrcDefines_;
    core::BoardPanelResult lastCaptureResult_;

    // Top-level chrome
    QComboBox *transportCombo_;
    QPushButton *loadCaptureBtn_;
    QPushButton *exportJsonBtn_;
    QPushButton *exportCsvBtn_;
    QLabel *statusBanner_;
    QTabWidget *subTabs_;

    // Optional user-started polling timers (OFF by default)
    QTimer *pmicPollTimer_;
    QTimer *rcdErrPollTimer_;

    // Tab 1: SPD
    QComboBox *spdAddrCombo_;
    QComboBox *spdBusCombo_;
    QLineEdit *spdBaseEdit_;
    QCheckBox *spdEcMuxCheck_;
    QCheckBox *spdWpCriticalCheck_;
    QCheckBox *spdLeaveWpOffCheck_;
    QCheckBox *spdAsusJumperCheck_;
    QSpinBox *spdTwrSpin_;
    QPushButton *spdReadBtn_;
    QPushButton *spdWriteBtn_;
    QPushButton *spdDecodeBtn_;
    QPushButton *spdLoadFileBtn_;
    QPushButton *spdExportBtn_;
    QProgressBar *spdProgress_;
    QPlainTextEdit *spdHexEdit_;
    QTableWidget *spdTable_;
    QPlainTextEdit *spdLog_;

    // Tab 2: PMIC & EC_PMIC2
    QComboBox *pmicAddrCombo_;
    QCheckBox *pmicRenHackCheck_;
    QCheckBox *pmicAnpecHighVCheck_;
    QCheckBox *pmicAutoPollCheck_;
    QSpinBox *pmicSwaSpin_;
    QSpinBox *pmicSwbSpin_;
    QSpinBox *pmicSwcSpin_;
    QComboBox *pmicV18Combo_;
    QComboBox *pmicV10Combo_;
    QComboBox *pmicFswACombo_;
    QComboBox *pmicFswBCombo_;
    QComboBox *pmicFswCCombo_;
    QPushButton *pmicReadBtn_;
    QPushButton *pmicWriteBtn_;
    QPushButton *pmicSyncSwaBtn_;
    QPushButton *pmicSyncSwbBtn_;
    QCheckBox *pmicMaxoutConfirmCheck_;
    QPushButton *pmicMaxoutBtn_;
    QTableWidget *pmicTable_;

    QSpinBox *ecSlotSpin_;
    QLineEdit *ecEnableMaskEdit_;
    QDoubleSpinBox *ecOcpSpin_;
    QCheckBox *ecHighVCheck_;
    QCheckBox *ecRenHackCheck_;
    QCheckBox *ecRenVdroopCheck_;
    QCheckBox *ecPwrgdCheck_;
    QCheckBox *ecPlRstCheck_;
    QCheckBox *allowColdResetCheck_;
    QCheckBox *requestColdResetCheck_;
    QPushButton *ecPmic2ApplyBtn_;
    QPushButton *ecClearVbootBtn_;
    QPushButton *ecDetectRenHackBtn_;

    // Tab 3: PMIC Raw
    QComboBox *pmicRawAddrCombo_;
    QSpinBox *pmicRawCountSpin_;
    QPushButton *pmicRawReadBtn_;
    QLineEdit *pmicRawRegEdit_;
    QLineEdit *pmicRawValEdit_;
    QPushButton *pmicRawWriteBtn_;
    QTableWidget *pmicRawTable_;

    // Tab 4: DDR5 CKD
    QComboBox *ckdAddrCombo_;
    QPushButton *ckdDiscoverBtn_;
    QPushButton *ckdReadBtn_;
    QPushButton *ckdWriteBtn_;
    QTableWidget *ckdTable_;

    // Tab 5: DDR5 RCD & DFE Errors
    QComboBox *rcdAddrCombo_;
    QPushButton *rcdDiscoverBtn_;
    QPushButton *rcdReadBtn_;
    QPushButton *rcdWriteBtn_;
    QComboBox *rcdChCombo_;
    QSpinBox *rcdPageSpin_;
    QLineEdit *rcdRegEdit_;
    QLineEdit *rcdDwordEdit_;
    QPushButton *rcdDwordReadBtn_;
    QPushButton *rcdDwordWriteBtn_;
    QLineEdit *rcdCmdEdit_;
    QPushButton *rcdExecCmdBtn_;
    QPushButton *rcdErrorsBtn_;
    QCheckBox *rcdAutoPollCheck_;
    QPlainTextEdit *rcdDumpView_;
    QTableWidget *rcdErrorsTable_;

    // Tab 6: DIMM Flex
    QComboBox *flexGenCombo_;
    QLineEdit *flexBoardEdit_;
    QPushButton *flexReadBtn_;
    QCheckBox *flexEnableCheck_;
    QSpinBox *flexL1Spin_;
    QSpinBox *flexL2Spin_;
    QPushButton *flexApplyBtn_;
    QLineEdit *flexCsvEdit_;
    QPushButton *flexCsvDecodeBtn_;
    QPushButton *flexCsvEncodeBtn_;
    QTableWidget *flexTable_;

    // Tab 7: Memory Timings
    QComboBox *memtimeGenCombo_;
    QComboBox *umcBankCombo_;
    QComboBox *umcRefreshSlotCombo_;
    QLineEdit *memtimeBarEdit_;
    QPushButton *memtimeResolveBarBtn_;
    QPushButton *memtimeReadFreqBtn_;
    QPushButton *sagvReadBtn_;
    QSpinBox *sagvPointSpin_;
    QPushButton *sagvWriteBtn_;
    QSpinBox *timingUiIdxSpin_;
    QLineEdit *timingRegEdit_;
    QLineEdit *timingTargetEdit_;
    QSpinBox *timingShiftSpin_;
    QLineEdit *timingMaskEdit_;
    QSpinBox *timingValSpin_;
    QCheckBox *timingGeardownCheck_;
    QPushButton *timingReadBtn_;
    QPushButton *timingWriteBtn_;
    QPushButton *trdpdenWriteBtn_;
    QComboBox *gnrFieldCombo_;
    QSpinBox *gnrRawSpin_;
    QSpinBox *gnrCrSpin_;
    QPushButton *gnrCalcBtn_;
    QPushButton *gnrTrainReadBtn_;
    QTableWidget *memtimeTable_;

    // Tab 8: DRAM Tuners & Offline Capture
    QLineEdit *tunerPathEdit_;
    QPushButton *tunerNormalizeBtn_;
    QLabel *tunerPathResult_;
    QPlainTextEdit *tunerDefinesEdit_;
    QPushButton *tunerParseBtn_;
    QPushButton *tunerLoadFileBtn_;
    QTableWidget *tunerTable_;
    QTableWidget *tunerMetaTable_;
    QPlainTextEdit *captureJsonEdit_;
    QPushButton *captureDecodeBtn_;
    QTableWidget *captureTable_;
};

} } // namespace octool::gui
