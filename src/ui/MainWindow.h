#pragma once

#include "core/DriverController.h"
#include <QMainWindow>
#include <QPointer>
#include <memory>

class QDialog;
class QLabel;
class QPushButton;
class LogView;
class QProgressBar;
class QTableWidget;
class QWidget;

class MainWindow : public QMainWindow
{
    Q_OBJECT
public:
    explicit MainWindow(IBackend* backend, bool desktopTest = false, bool testOpenDetails = false,
                        bool testLogStress = false);
    DriverController* controller() const { return m_controller; }

protected:
    void closeEvent(QCloseEvent* event) override;

private:
    void applyState(quint64 id, DriverController::State state);
    void applyResult(const DetectionResult& result);
    void showDetails();
    void showInstallConfirmation();
    void updateComponents(const DetectionResult& result);
    void setStatusTone(const QString& tone);
    QString sourced(const QString& text) const;
    void reportDesktop(quint64 id);
#ifdef GPU_DEVELOPMENT
    void reportDetails();
    void startLogStress(quint64 id);
#endif

    DriverController* m_controller;
    QLabel *m_osName, *m_osVersion, *m_cpu, *m_deb, *m_current, *m_target, *m_gpu;
    QLabel *m_package, *m_reason, *m_status, *m_exportFeedback, *m_planSummary, *m_installReason;
    QLabel *m_statusHint, *m_sourceHint, *m_statusIcon;
    QWidget* m_statusCard;
    QTableWidget* m_components;
    QPushButton *m_refresh, *m_details, *m_install, *m_export, *m_confirmInstall, *m_cancelInstall, *m_logToggle;
    LogView* m_log;
    QProgressBar* m_progress;
    QPointer<QDialog> m_detailsDialog;
    QPointer<QDialog> m_installDialog;
    bool m_desktopTest;
#ifdef GPU_DEVELOPMENT
    bool m_testOpenDetails;
    bool m_testLogStress;
#endif
    bool m_closing = false;
    quint64 m_installRound = 0;
};

// 正式程序与测试共用同一参数选择及首次检测入口。
std::unique_ptr<MainWindow> createDefaultWindow(const QStringList& arguments);
