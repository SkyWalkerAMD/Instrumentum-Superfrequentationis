// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "r8_new_panels_widget.h"
#include "r8_unported_panels_widget.h"
#include "r9_common_ui.h"

#include <QString>
#include <QWidget>

#include <cstdint>
#include <memory>
#include <vector>

class QCloseEvent;
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QTabWidget;

namespace octool { namespace gui {

namespace detail {
class R9D01GatedEcProxy;
class R9D01GatedSmbusProxy;
class R9D01DramRgbBusAdapter;
} // namespace detail

// ============================================================================
// 1. R9D01GptMbHost (r9.d01.gpt_mb / r9-gpt-mb / objectName: r9D01GptMbPanel)
// ============================================================================
class R9D01GptMbHost : public QWidget {
    Q_OBJECT
public:
    explicit R9D01GptMbHost(const R9PanelLiveContext &ctx, QWidget *parent = nullptr);
    ~R9D01GptMbHost() override;

    R8GptMbPanel *innerPanel() const { return inner_; }
    QLabel *statusBanner() const { return statusBanner_; }

    void setSuppressDialogs(bool suppress);
    bool suppressDialogs() const { return suppressDialogs_; }
    void setConfirmHook(R9ConfirmHook hook);

    core::R8BusProbeStatus lastProbeStatus() const { return lastProbeStatus_; }
    QString exportJson() const;
    bool exportJsonToFile(const QString &directPath = QString());
    bool loadOfflineCaptureJsonText(const QString &jsonText);
    bool loadOfflineCaptureJsonFile(const QString &directPath = QString());

public slots:
    core::R8BusProbeStatus probeVrm1();
    bool refresh();

private slots:
    void onProbeClicked();
    void onRefreshClicked();
    void onLoadJsonClicked();
    void onExportJsonClicked();

private:
    void syncInnerConfirmPolicy();

    R9PanelLiveContext ctx_;
    bool suppressDialogs_;
    R9ConfirmHook confirmHook_;
    std::shared_ptr<detail::R9D01GatedEcProxy> ecProxy_;
    std::shared_ptr<detail::R9D01GatedSmbusProxy> ecSmbusProxy_;
    core::R8BusProbeStatus lastProbeStatus_;
    int lastProbeError_;
    QLabel *statusBanner_;
    R8GptMbPanel *inner_;
};

// ============================================================================
// 2. R9D01NvlMb3I2cHost (r9.d01.nvl_mb3_i2c / r9-nvl-mb3-i2c /
//    objectName: r9D01NvlMb3I2cPanel, mode 3)
// ============================================================================
class R9D01NvlMb3I2cHost : public QWidget {
    Q_OBJECT
public:
    explicit R9D01NvlMb3I2cHost(const R9PanelLiveContext &ctx, QWidget *parent = nullptr);
    ~R9D01NvlMb3I2cHost() override;

    R8NvlMb3Panel *innerPanel() const { return inner_; }
    QLabel *statusBanner() const { return statusBanner_; }
    QLineEdit *mmioBaseEdit() const { return mmioBaseEdit_; }

    std::uint64_t nvlI2cMmioBase() const { return mmioBase_; }
    bool setNvlI2cMmioBase(std::uint64_t mmioBase);
    bool applyMmioBaseFromInput();
    bool isVrmInitialized() const { return vrmInitialized_; }

    void setSuppressDialogs(bool suppress);
    bool suppressDialogs() const { return suppressDialogs_; }
    void setConfirmHook(R9ConfirmHook hook);

    bool saveVroToFile(const QString &directPath = QString());
    bool loadVroFromFile(const QString &directPath = QString());
    QString exportJson() const;
    bool exportJsonToFile(const QString &directPath = QString());
    bool loadOfflineCaptureJsonText(const QString &jsonText);
    bool loadOfflineCaptureJsonFile(const QString &directPath = QString());

public slots:
    bool refresh();

private slots:
    void onRefreshClicked();
    void onSetMmioBaseClicked();
    void onSaveVroClicked();
    void onLoadVroClicked();
    void onLoadJsonClicked();
    void onExportJsonClicked();

private:
    void syncInnerConfirmPolicy();
    int ensureVrmInitialized();

    R9PanelLiveContext ctx_;
    bool suppressDialogs_;
    R9ConfirmHook confirmHook_;
    bool vrmInitialized_;
    std::uint64_t mmioBase_;
    std::shared_ptr<detail::R9D01GatedEcProxy> ecProxy_;
    std::shared_ptr<detail::R9D01GatedSmbusProxy> nvlI2cProxy_;
    std::shared_ptr<detail::R9D01GatedSmbusProxy> mbSmbProxy_;
    std::shared_ptr<detail::R9D01GatedSmbusProxy> ecSmbusProxy_;
    QLineEdit *mmioBaseEdit_;
    QLabel *statusBanner_;
    R8NvlMb3Panel *inner_;
};

// ============================================================================
// 3. R9D01NvlMb3EcSmbHost (r9.d01.nvl_mb3_ecsmb / r9-nvl-mb3-ecsmb /
//    objectName: r9D01NvlMb3EcSmbPanel, mode 0)
// ============================================================================
class R9D01NvlMb3EcSmbHost : public QWidget {
    Q_OBJECT
public:
    explicit R9D01NvlMb3EcSmbHost(const R9PanelLiveContext &ctx, QWidget *parent = nullptr);
    ~R9D01NvlMb3EcSmbHost() override;

    R8NvlMb3Panel *innerPanel() const { return inner_; }
    QLabel *statusBanner() const { return statusBanner_; }
    bool isVrmInitialized() const { return vrmInitialized_; }

    void setSuppressDialogs(bool suppress);
    bool suppressDialogs() const { return suppressDialogs_; }
    void setConfirmHook(R9ConfirmHook hook);

    bool saveVroToFile(const QString &directPath = QString());
    bool loadVroFromFile(const QString &directPath = QString());
    QString exportJson() const;
    bool exportJsonToFile(const QString &directPath = QString());
    bool loadOfflineCaptureJsonText(const QString &jsonText);
    bool loadOfflineCaptureJsonFile(const QString &directPath = QString());

public slots:
    bool refresh();

private slots:
    void onRefreshClicked();
    void onSaveVroClicked();
    void onLoadVroClicked();
    void onLoadJsonClicked();
    void onExportJsonClicked();

private:
    void syncInnerConfirmPolicy();
    int ensureVrmInitialized();

    R9PanelLiveContext ctx_;
    bool suppressDialogs_;
    R9ConfirmHook confirmHook_;
    bool vrmInitialized_;
    std::shared_ptr<detail::R9D01GatedEcProxy> ecProxy_;
    std::shared_ptr<detail::R9D01GatedSmbusProxy> nvlI2cProxy_;
    std::shared_ptr<detail::R9D01GatedSmbusProxy> mbSmbProxy_;
    std::shared_ptr<detail::R9D01GatedSmbusProxy> ecSmbusProxy_;
    QLabel *statusBanner_;
    R8NvlMb3Panel *inner_;
};

// ============================================================================
// 4. R9D01MountCompassHost (r9.d01.mount_compass / r9-mount-compass /
//    objectName: r9D01MountCompassPanel, ReadOnly)
// ============================================================================
class R9D01MountCompassHost : public QWidget {
    Q_OBJECT
public:
    explicit R9D01MountCompassHost(const R9PanelLiveContext &ctx, QWidget *parent = nullptr);
    ~R9D01MountCompassHost() override;

    R8NvlPressureChartWidget *innerPanel() const { return inner_; }
    QLabel *statusBanner() const { return statusBanner_; }

    void setSuppressDialogs(bool suppress);
    bool suppressDialogs() const { return suppressDialogs_; }

    void startLiveMonitoring();
    void stopLiveMonitoring();
    bool isLiveMonitoring() const;

    QString specSummary() const;
    QString exportJson() const;
    bool exportJsonToFile(const QString &directPath = QString());
    bool loadOfflineCaptureJsonText(const QString &jsonText);
    bool loadOfflineCaptureJsonFile(const QString &directPath = QString());

public slots:
    int pollOnce();
    void showSpec();

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onPollClicked();
    void onToggleMonitorClicked();
    void onSpecClicked();
    void onLoadJsonClicked();
    void onExportJsonClicked();

private:
    void stopInnerStaleTimerIfIdle();

    R9PanelLiveContext ctx_;
    bool suppressDialogs_;
    QPushButton *monitorBtn_;
    QLabel *statusBanner_;
    R8NvlPressureChartWidget *inner_;
};

// ============================================================================
// 5. R9D01ForceSensorHost (r9.d01.force_sensor_4zone / r9-force-sensor /
//    objectName: r9D01ForceSensorPanel)
// ============================================================================
class R9D01ForceSensorHost : public QWidget {
    Q_OBJECT
public:
    explicit R9D01ForceSensorHost(const R9PanelLiveContext &ctx, QWidget *parent = nullptr);
    ~R9D01ForceSensorHost() override;

    R8ForceSensorCompatWidget *innerPanel() const { return inner_; }
    QLabel *statusBanner() const { return statusBanner_; }

    void setSuppressDialogs(bool suppress);
    bool suppressDialogs() const { return suppressDialogs_; }
    void setConfirmHook(R9ConfirmHook hook);

    int readLedMode(int &modeOut);
    int setLedMode(int mode);
    void startLivePolling();
    void stopLivePolling();

    QString specSummary() const;
    QString exportJson() const;
    bool exportJsonToFile(const QString &directPath = QString());
    bool loadOfflineCaptureJsonText(const QString &jsonText);
    bool loadOfflineCaptureJsonFile(const QString &directPath = QString());

public slots:
    core::R8ForceSensorPollResult pollOnce();
    void showSpec();

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onPollClicked();
    void onToggleMonitorClicked();
    void onLedGetClicked();
    void onGatedLedModeActivated(int index);
    void onSpecClicked();
    void onLoadJsonClicked();
    void onExportJsonClicked();

private:
    R9PanelLiveContext ctx_;
    bool suppressDialogs_;
    R9ConfirmHook confirmHook_;
    int lastLedMode_;
    std::vector<core::R8ForceSensorZoneSample> lastZones_;
    QPushButton *monitorBtn_;
    QLabel *statusBanner_;
    R8ForceSensorCompatWidget *inner_;
};

// ============================================================================
// 6. R9D01DramRgbHost (r9.d01.dram_rgb / r9-dram-rgb /
//    objectName: r9D01DramRgbPanel)
// ============================================================================
class R9D01DramRgbHost : public QWidget {
    Q_OBJECT
public:
    explicit R9D01DramRgbHost(const R9PanelLiveContext &ctx, QWidget *parent = nullptr);
    ~R9D01DramRgbHost() override;

    R8DramRgbWidget *innerPanel() const { return inner_; }
    QLabel *statusBanner() const { return statusBanner_; }
    QComboBox *busCombo() const { return busCombo_; }

    QString selectedBusName() const;
    bool selectBus(const QString &busName);
    bool hasSelectedBusTransport() const;
    int lastApplyError() const { return lastApplyError_; }

    void setSuppressDialogs(bool suppress);
    bool suppressDialogs() const { return suppressDialogs_; }
    void setConfirmHook(R9ConfirmHook hook);

    bool applyCurrentSelection();
    bool applyDarkAll();
    void stopAnimation();

    QString exportJson() const;
    bool exportJsonToFile(const QString &directPath = QString());
    bool loadOfflineCaptureJsonText(const QString &jsonText);
    bool loadOfflineCaptureJsonFile(const QString &directPath = QString());

public slots:
    core::R8DramRgbProbeResult probe();

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onBusIndexChanged(int index);
    void onProbeClicked();
    void onGatedApplyClicked();
    void onDarkClicked();
    void onStopAnimClicked();
    void onLoadJsonClicked();
    void onExportJsonClicked();

private:
    std::shared_ptr<core::R8SmbusI2cTransport> transportForBusIndex(int index) const;
    bool runGatedInnerApply(const QString &actionDesc);

    R9PanelLiveContext ctx_;
    std::shared_ptr<core::R8Clock> effectiveClock_;
    std::shared_ptr<detail::R9D01DramRgbBusAdapter> busAdapter_;
    bool suppressDialogs_;
    R9ConfirmHook confirmHook_;
    core::R8DramRgbProbeResult lastProbe_;
    int lastApplyError_;
    QComboBox *busCombo_;
    QLabel *statusBanner_;
    R8DramRgbWidget *inner_;
};

// ============================================================================
// 7. R9D01Am5TunersHost (r9.d01.am5_tuners / r9-am5-tuners /
//    objectName: r9D01Am5TunersPanel)
// ============================================================================
class R9D01Am5TunersHost : public QWidget {
    Q_OBJECT
public:
    explicit R9D01Am5TunersHost(const R9PanelLiveContext &ctx, QWidget *parent = nullptr);
    ~R9D01Am5TunersHost() override;

    R8Am5TunersWidget *innerPanel() const { return inner_; }
    QLabel *statusBanner() const { return statusBanner_; }

    void setSuppressDialogs(bool suppress);
    bool suppressDialogs() const { return suppressDialogs_; }
    void setConfirmHook(R9ConfirmHook hook);

    core::R8Am5TunersOpResult applyToHardware();
    QString metadataSummary() const;
    QString exportJson() const;
    bool exportJsonToFile(const QString &directPath = QString());
    bool loadOfflineCaptureJsonText(const QString &jsonText);
    bool loadOfflineCaptureJsonFile(const QString &directPath = QString());

public slots:
    core::R8Am5TunersOpResult refresh();
    void showMetadata();

private slots:
    void onRefreshClicked();
    void onGatedApplyClicked();
    void onMetaClicked();
    void onLoadJsonClicked();
    void onExportJsonClicked();

private:
    R9PanelLiveContext ctx_;
    std::shared_ptr<core::R8Clock> effectiveClock_;
    bool suppressDialogs_;
    R9ConfirmHook confirmHook_;
    QLabel *statusBanner_;
    R8Am5TunersWidget *inner_;
};

// ============================================================================
// 8. R9D01Tr5Vrm0Host (r9.d01.tr5_vrm0 / r9-tr5-vrm0 /
//    objectName: r9D01Tr5Vrm0Panel, @ 0x84)
// ============================================================================
class R9D01Tr5Vrm0Host : public QWidget {
    Q_OBJECT
public:
    explicit R9D01Tr5Vrm0Host(const R9PanelLiveContext &ctx, QWidget *parent = nullptr);
    ~R9D01Tr5Vrm0Host() override;

    R8Am5VrmModuleWidget *innerPanel() const { return inner_; }
    QLabel *statusBanner() const { return statusBanner_; }

    void setSuppressDialogs(bool suppress);
    bool suppressDialogs() const { return suppressDialogs_; }
    void setConfirmHook(R9ConfirmHook hook);

    core::R8Am5VrmOpResult applyRail(int railIndex);
    QString exportJson() const;
    bool exportJsonToFile(const QString &directPath = QString());
    bool loadOfflineCaptureJsonText(const QString &jsonText);
    bool loadOfflineCaptureJsonFile(const QString &directPath = QString());

public slots:
    core::R8Am5VrmOpResult initializeVrm();
    core::R8Am5VrmOpResult refresh();

private slots:
    void onInitClicked();
    void onRefreshClicked();
    void onGatedApplyVCoreClicked();
    void onGatedApplyVSocClicked();
    void onLoadJsonClicked();
    void onExportJsonClicked();

private:
    R9PanelLiveContext ctx_;
    std::shared_ptr<core::R8Clock> effectiveClock_;
    bool suppressDialogs_;
    R9ConfirmHook confirmHook_;
    QLabel *statusBanner_;
    R8Am5VrmModuleWidget *inner_;
};

// ============================================================================
// 9. R9D01Tr5Vrm1Host (r9.d01.tr5_vrm1 / r9-tr5-vrm1 /
//    objectName: r9D01Tr5Vrm1Panel, @ 0x90)
// ============================================================================
class R9D01Tr5Vrm1Host : public QWidget {
    Q_OBJECT
public:
    explicit R9D01Tr5Vrm1Host(const R9PanelLiveContext &ctx, QWidget *parent = nullptr);
    ~R9D01Tr5Vrm1Host() override;

    R8Am5VrmModuleWidget *innerPanel() const { return inner_; }
    QLabel *statusBanner() const { return statusBanner_; }

    void setSuppressDialogs(bool suppress);
    bool suppressDialogs() const { return suppressDialogs_; }
    void setConfirmHook(R9ConfirmHook hook);

    core::R8Am5VrmOpResult applyRail(int railIndex);
    QString exportJson() const;
    bool exportJsonToFile(const QString &directPath = QString());
    bool loadOfflineCaptureJsonText(const QString &jsonText);
    bool loadOfflineCaptureJsonFile(const QString &directPath = QString());

public slots:
    core::R8Am5VrmOpResult initializeVrm();
    core::R8Am5VrmOpResult refresh();

private slots:
    void onInitClicked();
    void onRefreshClicked();
    void onGatedApplyVCoreClicked();
    void onGatedApplyVSocClicked();
    void onLoadJsonClicked();
    void onExportJsonClicked();

private:
    R9PanelLiveContext ctx_;
    std::shared_ptr<core::R8Clock> effectiveClock_;
    bool suppressDialogs_;
    R9ConfirmHook confirmHook_;
    QLabel *statusBanner_;
    R8Am5VrmModuleWidget *inner_;
};

// ============================================================================
// Domain D01 Tab Mounting Factory (all 9 R8.3 live-wired panels)
// ============================================================================
void addR9D01Tabs(QTabWidget *tabs, const R9PanelLiveContext &ctx);

} } // namespace octool::gui
