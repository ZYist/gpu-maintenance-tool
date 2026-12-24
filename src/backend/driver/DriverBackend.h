#pragma once

#include "platform/SystemInfo.h"
#include <QObject>
#include <QProcess>
#include <QTimer>
#include <QVector>
#include <QJsonObject>

bool isReadablePlan(const QByteArray& raw);

struct PackageRow
{
    QString name, current, target, architecture, action;
    bool currentNotInstalled = false;
};

enum class Source { Real, Fake };

struct DetectionResult
{
    quint64 taskId = 0;
    Source source = Source::Real;
    SystemInfo::OsRelease os;
    QString cpuRaw, cpu, deb;
    bool paired = false;
    bool firstTarget = false;
    QStringList errors;
    QString reason, advice;
    QString currentVersion = QStringLiteral("待预检");
    QString targetVersion = QStringLiteral("待预检");
    QString packageStatus = QStringLiteral("待预检");
    QString gpu = QStringLiteral("未知（本阶段不验证真实 GPU）");
    QVector<PackageRow> packages;
    QJsonObject preflight;  // Validated private protocol, never a source of installation authority.
    bool planValid = false;
    bool ready = false;
    bool recoveryRequired = false;
};
Q_DECLARE_METATYPE(DetectionResult)

class IBackend : public QObject
{
    Q_OBJECT
public:
    explicit IBackend(Source source = Source::Real, QObject* parent = nullptr)
        : QObject(parent), m_source(source) {}
    Source source() const { return m_source; }
    // Busy includes synchronous terminal signal publication, not just process execution.
    virtual bool busy() const = 0;
    virtual void check(quint64 taskId) = 0;
    virtual void cancel() = 0;
    virtual QStringList installationCommand(const DetectionResult&) const { return {}; }
signals:
    void log(quint64 taskId, const QString& message);
    void result(const DetectionResult& value);
    void cleared(quint64 taskId);

private:
    const Source m_source;
};

class DriverBackend final : public IBackend
{
    Q_OBJECT
public:
    explicit DriverBackend(QObject* parent = nullptr) : IBackend(Source::Real, parent) {}
    explicit DriverBackend(const QString& bundleRoot) : IBackend(Source::Real), m_bundleRoot(bundleRoot) {}
#ifdef GPU_TESTING
    struct QueryFixture
    {
        QString program;
        QStringList extraArguments;
    };
    DriverBackend(const QueryFixture& cpu, const QueryFixture& deb, int timeoutMs = 5000,
                  int graceMs = 500, const QString& osPath = QStringLiteral("/etc/os-release"));
    void setQueryFixture(const QueryFixture& cpu, const QueryFixture& deb);
    void setHelperFixture(const QString& scenario, int timeoutMs = 3000) { Q_ASSERT(!m_active); m_helperScenario = scenario; m_helperTimeout = timeoutMs; }
#endif
    bool busy() const override { return m_active; }
    QStringList installationCommand(const DetectionResult& result) const override;
    void check(quint64 taskId) override;
    void cancel() override;

private:
    void startQuery();
    void startHelper();
    void finishHelper(int exitCode, QProcess::ExitStatus status);
    bool validateHelper(int exitCode);
    void recoverHelper(bool allowDirectoryCleanup);
    void drain();
    void stopQuery(const QString& reason);
    void finishQuery(int exitCode, QProcess::ExitStatus status);
    void finish();
    QString toolName() const;

    QString m_bundleRoot;
    DetectionResult m_result;
    QProcess* m_process = nullptr;
    QByteArray m_output;
    qint64 m_stderrBytes = 0;
    QByteArray m_helperStatus;
    QString m_taskDirectory;
    qint64 m_helperPid = 0;
    int m_recoveryPolls = 0;
    QString m_error;
    int m_query = 0;
    bool m_active = false;
    bool m_cancelled = false;
    bool m_finishing = false;
    bool m_stderr = false;
#ifdef GPU_TESTING
    QString m_helperScenario;
    int m_helperTimeout = 3000;
    QVector<QueryFixture> m_fixtures;
    QString m_osPath = QStringLiteral("/etc/os-release");
#endif
    int m_timeoutMs = 5000;
    int m_graceMs = 500;
};

#ifdef GPU_DEVELOPMENT
class FakeBackend final : public IBackend
{
    Q_OBJECT
public:
    enum class Scenario { Ready, Blocked, Mixed };
    explicit FakeBackend(Scenario scenario);
#ifdef GPU_TESTING
    explicit FakeBackend(const DetectionResult& fixture, int delayMs = 150);
#endif
    bool busy() const override { return m_taskId != 0; }
    void check(quint64 taskId) override;
    void cancel() override;

private:
    void finish();
    const DetectionResult m_fixture;
    QTimer m_timer;
    quint64 m_taskId = 0;
    bool m_finishing = false;
};
#endif
