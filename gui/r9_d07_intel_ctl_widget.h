// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "core/board_panel.h"
#include "core/r84_s04a_intel_ctl.h"
#include "core/r8_intel_gaps.h"
#include "core/r8_route_actions.h"
#include "r9_common_ui.h"

#include <QJsonObject>
#include <QString>
#include <QWidget>

#include <cstdint>
#include <memory>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;
class QTableWidget;
class QTabWidget;

namespace octool { namespace gui {

// Domain D07: Intel Multi-Gen Controls & W790/W890/Z790 Workbench.
// 1:1 GUI parity with CLI command `r9-intel-ctl` covering all 13 subcommands:
//   launch-audit, nvl-status, gnr-vidtable, apply-voltage, apply-ratios,
//   apply-fabric, apply-npu, apply-ngu, apply-gt, water-preset,
//   profile-save, profile-load, w790-w890-z790.
//
// Invariants:
// - ZERO hardware I/O, ZERO file I/O, ZERO timers started in constructor.
// - ALL hardware writes are gated through r9ConfirmHardwareWrite(...).
// - Pure QtCore / QtGui / QtWidgets (Qt 5.12+ compatible, C++11).
class R9D07IntelCtlPanel : public QWidget {
    Q_OBJECT
public:
    enum class Generation {
        NovaLakeCtl6 = 0,
        GraniteRapidsCtl5 = 1,
        ArrowLakeCtl3 = 2,
        HedtCtl2 = 3,
        AlderRaptorZ790Ctl = 4
    };

    enum class ProfileFormat {
        NvlBinaryPro = 0,
        GnrBinaryPro = 1,
        ArlCsvPro = 2,
        HedtCsvPro = 3,
        PortableJson = 4
    };

    explicit R9D07IntelCtlPanel(const R9PanelLiveContext &ctx,
                                QWidget *parent = nullptr);
    ~R9D07IntelCtlPanel() override;

    void setConfirmHook(R9ConfirmHook hook);
    void setSuppressDialogs(bool suppress);
    void setExecutionMode(core::r84_s04a::R84S04aMode mode);
    core::r84_s04a::R84S04aMode executionMode() const { return executionMode_; }

    void setGeneration(Generation gen);
    Generation generation() const { return generation_; }

    void setTopology(const core::r84_s04a::R8CoreTopology &topo);
    const core::r84_s04a::R8CoreTopology &topology() const { return topo_; }

    void setMchbarBase(std::uint64_t mchbarBase);
    std::uint64_t mchbarBase() const { return mchbarBase_; }

    void setPlatformInfo(const QString &motherboardName, const QString &cpuBrandString);
    void setPciSysfsTransport(std::shared_ptr<core::R8SysfsTransport> sysfs);
    void setClkgen9595(std::shared_ptr<core::r84_s04a::R8Clkgen9595> clkgen);
    void setDynamicFreqControl(std::shared_ptr<core::r84_s04a::R8DynamicFreqControl> dynFreq);

    QString statusText() const;
    bool lastStatusWasError() const { return lastStatusWasError_; }
    int lastError() const { return lastError_; }

    const core::r84_s04a::ControlsLaunchDecision &lastLaunchDecision() const { return lastLaunchDecision_; }
    const core::r84_s04a::GnrVidTableModel &lastVidTable() const { return lastVidTable_; }
    const core::r84_s04a::IntelCtl6WaterPresetResult &lastWaterPreset() const { return lastWaterPreset_; }
    const core::NpuApplyResult &lastNpuApplyResult() const { return lastNpuApplyResult_; }
    const core::BoardPanelResult &lastOfflineCaptureResult() const { return lastCaptureResult_; }
    R9SimpleCurveWidget *vidCurveWidget() const { return vidCurveWidget_; }
    QJsonObject buildStateSnapshotJson() const;

public slots:
    // 1. launch-audit
    bool runLaunchAudit();
    bool runGnrSpDetectAudit();

    // 2. nvl-status
    bool refreshNvlStatus();
    bool computeNvlLvrTarget();

    // 3. gnr-vidtable
    bool rebuildGnrVidTable();
    bool loadVidTableFromTopology();

    // 4. apply-voltage (write-gated)
    bool applyVoltage();

    // 5. apply-ratios + companion core/ring writes (write-gated)
    bool applyRatios();
    bool applySynchAllP();
    bool applySynchAllE();
    bool applyRingRatio();
    bool applySpecificCores();
    void toggleSpecificCoreSort();
    void synchSpecificCoreOverrides();

    // 6..10. apply-fabric, apply-npu, apply-ngu, apply-gt (+ ARL MemSS, BCLK, domain_2), water-preset (all write-gated)
    bool applyFabric();
    bool applyNpu();
    bool applyNgu();
    bool applyGt();
    bool applyMemss();
    bool applyBclk();
    bool applyDomain2Setting();
    bool applyWaterPreset();

    // 11..12. profile-save & profile-load (live apply write-gated)
    bool saveProfileToPath(const QString &directPath = QString());
    bool loadProfileFromPath(const QString &directPath = QString(), bool forceApplyLive = false);

    // 13. w790-w890-z790 (reads unblocked; all HW writes write-gated)
    bool encodeW790Rail();
    bool refreshW790Live();
    bool applyW790FirstLive();
    bool encodeW890Rail();
    bool auditW890HiddenClocks();
    bool refreshW890Live();
    bool applyW890PrimaryLive();
    bool applyW890DisOcpLive();
    bool readZ790TimingsLive();
    bool auditZ790Boundary();
    bool applyZ790Domain2Live();
    bool showIntelPartialCatalog();

    // Offline capture JSON & snapshot export
    bool loadOfflineCaptureFromFile(const QString &directPath = QString());
    bool loadOfflineCaptureJson(const QString &jsonText);
    bool exportCurrentViewJson(const QString &directPath = QString());
    bool exportCurrentViewCsv(const QString &directPath = QString());

private slots:
    void onGenerationComboChanged(int index);
    void onModeComboChanged(int index);
    void onFabricFreqEdited();
    void onZ790Domain2ComboChanged(int index);
    void onBrowseProfileSaveClicked();
    void onBrowseProfileLoadClicked();

private:
    void buildUi();
    QWidget *buildAuditAndStatusTab();
    QWidget *buildVidTableTab();
    QWidget *buildVoltageAndRatiosTab();
    QWidget *buildFabricNpuWaterTab();
    QWidget *buildProfilesTab();
    QWidget *buildGapsAndCaptureTab();

    void refreshDomainCombosForGeneration();
    void populateSpecificCoreTable();
    void syncSpecificCoreModelFromTable();
    void updateTransportStatusLabel();
    void updateFabricVoltagePreview();
    void populateVidTableUi(const core::r84_s04a::GnrVidTableModel &model);
    void setBanner(const QString &text, bool isError, int errCode = 0);
    bool confirmWrite(const QString &title, const QString &details);
    bool requireIntelLiveBus(const QString &actionLabel, bool requireLowLevel = true);
    bool parseMchbarFromEdit(std::uint64_t &out) const;
    core::R8IntelExecutionMode intelGapsMode() const;
    core::R8SmbusI2cTransport *activeBoardSmbus() const;
    QTableWidget *activeExportTable() const;
    core::r84_s04a::IntelCtl6BinaryProfile buildNvlProfileFromUi() const;
    core::r84_s04a::IntelCtl5BinaryProfile buildGnrProfileFromUi() const;
    core::r84_s04a::IntelCtl3CsvProfile buildArlProfileFromUi() const;
    core::r84_s04a::IntelCtl2CsvProfile buildHedtProfileFromUi() const;
    void applyProfileSummaryToTable(const QString &formatName,
                                    std::size_t byteCount,
                                    const QString &statusNote,
                                    const QStringList &keys,
                                    const QStringList &values);

    R9PanelLiveContext ctx_;
    R9ConfirmHook confirmHook_;
    bool suppressDialogs_;
    core::r84_s04a::R84S04aMode executionMode_;
    Generation generation_;
    core::r84_s04a::R8CoreTopology topo_;
    std::uint64_t mchbarBase_;

    std::shared_ptr<core::R8SysfsTransport> pciSysfsOverride_;
    std::shared_ptr<core::r84_s04a::R8Clkgen9595> clkgen_;
    std::shared_ptr<core::r84_s04a::R8DynamicFreqControl> dynFreq_;

    core::r84_s04a::SpecificCoreWidgetModel coreModel_;
    core::W790FirstApplyState w790State_;
    core::W890PrimaryApplyState w890State_;

    core::r84_s04a::ControlsLaunchDecision lastLaunchDecision_;
    core::r84_s04a::GnrVidTableModel lastVidTable_;
    core::r84_s04a::IntelCtl6WaterPresetResult lastWaterPreset_;
    core::NpuApplyResult lastNpuApplyResult_;
    core::BoardPanelResult lastCaptureResult_;

    bool lastStatusWasError_;
    int lastError_;

    // Global top bar & status banner
    QComboBox *genCombo_;
    QComboBox *modeCombo_;
    QLineEdit *mchbarEdit_;
    QLineEdit *moboEdit_;
    QLineEdit *cpuBrandEdit_;
    QLabel *transportLabel_;
    QLabel *statusBanner_;
    QTabWidget *mainTabs_;

    // Tab 1: Launch Audit & NVL Status
    QCheckBox *auditAmdCheck_;
    QCheckBox *auditNvlCheck_;
    QCheckBox *auditGnrCheck_;
    QCheckBox *auditArlCheck_;
    QCheckBox *auditAdlCheck_;
    QCheckBox *auditOcLockCheck_;
    QCheckBox *auditOcEnCheck_;
    QCheckBox *auditOcOptInCheck_;
    QSpinBox *auditCoreCountSpin_;
    QSpinBox *auditHedtIdSpin_;
    QLineEdit *gnrHostDidEdit_;
    QSpinBox *gnr3258CountSpin_;
    QTableWidget *auditTable_;
    QLineEdit *nvlLvrRawEdit_;
    QSpinBox *nvlLvrIdxSpin_;
    QLabel *nvlLvrResultLabel_;
    QTableWidget *nvlStatusTable_;

    // Tab 2: GNR VID Table
    QLineEdit *vidCoreVidsEdit_;
    QLineEdit *vidCoreRatiosEdit_;
    QLineEdit *vidRingVidsEdit_;
    QLineEdit *vidRingRatiosEdit_;
    QLineEdit *vidFavoredEdit_;
    QTabWidget *vidSubTabs_;
    QTableWidget *vidCoreTable_;
    QTableWidget *vidRingTable_;
    R9SimpleCurveWidget *vidCurveWidget_;

    // Tab 3: Voltage & Ratios
    QComboBox *voltageDomainCombo_;
    QComboBox *voltageModeCombo_;
    QLineEdit *voltageMvEdit_;
    QCheckBox *fivrRailsCheck_;
    QLineEdit *ccd0PRatiosEdit_;
    QLineEdit *ccd0PCountsEdit_;
    QLineEdit *ccd0ERatiosEdit_;
    QLineEdit *ccd0ECountsEdit_;
    QLineEdit *ccd1PRatiosEdit_;
    QLineEdit *ccd1ERatiosEdit_;
    QLineEdit *synchPEdit_;
    QLineEdit *synchEEdit_;
    QLineEdit *ringRatioEdit_;
    QCheckBox *voltageRuleCheck_;
    QCheckBox *prioritizeCcd0Check_;
    QPushButton *sortCoresBtn_;
    QTableWidget *specificCoreTable_;

    // Tab 4: Fabric, NPU, NGU, GT, BCLK, Setting & Water Preset
    QSpinBox *fabCcd0MinSpin_;
    QSpinBox *fabCcd0MaxSpin_;
    QSpinBox *fabCcd1MinSpin_;
    QSpinBox *fabCcd1MaxSpin_;
    QLineEdit *fabFreqEdit_;
    QLabel *fabPreviewLabel_;
    QLineEdit *npuRatioEdit_;
    QCheckBox *npuSysfsCheck_;
    QLineEdit *nguRatioEdit_;
    QLineEdit *gtRatioEdit_;
    QLineEdit *memssRatioEdit_;
    QLineEdit *bclkCpuEdit_;
    QLineEdit *bclkPcieEdit_;
    QComboBox *settingCombo_;
    QLineEdit *settingValueEdit_;
    QSpinBox *waterSpSpin_;
    QLabel *waterSummaryLabel_;

    // Tab 5: Profiles (Save / Load)
    QComboBox *profileFormatCombo_;
    QLineEdit *profilePathEdit_;
    QLineEdit *profCpuBclkEdit_;
    QLineEdit *profSocBclkEdit_;
    QLineEdit *profPcieBclkEdit_;
    QLineEdit *profCoreRatiosEdit_;
    QSpinBox *profNguSpin_;
    QSpinBox *profGtSpin_;
    QSpinBox *profMemssSpin_;
    QSpinBox *profNpuSpin_;
    QCheckBox *profileApplyLiveCheck_;
    QTableWidget *profileTable_;

    // Tab 6: W790 / W890 / Z790 Gaps & Offline Capture
    QComboBox *w790RailCombo_;
    QLineEdit *w790MvEdit_;
    QComboBox *w890RailCombo_;
    QLineEdit *w890MvEdit_;
    QCheckBox *w890ProbeB4Check_;
    QCheckBox *z790IsDdr5Check_;
    QComboBox *z790Domain2Combo_;
    QLineEdit *z790Domain2ValEdit_;
    QLineEdit *z790Domain2AuxEdit_;
    QTableWidget *gapsTable_;
};

} } // namespace octool::gui
