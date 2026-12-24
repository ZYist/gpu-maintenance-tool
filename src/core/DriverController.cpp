#include "core/DriverController.h"

#include <QProcessEnvironment>

DriverController::DriverController(IBackend* backend, QObject* parent)
    : QObject(parent), m_backend(backend), m_source(backend->source())
{
    m_result.source = m_source;
    backend->setParent(this);
    connect(backend, &IBackend::log, this, [this](quint64 id, const QString& message) {
        if (m_busy && !m_finishing && !m_cancelled && id == m_taskId)
            emit log(id, message);
    });
    connect(backend, &IBackend::result, this, [this](const DetectionResult& result) {
        if (m_busy && !m_finishing && !m_cancelled && !m_received
            && result.taskId == m_taskId && result.source == m_source)
        {
            m_result = result;
            m_result.gpu = DetectionResult{}.gpu;
            if (m_source == Source::Real)
            {
                m_result.planValid = m_result.ready = false;
                if (m_result.preflight.value("match").toString() != QStringLiteral("matched"))
                {
                    m_result.packages.clear();
                    m_result.currentVersion = m_result.targetVersion = m_result.packageStatus =
                        QStringLiteral("待预检");
                }
            }
            m_received = true;
        }
    });
    connect(backend, &IBackend::cleared, this, &DriverController::complete);
}

void DriverController::complete(quint64 id)
{
    if (!m_busy || m_finishing || id != m_taskId)
        return;
    // Hold the gate through all synchronous terminal notifications.
    m_finishing = true;
    if (m_cancelled)
    {
        m_result = DetectionResult{};
        m_result.source = m_source;
        m_result.taskId = id;
        m_result.reason = QStringLiteral("检测已取消");
        m_result.advice = QStringLiteral("请核对系统信息后重新检测。");
    }
    else if (!m_received)
        m_result.reason = QStringLiteral("系统检测失败：缺少检测结果，请重新检测。");
    const bool fakeReady = m_source == Source::Fake && m_result.ready && m_result.planValid
        && !m_result.packages.isEmpty() && m_result.errors.isEmpty();
    const bool prepareReady = !m_recoveryRequired && m_received && !m_backend->installationCommand(m_result).isEmpty();
    m_state = !m_cancelled && (fakeReady || prepareReady) ? State::Ready : State::Blocked;
    if ((m_recoveryRequired || m_result.recoveryRequired) && !m_cancelled)
    {
        m_state = State::Blocked;
        m_result.reason = QStringLiteral("上次安装结果不明确，需管理员检查包状态并完成必要恢复；本次会话不再安装。");
    }
    else if (!m_cancelled && m_received && m_source == Source::Real
        && m_result.preflight["previewRc"] == QJsonValue(21))
    {
        m_state = State::UpToDate;
    }
    else if (prepareReady && m_source == Source::Real)
    {
        m_result.reason = QStringLiteral("预检通过；仍需管理员授权、重新检查完整 APT 计划并确认，依赖可能联网。此时尚未安装。");
        m_result.packageStatus = QStringLiteral("三个驱动组件已核对（待正式安装确认）");
    }
    emit resultChanged(m_result);
    emit stateChanged(id, m_state);
    m_started = false;
    m_busy = false;
    emit cleared(id);
    m_finishing = false;
}

void DriverController::refresh()
{
    // The backend may still be delivering cleared(A) to other direct slots.
    if (m_busy || m_finishing || m_backend->busy())
        return;
    m_busy = true;
    m_received = false;
    m_cancelled = false;
    m_started = false;
    m_result = DetectionResult{};
    m_result.source = m_source;
    m_result.taskId = ++m_taskId;
    m_state = State::Checking;
    emit stateChanged(m_taskId, m_state);
    if (!m_cancelled)
        emit log(m_taskId, QStringLiteral("开始检测系统与架构"));
    if (m_cancelled)
    {
        complete(m_taskId);
        return;
    }
    m_started = true;
    m_backend->check(m_taskId);
}

void DriverController::cancel()
{
    if (installing())
    {
        if (canCancelInstall())
        {
            m_cancelled = true;
            m_installProcess->closeWriteChannel();
            m_state = State::PreparingInstall;
            emit stateChanged(m_taskId, m_state);
        }
        return;
    }
    if (m_busy && !m_finishing && !m_cancelled)
    {
        m_cancelled = true;
        if (m_started)
            m_backend->cancel();
    }
}

void DriverController::prepareInstall()
{
    if (m_busy || m_finishing || m_backend->busy() || !canPrepareInstall()) return;
    auto command = m_backend->installationCommand(m_result);
    if (command.isEmpty()) return;
    m_busy = true;
    m_installStage = 0;
    m_installConfirmed = m_installProtocolError = m_cancelled = false;
    m_installBuffer.clear();
    m_installPlan.clear();
    auto* process = new QProcess(this);
    m_installProcess = process;
    ++m_taskId;
    m_state = State::PreparingInstall;
    process->setProgram(command.takeFirst());
    process->setArguments(command);
    process->setWorkingDirectory("/");
    // PolicyKit 通过会话身份授权，不向特权进程传递调用者的配置或加载路径。
    QProcessEnvironment environment;
    environment.insert("PATH", "/usr/bin:/bin");
    environment.insert("LANG", "C.UTF-8");
    process->setProcessEnvironment(environment);
    connect(process, &QProcess::readyReadStandardOutput, this, &DriverController::drainInstaller);
    connect(process, &QProcess::readyReadStandardError, this, &DriverController::drainInstaller);
    connect(process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            &DriverController::finishInstaller);
    connect(process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) finishInstaller(-1, QProcess::NormalExit);
        else m_installProtocolError = true;
    });
    emit stateChanged(m_taskId, m_state);
    process->start();
}

void DriverController::drainInstaller()
{
    if (!m_installProcess) return;
    emit installLog(m_taskId, m_installProcess->readAllStandardError());
    const auto bytes = m_installProcess->readAllStandardOutput();
    if (m_installProtocolError) return;
    m_installBuffer += bytes;
    // 完整计划独立于可截断的滚动日志，超限直接拒绝确认。
    if (m_installBuffer.size() > 180000)
    {
        m_installProtocolError = true;
        if (!m_installConfirmed) m_installProcess->closeWriteChannel();
        return;
    }
    int end;
    while ((end = m_installBuffer.indexOf('\n')) >= 0)
    {
        const auto line = m_installBuffer.left(end);
        m_installBuffer.remove(0, end + 1);
        if (m_installStage == 0 && m_installPlan.isEmpty() && line.startsWith("GPU_GUI_PLAN_V1 "))
        {
            const auto encoded = line.mid(sizeof("GPU_GUI_PLAN_V1 ") - 1);
            const auto raw = QByteArray::fromBase64(encoded);
            if (!isReadablePlan(raw) || raw.toBase64() != encoded)
            {
                m_installProtocolError = true;
                m_installProcess->closeWriteChannel();
                break;
            }
            m_installPlan = QString::fromUtf8(raw);
        }
        else if (m_installStage == 0 && !m_installPlan.isEmpty() && line == "GPU_GUI_CONFIRM_V1")
        {
            m_installStage = 1;
            if (m_finishing)
            {
                m_installProtocolError = true;
                break;
            }
            if (!m_cancelled)
            {
                m_state = State::ConfirmingInstall;
                emit stateChanged(m_taskId, m_state);
            }
        }
        else if (m_installStage == 1 && m_installConfirmed && line == "GPU_GUI_INSTALLING_V1")
        {
            m_installStage = 2;
            m_state = State::Installing;
            emit stateChanged(m_taskId, m_state);
        }
        else if (m_installStage == 2 && line == "GPU_GUI_SUCCESS_V1")
            m_installStage = 3;
        else
        {
            m_installProtocolError = true;
            if (!m_installConfirmed) m_installProcess->closeWriteChannel();
            break;
        }
    }
}

void DriverController::confirmInstall(bool accepted)
{
    if (!installing() || m_finishing || m_state != State::ConfirmingInstall || m_installConfirmed || m_installProtocolError || m_cancelled) return;
    if (!accepted)
    {
        cancel();
        return;
    }
    m_installConfirmed = accepted;
    if (accepted && m_installProcess->write("y\n") != 2) m_installProtocolError = true;
    m_installProcess->closeWriteChannel();
    m_state = State::RecheckingInstall;
    emit stateChanged(m_taskId, m_state);
}

void DriverController::finishInstaller(int code, QProcess::ExitStatus status)
{
    if (!installing() || m_finishing) return;
    m_finishing = true;
    drainInstaller();
    m_installProcess->disconnect(this);
    m_installProcess->deleteLater();
    m_installProcess = nullptr;
    const bool valid = !m_installProtocolError && m_installBuffer.isEmpty() && status == QProcess::NormalExit;
    if (valid && code == 0 && m_installStage == 3 && m_installConfirmed)
    {
        // 脚本只有在所有目标的 DPKG 状态和实际版本核验后才报告成功。
        m_result.taskId = m_taskId;
        m_result.ready = m_result.planValid = false;
        for (auto& row : m_result.packages)
        {
            row.current = row.target;
            row.currentNotInstalled = false;
            row.action = "unchanged";
        }
        m_result.preflight = {};
        m_result.packageStatus = QStringLiteral("安装后包版本全部核验通过");
        m_result.reason = QStringLiteral("软件包已安装并核验，请手动重启后验证 GPU 功能。");
        m_state = State::InstallSucceeded;
        emit resultChanged(m_result);
    }
    else if (valid && m_installConfirmed && m_installStage == 1 && code == 18)
        m_state = State::PlanChanged;
    else if (valid && !m_installConfirmed && m_installStage == 0 && code == 21)
    {
        m_result.packages.clear();
        m_result.preflight = {};
        m_result.currentVersion = m_result.targetVersion = m_result.packageStatus = QStringLiteral("待重新检测");
        m_result.reason = QStringLiteral("软件包版本一致，无需安装；请重新检测以查看当前版本。");
        m_result.planValid = m_result.ready = false;
        m_state = State::NoChanges;
        emit resultChanged(m_result);
    }
    else if (valid && !m_installConfirmed && (code == 15 || (m_installStage == 0 && code == 126)))
        m_state = State::InstallCancelled;
    else if (valid && m_installConfirmed && m_installStage == 1 && (code == 12 || code == 13 || code == 19))
        m_state = code == 12 ? State::InstallSpaceInsufficient : code == 13 ? State::InstallBusy : State::InstallConditionsUnknown;
    else if (valid && code != 0 && !m_installConfirmed)
        m_state = State::InstallFailed;
    else
    {
        m_state = State::InstallUnknown;
        if (m_installConfirmed) m_recoveryRequired = true;
    }
    emit stateChanged(m_taskId, m_state);
    m_busy = false;
    emit cleared(m_taskId);
    m_finishing = false;
}
