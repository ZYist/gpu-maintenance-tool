#pragma once

#include "backend/driver/DriverBackend.h"

class DriverController : public QObject
{
    Q_OBJECT
public:
    enum class State { Idle, Checking, Blocked, Ready, UpToDate, PreparingInstall, ConfirmingInstall,
                       RecheckingInstall, Installing, InstallSucceeded, InstallFailed, InstallCancelled, InstallUnknown, NoChanges, PlanChanged,
                       InstallSpaceInsufficient, InstallBusy, InstallConditionsUnknown };
    Q_ENUM(State)
    explicit DriverController(IBackend* backend, QObject* parent = nullptr);
    State state() const { return m_state; }
    Source source() const { return m_source; }
    quint64 taskId() const { return m_taskId; }
    const DetectionResult& current() const { return m_result; }
    bool busy() const { return m_busy; }
    bool installing() const { return m_installProcess != nullptr; }
    QString installationPlan() const { return m_installPlan; }
    bool canCancelInstall() const { return installing() && !m_installConfirmed && !m_cancelled && !m_finishing; }
    bool canPrepareInstall() const { return m_state == State::Ready && !m_backend->installationCommand(m_result).isEmpty(); }

public slots:
    void refresh();
    void cancel();
    void prepareInstall();
    void confirmInstall(bool accepted);

signals:
    void stateChanged(quint64 taskId, State state);
    void resultChanged(const DetectionResult& result);
    void log(quint64 taskId, const QString& message);
    void cleared(quint64 taskId);
    void installLog(quint64 taskId, const QByteArray& bytes);

private:
    void complete(quint64 id);
    void drainInstaller();
    void finishInstaller(int code, QProcess::ExitStatus status);

    IBackend* const m_backend;
    const Source m_source;
    State m_state = State::Idle;
    quint64 m_taskId = 0;
    DetectionResult m_result;
    bool m_busy = false;
    bool m_received = false;
    bool m_cancelled = false;
    bool m_finishing = false;
    bool m_started = false;
    QProcess* m_installProcess = nullptr;
    QByteArray m_installBuffer;
    QString m_installPlan;
    int m_installStage = 0;
    bool m_installConfirmed = false;
    bool m_installProtocolError = false;
    bool m_recoveryRequired = false;
};
