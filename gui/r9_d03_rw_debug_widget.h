// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "core/r84_s01_rw_debug.h"
#include "r9_common_ui.h"

#include <QString>
#include <QWidget>

#include <cstdint>
#include <vector>

class QCheckBox;
class QCloseEvent;
class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QSpinBox;
class QTableWidget;
class QTabWidget;
class QTimer;

namespace octool { namespace gui {

// ============================================================================
// Domain D03: Low-Level RW Debug Suite (1:1 parity with CLI `r9-rw-debug`)
//
// Interactive Qt5 workbench covering all 8 R8.4-S01 tools and all 14 CLI
// operations:
//   - MSR           : msr-read, msr-write
//   - I/O Port      : io-read, io-write (1 / 2 / 4 bytes)
//   - PCI Config    : pci-read, pci-write (0x000..0xFFF, 1 / 2 / 4 bytes)
//   - Memory / MMIO : mem-read, mem-write (1 / 2 / 4 / 8 bytes, phys-0 guard)
//   - EC RAM        : ecram-read, ecram-write (bank + offset, EC arbitration)
//   - OC Mailbox    : ocmb-read, ocmb-write (Client / SPR + GNR-SP / NVL toggle)
//   - BIOS/PCODE MB : biosmb-read, biosmb-write (MSR 0x607/608 & GNR-SP PCIe)
//   - Offline Capture JSON decode (all 8 r84-s01-* actions) + CSV/JSON log export
//
// Safety invariants:
//   - Zero hardware, file, or timer I/O in constructor.
//   - Optional poll QTimer starts OFF and stops in destructor & closeEvent().
//   - Every hardware write is explicitly gated by r9ConfirmHardwareWrite().
// ============================================================================
class R9D03RwDebugPanel : public QWidget {
    Q_OBJECT
public:
    enum TabIndex {
        TabMsr = 0,
        TabIoPort = 1,
        TabPci = 2,
        TabMemory = 3,
        TabEcRam = 4,
        TabOcmb = 5,
        TabBiosMb = 6,
        TabOfflineCapture = 7
    };

    explicit R9D03RwDebugPanel(const R9PanelLiveContext &ctx, QWidget *parent = nullptr);
    ~R9D03RwDebugPanel() override;

    // Runtime & test configuration helpers (zero hardware I/O).
    void setSuppressDialogs(bool suppress);
    void setConfirmHook(R9ConfirmHook hook);
    void setDefaultConfirmWhenSuppressed(bool allow);
    void setPhysicalCores(const std::vector<unsigned> &logicalIds);
    void setPciDevices(const std::vector<core::R84PciDeviceEntry> &devices);
    void setPollingEnabled(bool enabled);
    void setPollIntervalMs(int ms);
    bool isPollingEnabled() const;

    // 14 live operations (matching `r9-rw-debug` subcommands 1:1) + offline decode.
    int executeMsrRead(bool fromPoll = false);
    int executeMsrWrite();
    int executeIoRead(bool fromPoll = false);
    int executeIoWrite();
    int executePciRead(bool fromPoll = false);
    int executePciWrite();
    int executeMemRead(bool fromPoll = false);
    int executeMemWrite();
    int executeEcRamRead(bool fromPoll = false);
    int executeEcRamWrite();
    int executeOcmbRead(bool fromPoll = false);
    int executeOcmbWrite();
    int executeBiosMbRead(bool fromPoll = false);
    int executeBiosMbWrite();

    int loadOfflineCaptureJson(const QString &jsonText, QString *errorOut = nullptr);
    int loadOfflineCaptureFile(const QString &filePath, QString *errorOut = nullptr);

    // History export helpers (pure QtCore/QtWidgets).
    QString exportHistoryJson() const;
    QString exportHistoryCsv() const;
    bool saveHistoryJson(const QString &filePath = QString(), QString *errorOut = nullptr);
    bool saveHistoryCsv(const QString &filePath = QString(), QString *errorOut = nullptr);
    void clearHistory();

    // Accessors for UI integration and offscreen QtTest inspection.
    QTabWidget *tabWidget() const { return tabs_; }
    QTableWidget *historyTable() const { return historyTable_; }
    QTableWidget *captureResultTable() const { return captureResultTable_; }
    QLabel *statusBanner() const { return statusBanner_; }
    QTimer *pollTimer() const { return pollTimer_; }
    int lastError() const { return lastError_; }
    const QString &lastStatusText() const { return lastStatusText_; }

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onMsrReadClicked();
    void onMsrWriteClicked();
    void onMsrCpuListEdited();
    void onIoReadClicked();
    void onIoWriteClicked();
    void onPciDeviceChanged(int index);
    void onPciReadClicked();
    void onPciWriteClicked();
    void onMemReadClicked();
    void onMemWriteClicked();
    void onEcRamReadClicked();
    void onEcRamWriteClicked();
    void onOcmbVariantChanged(int index);
    void onOcmbGnrToggled(bool checked);
    void onOcmbCmdPresetChanged(int index);
    void onOcmbDomainPresetChanged(int index);
    void onOcmbParam2PresetChanged(int index);
    void onOcmbFieldsChanged();
    void onOcmbReadClicked();
    void onOcmbWriteClicked();
    void onBiosMbTransportChanged(int index);
    void onBiosMbNvlToggled(bool checked);
    void onBiosMbCmdPresetChanged(int index);
    void onBiosMbSubcmdPresetChanged(int index);
    void onBiosMbParam2PresetChanged(int index);
    void onBiosMbReadClicked();
    void onBiosMbWriteClicked();
    void onLoadCaptureFileClicked();
    void onDecodeCaptureClicked();
    void onExportJsonClicked();
    void onExportCsvClicked();
    void onClearHistoryClicked();
    void onPollToggled(bool checked);
    void onPollIntervalChanged(int ms);
    void onPollTick();

private:
    QWidget *buildMsrTab();
    QWidget *buildIoPortTab();
    QWidget *buildPciTab();
    QWidget *buildMemoryTab();
    QWidget *buildEcRamTab();
    QWidget *buildOcmbTab();
    QWidget *buildBiosMbTab();
    QWidget *buildOfflineCaptureTab();

    void rebuildCoreCombos();
    void rebuildPciDeviceCombo();
    void rebuildOcmbPresets();
    void updateOcmbEncodedPreview();
    void rebuildBiosMbParam2Presets();
    void updateBiosMbTransportFields();

    bool parseCoreCpuList(std::vector<unsigned> &out, QString &errorOut) const;
    bool resolvePciTarget(core::R84PciDeviceEntry &out, QString &errorOut) const;
    core::R84OcmbVariant selectedOcmbVariant() const;
    core::R84BiosMbTransport selectedBiosMbTransport() const;

    bool confirmWrite(const QString &operation, const QString &details);
    void setStatus(const QString &text, int errorCode = 0);
    void appendHistory(const QString &operation,
                       const QString &target,
                       const QString &requestSummary,
                       const QString &resultSummary,
                       int errorCode);
    void stopPollingInternal();

    R9PanelLiveContext ctx_;
    R9ConfirmHook confirmHook_;
    bool defaultConfirmWhenSuppressed_;
    int lastError_;
    QString lastStatusText_;
    std::vector<unsigned> coreLogicalIds_;
    std::vector<core::R84PciDeviceEntry> pciDevices_;

    // Top-level chrome & shared controls
    QLabel *statusBanner_ = nullptr;
    QTabWidget *tabs_ = nullptr;
    QCheckBox *pollCheck_ = nullptr;
    QSpinBox *pollIntervalSpin_ = nullptr;
    QPushButton *loadCaptureBtn_ = nullptr;
    QPushButton *exportJsonBtn_ = nullptr;
    QPushButton *exportCsvBtn_ = nullptr;
    QPushButton *clearHistoryBtn_ = nullptr;
    QTableWidget *historyTable_ = nullptr;
    QTimer *pollTimer_ = nullptr;

    // Tab 0: MSR
    QLineEdit *msrCpuListEdit_ = nullptr;
    QComboBox *msrCoreCombo_ = nullptr;
    QLineEdit *msrAddrEdit_ = nullptr;
    QLineEdit *msrEdxEdit_ = nullptr;
    QLineEdit *msrEaxEdit_ = nullptr;
    QPushButton *msrReadBtn_ = nullptr;
    QPushButton *msrWriteBtn_ = nullptr;
    QPlainTextEdit *msrOutput_ = nullptr;

    // Tab 1: I/O Port
    QLineEdit *ioPortEdit_ = nullptr;
    QComboBox *ioWidthCombo_ = nullptr;
    QCheckBox *ioRangeScanCheck_ = nullptr;
    QLineEdit *ioValueEdit_ = nullptr;
    QPushButton *ioReadBtn_ = nullptr;
    QPushButton *ioWriteBtn_ = nullptr;
    QPlainTextEdit *ioOutput_ = nullptr;

    // Tab 2: PCI Config
    QComboBox *pciDeviceCombo_ = nullptr;
    QLineEdit *pciBusEdit_ = nullptr;
    QLineEdit *pciDevEdit_ = nullptr;
    QLineEdit *pciFnEdit_ = nullptr;
    QLineEdit *pciOffsetEdit_ = nullptr;
    QComboBox *pciWidthCombo_ = nullptr;
    QCheckBox *pciExtended4kCheck_ = nullptr;
    QCheckBox *pciDump256Check_ = nullptr;
    QLineEdit *pciValueEdit_ = nullptr;
    QPushButton *pciReadBtn_ = nullptr;
    QPushButton *pciWriteBtn_ = nullptr;
    QPlainTextEdit *pciOutput_ = nullptr;

    // Tab 3: Physical Memory / MMIO
    QLineEdit *memAddrEdit_ = nullptr;
    QLineEdit *memOffsetEdit_ = nullptr;
    QComboBox *memWidthCombo_ = nullptr;
    QCheckBox *memDump256Check_ = nullptr;
    QCheckBox *memAllowZeroCheck_ = nullptr;
    QLineEdit *memValueEdit_ = nullptr;
    QPushButton *memReadBtn_ = nullptr;
    QPushButton *memWriteBtn_ = nullptr;
    QPlainTextEdit *memOutput_ = nullptr;

    // Tab 4: EC RAM
    QLineEdit *ecBankEdit_ = nullptr;
    QLineEdit *ecOffsetEdit_ = nullptr;
    QLineEdit *ecValueEdit_ = nullptr;
    QPushButton *ecReadBtn_ = nullptr;
    QPushButton *ecWriteBtn_ = nullptr;
    QPlainTextEdit *ecOutput_ = nullptr;

    // Tab 5: OCMB / OCMB GNR
    QComboBox *ocmbVariantCombo_ = nullptr;
    QCheckBox *ocmbGnrCheck_ = nullptr;
    QComboBox *ocmbCoreCombo_ = nullptr;
    QComboBox *ocmbCmdPresetCombo_ = nullptr;
    QComboBox *ocmbDomainPresetCombo_ = nullptr;
    QComboBox *ocmbParam2PresetCombo_ = nullptr;
    QLineEdit *ocmbCmdEdit_ = nullptr;
    QLineEdit *ocmbParam1Edit_ = nullptr;
    QLineEdit *ocmbParam2Edit_ = nullptr;
    QLineEdit *ocmbDataEdit_ = nullptr;
    QLabel *ocmbEncodedEdxLabel_ = nullptr;
    QLabel *ocmbCompletionLabel_ = nullptr;
    QPushButton *ocmbReadBtn_ = nullptr;
    QPushButton *ocmbWriteBtn_ = nullptr;
    QPlainTextEdit *ocmbOutput_ = nullptr;

    // Tab 6: BIOS / PCODE Mailbox
    QComboBox *biosMbTransportCombo_ = nullptr;
    QCheckBox *biosMbNvlCheck_ = nullptr;
    QSpinBox *biosMbCpuSpin_ = nullptr;
    QLineEdit *biosMbPunitBusEdit_ = nullptr;
    QLineEdit *biosMbPunitDevEdit_ = nullptr;
    QLineEdit *biosMbPunitFnEdit_ = nullptr;
    QComboBox *biosMbCmdPresetCombo_ = nullptr;
    QComboBox *biosMbSubcmdPresetCombo_ = nullptr;
    QComboBox *biosMbParam2PresetCombo_ = nullptr;
    QLineEdit *biosMbCmdEdit_ = nullptr;
    QLineEdit *biosMbParam1Edit_ = nullptr;
    QLineEdit *biosMbParam2Edit_ = nullptr;
    QLineEdit *biosMbDataEdit_ = nullptr;
    QLabel *biosMbCompletionLabel_ = nullptr;
    QPushButton *biosMbReadBtn_ = nullptr;
    QPushButton *biosMbWriteBtn_ = nullptr;
    QPlainTextEdit *biosMbOutput_ = nullptr;

    // Tab 7: Offline Capture Decoder
    QPlainTextEdit *captureJsonEdit_ = nullptr;
    QPushButton *captureLoadFileBtn_ = nullptr;
    QPushButton *captureDecodeBtn_ = nullptr;
    QTableWidget *captureResultTable_ = nullptr;
};

} } // namespace octool::gui
