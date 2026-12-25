// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "core/r8_new_panels.h"

#include <QColor>
#include <QString>
#include <QThread>
#include <QWidget>

#include <array>
#include <atomic>
#include <functional>
#include <memory>

class QCloseEvent;
class QLabel;
class QLineEdit;
class QPaintEvent;
class QPushButton;
class QTimer;

namespace octool { namespace gui {

using R8ConfirmCallback = std::function<bool(const QString &title, const QString &message)>;

// ============================================================================
// 1. R8GptMbPanel - Strix Halo Motherboard Tuning Panel (gpt_mb)
// ============================================================================

class R8GptMbPanel : public QWidget {
    Q_OBJECT
public:
    R8GptMbPanel(std::shared_ptr<octool::core::R8EcTransport> ec,
                 std::shared_ptr<octool::core::R8SmbusI2cTransport> ecSmbus,
                 bool strixHalo = true,
                 QWidget *parent = nullptr);
    ~R8GptMbPanel() override;

    void setConfirmWrites(bool enabled) { confirmWrites_ = enabled; }
    void setShowInfoDialogs(bool enabled) { showInfoDialogs_ = enabled; }
    void setConfirmCallback(R8ConfirmCallback cb) { confirmCb_ = std::move(cb); }

    const octool::core::R8GptMbSnapshot &lastSnapshot() const { return lastSnapshot_; }
    QString statusText() const;

public slots:
    bool refresh();
    void on_pushButton_clicked();
    void on_pushButton_2_clicked();
    void on_pushButton_5_clicked();

private:
    bool confirmWrite(const QString &actionTitle, const QString &summary);
    void applySnapshotToUi(const octool::core::R8GptMbSnapshot &snap);
    void setStatus(const QString &text, bool isError);

    std::shared_ptr<octool::core::R8EcTransport> ec_;
    std::shared_ptr<octool::core::R8SmbusI2cTransport> ecSmbus_;
    octool::core::R8GptMbController controller_;
    octool::core::R8GptMbSnapshot lastSnapshot_;
    bool confirmWrites_ = true;
    bool showInfoDialogs_ = true;
    R8ConfirmCallback confirmCb_;

    // Live value labels (exact Ui_gpt_mb objectNames)
    QLabel *label_8_ = nullptr;   // Vcore
    QLabel *label_9_ = nullptr;   // VCCD
    QLabel *label_10_ = nullptr;  // VSOC
    QLabel *label_11_ = nullptr;  // VDDIO A
    QLabel *label_12_ = nullptr;  // VDDIO B
    QLabel *label_13_ = nullptr;  // MemVDDQ A
    QLabel *label_14_ = nullptr;  // MemVDDQ B
    QLabel *label_50_ = nullptr;  // DRAM VDD A Offset
    QLabel *label_16_ = nullptr;  // DRAM VDD B Offset
    QLabel *label_17_ = nullptr;  // 1V8
    QLabel *label_28_ = nullptr;  // VCore OCP
    QLabel *label_29_ = nullptr;  // VCCD OCP
    QLabel *label_30_ = nullptr;  // VSOC OCP
    QLabel *label_39_ = nullptr;  // VMax
    QLabel *label_42_ = nullptr;  // VMin
    QLabel *statusLabel_ = nullptr;

    // Input edits (exact Ui_gpt_mb objectNames)
    QLineEdit *lineEdit_ = nullptr;    // Vcore
    QLineEdit *lineEdit_2_ = nullptr;  // VCCD
    QLineEdit *lineEdit_3_ = nullptr;  // VSOC
    QLineEdit *lineEdit_4_ = nullptr;  // VDDIO A
    QLineEdit *lineEdit_5_ = nullptr;  // VDDIO B
    QLineEdit *lineEdit_6_ = nullptr;  // MemVDDQ A
    QLineEdit *lineEdit_7_ = nullptr;  // MemVDDQ B
    QLineEdit *lineEdit_8_ = nullptr;  // DRAM VDD A Offset
    QLineEdit *lineEdit_9_ = nullptr;  // DRAM VDD B Offset
    QLineEdit *lineEdit_15_ = nullptr; // 1V8
    QLineEdit *lineEdit_12_ = nullptr; // VCore OCP
    QLineEdit *lineEdit_13_ = nullptr; // VCCD OCP
    QLineEdit *lineEdit_14_ = nullptr; // VSOC OCP
    QLineEdit *lineEdit_20_ = nullptr; // VMax
    QLineEdit *lineEdit_19_ = nullptr; // VMin

    QPushButton *pushButton_ = nullptr;
    QPushButton *pushButton_2_ = nullptr;
    QPushButton *pushButton_5_ = nullptr;
};

// ============================================================================
// 2. R8NvlMb3Panel - Nova Lake Dual-Mode Motherboard Tuning Panel (nvl_mb3)
// ============================================================================

class R8NvlMb3Panel : public QWidget {
    Q_OBJECT
public:
    R8NvlMb3Panel(int mode,
                  std::shared_ptr<octool::core::R8EcTransport> ec,
                  std::shared_ptr<octool::core::R8SmbusI2cTransport> nvlI2c,
                  std::shared_ptr<octool::core::R8SmbusI2cTransport> mbSmb,
                  std::shared_ptr<octool::core::R8SmbusI2cTransport> ecSmbus,
                  QWidget *parent = nullptr);
    ~R8NvlMb3Panel() override;

    bool isValidMode() const { return controller_.isValid(); }
    int ctorMode() const { return controller_.rawMode(); }
    octool::core::R8NvlMb3Mode mode() const { return controller_.mode(); }

    void setConfirmWrites(bool enabled) { confirmWrites_ = enabled; }
    void setShowInfoDialogs(bool enabled) { showInfoDialogs_ = enabled; }
    void setConfirmCallback(R8ConfirmCallback cb) { confirmCb_ = std::move(cb); }

    const octool::core::R8NvlMb3Snapshot &lastSnapshot() const { return lastSnapshot_; }
    QString statusText() const;

    // File-backed .vro helpers (used by pushButton_3/4 and unit tests)
    bool saveProfileToFile(const QString &filePath);
    bool loadProfileFromFile(const QString &filePath);

public slots:
    bool refresh();
    void on_pushButton_clicked();
    void on_pushButton_2_clicked();
    void on_pushButton_3_clicked();
    void on_pushButton_4_clicked();
    void on_pushButton_5_clicked();

private:
    bool confirmWrite(const QString &actionTitle, const QString &summary);
    void applySnapshotToUi(const octool::core::R8NvlMb3Snapshot &snap);
    void setStatus(const QString &text, bool isError);

    std::shared_ptr<octool::core::R8EcTransport> ec_;
    std::shared_ptr<octool::core::R8SmbusI2cTransport> nvlI2c_;
    std::shared_ptr<octool::core::R8SmbusI2cTransport> mbSmb_;
    std::shared_ptr<octool::core::R8SmbusI2cTransport> ecSmbus_;
    octool::core::R8NvlMb3Controller controller_;
    octool::core::R8NvlMb3Snapshot lastSnapshot_;
    bool confirmWrites_ = true;
    bool showInfoDialogs_ = true;
    R8ConfirmCallback confirmCb_;

    // Value labels (exact Ui_nvl_mb objectNames)
    QLabel *label_8_ = nullptr;   // Vcore
    QLabel *label_9_ = nullptr;   // VCCSA
    QLabel *label_10_ = nullptr;  // VCCIO
    QLabel *label_11_ = nullptr;  // 1.8V_CPU
    QLabel *label_12_ = nullptr;  // 1.8V_SOC
    QLabel *label_13_ = nullptr;  // 1.8V_Quiet
    QLabel *label_14_ = nullptr;  // VNNAON
    QLabel *label_25_ = nullptr;  // VNN_Quiet (HIDDEN)
    QLabel *label_28_ = nullptr;  // MC Volt
    QLabel *label_38_ = nullptr;  // VCCIO_Quiet (HIDDEN)
    QLabel *label_29_ = nullptr;  // 1.8V_A
    QLabel *label_35_ = nullptr;  // 0.85V
    QLabel *label_31_ = nullptr;  // 1.25V
    QLabel *label_34_ = nullptr;  // GT
    QLabel *label_20_ = nullptr;  // VCore LL
    QLabel *label_21_ = nullptr;  // VCCSA LL
    QLabel *label_22_ = nullptr;  // VCore OCP
    QLabel *label_23_ = nullptr;  // VCCSA OCP
    QLabel *label_43_ = nullptr;  // VCore Offset
    QLabel *label_39_ = nullptr;  // VMax (HIDDEN)
    QLabel *label_42_ = nullptr;  // VMin (HIDDEN)
    QLabel *statusLabel_ = nullptr;

    // Input edits (exact Ui_nvl_mb objectNames)
    QLineEdit *lineEdit_ = nullptr;    // Vcore
    QLineEdit *lineEdit_2_ = nullptr;  // VCCSA
    QLineEdit *lineEdit_3_ = nullptr;  // VCCIO
    QLineEdit *lineEdit_4_ = nullptr;  // 1.8V_CPU
    QLineEdit *lineEdit_5_ = nullptr;  // 1.8V_SOC
    QLineEdit *lineEdit_6_ = nullptr;  // 1.8V_Quiet
    QLineEdit *lineEdit_7_ = nullptr;  // VNNAON
    QLineEdit *lineEdit_12_ = nullptr; // VNN_Quiet (HIDDEN)
    QLineEdit *lineEdit_13_ = nullptr; // MC Volt
    QLineEdit *lineEdit_18_ = nullptr; // VCCIO_Quiet (HIDDEN)
    QLineEdit *lineEdit_14_ = nullptr; // 1.8V_A
    QLineEdit *lineEdit_17_ = nullptr; // 0.85V
    QLineEdit *lineEdit_15_ = nullptr; // 1.25V
    QLineEdit *lineEdit_16_ = nullptr; // GT
    QLineEdit *lineEdit_8_ = nullptr;  // VCore LL
    QLineEdit *lineEdit_9_ = nullptr;  // VCCSA LL
    QLineEdit *lineEdit_10_ = nullptr; // VCore OCP
    QLineEdit *lineEdit_11_ = nullptr; // VCCSA OCP
    QLineEdit *lineEdit_21_ = nullptr; // VCore Offset
    QLineEdit *lineEdit_20_ = nullptr; // VMax (HIDDEN)
    QLineEdit *lineEdit_19_ = nullptr; // VMin (HIDDEN)

    QPushButton *pushButton_ = nullptr;
    QPushButton *pushButton_2_ = nullptr;
    QPushButton *pushButton_3_ = nullptr;
    QPushButton *pushButton_4_ = nullptr;
    QPushButton *pushButton_5_ = nullptr; // HIDDEN
};

// ============================================================================
// 3. R8NvlPressureWorker, R8NvlPressureChartView & R8NvlPressureChartWidget
//    ("Mount Compass" - pure QPainter, zero QtCharts dependency, zero leaks!)
// ============================================================================

class R8NvlPressureWorker : public QThread {
    Q_OBJECT
public:
    explicit R8NvlPressureWorker(std::shared_ptr<octool::core::R8EcTransport> ec,
                                 int pollIntervalMs = 100,
                                 QObject *parent = nullptr);
    ~R8NvlPressureWorker() override;

    void setPollIntervalMs(int ms);
    void startPolling();
    void requestStop();
    bool stopAndWait(unsigned long timeoutMs = 1500);
    bool isStopRequested() const { return stopRequested_.load(); }

signals:
    // Exact 2-arg signature matching nvl_pressure_worker::done(int, int)
    void done(int index, int percent);
    void readFailed(int errorCode);

protected:
    void run() override;

private:
    std::shared_ptr<octool::core::R8EcTransport> ec_;
    std::atomic<bool> stopRequested_{false};
    std::atomic<int> pollIntervalMs_{100};
};

class R8NvlPressureChartView : public QWidget {
    Q_OBJECT
public:
    explicit R8NvlPressureChartView(QWidget *parent = nullptr);
    ~R8NvlPressureChartView() override = default;

    static QColor warmthColor(int value);

    void updateValue(int index, int value);
    void setFrame(const octool::core::R8NvlPressureFrame &frame);
    void clearStale(int errorCode, const QString &reason);

    int barValue(int index) const;
    int displayValue(int index) const;
    bool isValidSample(int index) const;
    bool isStale() const { return stale_; }
    int lastError() const { return lastError_; }
    std::uint64_t paintCount() const { return paintCount_; }

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    std::array<int, 8> barValues_{{0, 0, 0, 0, 0, 0, 0, 0}};
    std::array<int, 8> displayValues_{{0, 0, 0, 0, 0, 0, 0, 0}};
    std::array<bool, 8> valid_{{false, false, false, false, false, false, false, false}};
    bool stale_ = false;
    int lastError_ = 0;
    QString staleReason_;
    std::uint64_t paintCount_ = 0;
};

class R8NvlPressureChartWidget : public QWidget {
    Q_OBJECT
public:
    explicit R8NvlPressureChartWidget(std::shared_ptr<octool::core::R8EcTransport> ec,
                                      int pollIntervalMs = 100,
                                      int staleTimeoutMs = 1000,
                                      bool autoStart = true,
                                      QWidget *parent = nullptr);
    ~R8NvlPressureChartWidget() override;

    static QColor warmthColor(int value);

    void setStaleTimeoutMs(int ms);
    void startMonitoring();
    void stopMonitoring();
    bool isMonitoring() const;

    R8NvlPressureChartView *chartView() const { return chartView_; }
    QLabel *valueLabel(int index) const;
    QString statusText() const;
    const octool::core::R8NvlPressureFrame &frame() const { return engine_.frame(); }

public slots:
    // Exact slot names mirroring NVLPressureChartWidget
    void pm0_monitor(int index, int percent);
    void set_value(int index, int val);

private slots:
    void onReadFailed(int errorCode);
    void onStaleTimeout();

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    void clearStaleUi(int errorCode, const QString &reason);

    std::shared_ptr<octool::core::R8EcTransport> ec_;
    octool::core::R8NvlPressureEngine engine_;
    R8NvlPressureWorker *worker_ = nullptr;
    R8NvlPressureChartView *chartView_ = nullptr;
    std::array<QLabel *, 8> valueLabels_{{nullptr, nullptr, nullptr, nullptr,
                                          nullptr, nullptr, nullptr, nullptr}};
    QLabel *statusLabel_ = nullptr;
    QTimer *staleTimer_ = nullptr;
    int staleTimeoutMs_ = 1000;
};

} } // namespace octool::gui
