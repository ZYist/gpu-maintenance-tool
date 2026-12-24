#include "backend/driver/DriverBackend.h"

#include <QProcessEnvironment>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonArray>
#include <QSet>
#include <QUuid>
#include <QFile>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>
#include <QStandardPaths>

#ifdef GPU_TESTING
DriverBackend::DriverBackend(const QueryFixture& cpu, const QueryFixture& deb, int timeoutMs,
                             int graceMs, const QString& osPath)
    : IBackend(Source::Real), m_osPath(osPath), m_timeoutMs(timeoutMs), m_graceMs(graceMs)
{
    const QString isolated = qEnvironmentVariable("GPU_PHASE2_REAL_ASSETS");
    if (!isolated.isEmpty()) m_bundleRoot = isolated + "/no-package";
    setQueryFixture(cpu, deb);
}

void DriverBackend::setQueryFixture(const QueryFixture& cpu, const QueryFixture& deb)
{
    Q_ASSERT(!m_active);
    Q_ASSERT(QFileInfo(cpu.program).isAbsolute() && QFileInfo(deb.program).isAbsolute());
    m_fixtures = {cpu, deb};
}
#endif

bool isReadablePlan(const QByteArray& raw)
{
    if (raw.isEmpty() || raw.size() > 131072) return false;
    const auto text = QString::fromUtf8(raw);
    if (text.trimmed().isEmpty() || text.toUtf8() != raw) return false;
    for (const auto ch : text)
        if ((ch.category() == QChar::Other_Control || ch.category() == QChar::Other_Format
            || ch.category() == QChar::Separator_Line || ch.category() == QChar::Separator_Paragraph)
            && ch != '\n' && ch != '\t') return false;
    // 完整计划不能靠截断或脱敏后继续确认；疑似含认证信息时拒绝展示和确认。
    static const QRegularExpression sensitive(QStringLiteral("password|passwd|token|private[\\s_-]*key|密码|私钥|口令|-----BEGIN|://[^\\s/]*@"),
                                               QRegularExpression::CaseInsensitiveOption);
    return !sensitive.match(text).hasMatch();
}

namespace
{
bool trustedDeploymentMatches()
{
    const QString root = QStringLiteral("/usr/local/share/gpu-maintenance");
    const QString zip = root + QStringLiteral("/kylin/JM9_1.7.4-driver-kos-desktop-release-x86_64.zip");
    for (const auto& path : QStringList{"/usr", "/usr/local", "/usr/local/share", root, root + "/kylin"})
    {
        struct stat info{};
        if (::lstat(path.toUtf8().constData(), &info) != 0 || !S_ISDIR(info.st_mode)
            || info.st_uid != 0 || info.st_gid != 0 || (info.st_mode & 07777) != 0755)
            return false;
    }
    const auto digest = [](const QString& path, qint64 limit, bool deployed, mode_t mode = 0644) -> QByteArray {
        QFile file(path);
        struct stat info{}, linked{};
        const auto name = path.toUtf8();
        if (deployed)
        {
            const int fd = ::open(name.constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) return {};
            if (::fstat(fd, &info) != 0 || ::lstat(name.constData(), &linked) != 0
                || !S_ISREG(info.st_mode) || !S_ISREG(linked.st_mode)
                || info.st_uid != 0 || info.st_gid != 0 || info.st_nlink != 1
                || (info.st_mode & 07777) != mode || info.st_dev != linked.st_dev || info.st_ino != linked.st_ino
                || info.st_size <= 0 || info.st_size > limit
                || !file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle))
            {
                ::close(fd);
                return {};
            }
        }
        else if (!file.open(QIODevice::ReadOnly) || file.size() <= 0 || file.size() > limit)
            return {};
        const auto bytes = file.read(limit + 1);
        if (bytes.isEmpty() || bytes.size() > limit || !file.atEnd() || file.error() != QFileDevice::NoError) return {};
        if (deployed)
        {
            struct stat after{}, now{};
            const auto same = [&info](const struct stat& value) {
                return info.st_dev == value.st_dev && info.st_ino == value.st_ino && info.st_size == value.st_size
                    && info.st_mode == value.st_mode && info.st_uid == value.st_uid && info.st_gid == value.st_gid
                    && info.st_nlink == value.st_nlink && info.st_mtim.tv_sec == value.st_mtim.tv_sec
                    && info.st_mtim.tv_nsec == value.st_mtim.tv_nsec && info.st_ctim.tv_sec == value.st_ctim.tv_sec
                    && info.st_ctim.tv_nsec == value.st_ctim.tv_nsec;
            };
            if (bytes.size() != info.st_size || ::fstat(file.handle(), &after) != 0
                || ::lstat(name.constData(), &now) != 0 || !same(after) || !same(now)) return {};
        }
        return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
    };
    const auto helper = digest(":/driver/preflight.py", 120 * 1024, false);
    return !helper.isEmpty() && digest(root + "/preflight.py", 120 * 1024, true) == helper
        && digest(root + "/install.sh", 64 * 1024, true, 0755) == GPU_INSTALL_SCRIPT_SHA256
        && digest(zip, 7188231, true) == "69d085b732342f55f0d70007009d605e96cf7bc6f7e6132479583c359b440a13";
}
} // namespace

QStringList DriverBackend::installationCommand(const DetectionResult& result) const
{
#ifdef GPU_TESTING
    // 测试二进制永不发起真实授权或安装。
    Q_UNUSED(result);
    return {};
#else
    const auto& plan = result.preflight;
    const auto risks = plan.value("risks").toObject();
    if (geteuid() == 0 || result.source != Source::Real || !result.firstTarget || !result.errors.isEmpty()
        || result.taskId != m_result.taskId || plan != m_result.preflight || result.packages.size() != 3
        || plan.value("deb") != QJsonValue("checked") || plan.value("previewRc") != QJsonValue(0)
        || risks.value("locks") != QJsonValue("observedFree") || risks.value("space") != QJsonValue("targetEstimateOnly")
        || !trustedDeploymentMatches() || !QFileInfo("/usr/bin/pkexec").isExecutable()) return {};
    // 独立验收及恢复条件未满足时不开放真实入口；特权脚本再次检查同一批准记录。
    const QString approval = QStringLiteral("/usr/local/share/gpu-maintenance/install-approved.sha256");
    const QString pending = QStringLiteral("/usr/local/share/gpu-maintenance/install-pending");
    struct stat info{};
    if (::lstat(pending.toUtf8().constData(), &info) == 0 || errno != ENOENT) return {};
    if (::lstat(approval.toUtf8().constData(), &info) != 0 || !S_ISREG(info.st_mode)
        || info.st_uid != 0 || info.st_gid != 0 || info.st_nlink != 1 || (info.st_mode & 07777) != 0644
        || info.st_size <= 0 || info.st_size > 1024) return {};
    QFile file(approval);
    if (!file.open(QIODevice::ReadOnly)) return {};
    QFile helper(":/driver/preflight.py");
    if (!helper.open(QIODevice::ReadOnly)) return {};
    const auto expected = QByteArray(GPU_INSTALL_SCRIPT_SHA256) + "  install.sh\n"
        + QCryptographicHash::hash(helper.readAll(), QCryptographicHash::Sha256).toHex() + "  preflight.py\n"
        + "69d085b732342f55f0d70007009d605e96cf7bc6f7e6132479583c359b440a13  kylin/JM9_1.7.4-driver-kos-desktop-release-x86_64.zip\n";
    if (file.read(1025) != expected) return {};
    return {QStringLiteral("/usr/bin/pkexec"), QStringLiteral("--disable-internal-agent"),
            QStringLiteral("/usr/local/share/gpu-maintenance/install.sh"), QStringLiteral("--gui")};
#endif
}

void DriverBackend::check(quint64 taskId)
{
    if (m_active)
        return;
    m_active = true;
    m_cancelled = false;
    m_result = DetectionResult{};
    m_result.taskId = taskId;
    m_query = 0;
#ifdef GPU_TESTING
    setProperty("helperStarted", false);
#endif
    QTimer::singleShot(0, this, [this, taskId] {
        if (!m_active || m_result.taskId != taskId)
            return;
#ifdef GPU_TESTING
        m_result.os = SystemInfo::readOsRelease(m_osPath);
#else
        m_result.os = SystemInfo::readOsRelease();
#endif
        m_result.errors = m_result.os.errors;
        emit log(taskId, m_result.os.errors.isEmpty() ? QStringLiteral("os-release 识别完成：") + m_result.os.family
                                                     : m_result.os.errors.join(QStringLiteral("；")));
        if (m_active && m_result.taskId == taskId)
            startQuery();
    });
}

QString DriverBackend::toolName() const
{
    return m_query == 0 ? QStringLiteral("uname") : QStringLiteral("dpkg");
}

void DriverBackend::startQuery()
{
    if (!m_active)
        return;
    if (m_cancelled)
    {
        finish();
        return;
    }
    if (m_query == 2)
    {
        m_result.paired = SystemInfo::architectureMatches(m_result.cpu, m_result.deb);
        m_result.firstTarget = m_result.errors.isEmpty() && SystemInfo::firstTarget(m_result.os, m_result.cpu, m_result.deb);
        if (m_result.firstTarget)
            startHelper();
        else
            finish();
        return;
    }
    const QString tool = toolName();
    QString program = QStandardPaths::findExecutable(tool, {"/usr/bin", "/bin"});
    QStringList arguments{m_query == 0 ? QStringLiteral("-m") : QStringLiteral("--print-architecture")};
    bool found = program == "/usr/bin/" + tool || program == "/bin/" + tool;
#ifdef GPU_TESTING
    if (!m_fixtures.isEmpty())
    {
        const auto& fixture = m_fixtures.at(m_query);
        program = fixture.program;
        arguments << fixture.extraArguments;
        found = QFileInfo(program).isAbsolute() && QFileInfo::exists(program);
    }
#endif
    m_error.clear();
    m_output.clear();
    m_stderr = false;
    m_stderrBytes = 0;
    if (!found)
    {
        m_error = QStringLiteral("缺少固定系统工具");
        finishQuery(-1, QProcess::NormalExit);
        return;
    }
    auto* process = new QProcess(this);
    m_process = process;
    process->setProgram(program);
    process->setArguments(arguments);
    process->setWorkingDirectory("/");
    QProcessEnvironment env;
    env.insert("LC_ALL", "C");
    env.insert("PATH", "/usr/bin:/bin");
    process->setProcessEnvironment(env);
    process->setProcessChannelMode(QProcess::SeparateChannels);
    const auto read = [this, process] {
        if (m_process == process)
            drain();
    };
    connect(process, &QProcess::readyReadStandardOutput, this, read);
    connect(process, &QProcess::readyReadStandardError, this, read);
    connect(process, &QProcess::started, this, [this, process] {
        if (m_process == process && !m_error.isEmpty())
            process->terminate();
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (process != m_process)
            return;
        if (error == QProcess::FailedToStart)
        {
            if (m_error.isEmpty())
                m_error = QStringLiteral("启动失败");
            finishQuery(-1, QProcess::NormalExit);
        }
        else if (error != QProcess::Crashed)
            stopQuery(QStringLiteral("进程读写错误"));
    });
    connect(process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, process](int code, QProcess::ExitStatus status) {
                if (m_process == process)
                    finishQuery(code, status);
            });
    auto* timer = new QTimer(process);
    timer->setSingleShot(true);
    connect(timer, &QTimer::timeout, this, [this, process] {
        if (m_process == process)
            stopQuery(QStringLiteral("超时"));
    });
    timer->start(m_timeoutMs);
    process->start();
}

void DriverBackend::drain()
{
    if (!m_process)
        return;
    // Drain both channels in bounded chunks; only retain up to 4096 stdout bytes.
    char bytes[4096];
    const int limit = m_query == 2 ? 256 * 1024 : SystemInfo::OutputLimit;
    m_process->setReadChannel(QProcess::StandardOutput);
    qint64 count;
    while ((count = m_process->read(bytes, sizeof bytes)) > 0)
    {
        if (count > limit - m_output.size())
            stopQuery(m_query == 2 ? QStringLiteral("helper stdout 超限") : QStringLiteral("stdout 超过 4 KiB"));
        else if (m_error.isEmpty())
            m_output.append(bytes, static_cast<int>(count));
    }
    // Discard arbitrary stderr bytes; only the presence bit reaches the safe diagnostic.
    m_process->setReadChannel(QProcess::StandardError);
    while ((count = m_process->read(bytes, sizeof bytes)) > 0)
    {
        m_stderr = true;
        if (m_query == 2)
        {
            m_stderrBytes += count;
            if (m_stderrBytes > 64 * 1024)
                stopQuery(QStringLiteral("helper stderr 超限"));
            else
                m_helperStatus.append(bytes, int(count));
        }
    }
    m_process->setReadChannel(QProcess::StandardOutput);
}

void DriverBackend::stopQuery(const QString& reason)
{
    if (!m_process || !m_error.isEmpty())
        return;
    m_error = reason;
    auto* process = m_process;
    if (process->state() == QProcess::NotRunning)
        return;
    process->terminate();
    // The helper's trusted supervisor handles TERM, reaps descendants and
    // removes its owned task dir before exiting. Do not kill it mid-reap.
    if (m_query == 2)
    {
        QTimer::singleShot(2200, process, [this, process] {
            if (m_process == process && process->state() != QProcess::NotRunning)
                process->kill();  // fallback recovery after QProcess reaps the leader
        });
        return;
    }
    QTimer::singleShot(m_graceMs, process, [process] {
        if (process->state() != QProcess::NotRunning)
            process->kill();
    });
}

void DriverBackend::finishQuery(int exitCode, QProcess::ExitStatus status)
{
    if (m_process)
    {
        drain();
        m_process->disconnect(this);
        m_process->deleteLater();
        m_process = nullptr;
    }
    if (m_cancelled)
    {
        finish();
        return;
    }
    const QString tool = toolName();
    if (m_error.isEmpty() && status != QProcess::NormalExit)
        m_error = QStringLiteral("进程崩溃");
    if (m_error.isEmpty() && exitCode != 0)
        m_error = QStringLiteral("退出失败");
    const QString value = SystemInfo::architectureToken(m_output);
    if (m_error.isEmpty() && value.isEmpty())
        m_error = m_output.isEmpty() ? QStringLiteral("空 stdout") : QStringLiteral("畸形 stdout");
    if (m_error.isEmpty())
    {
        if (m_query == 0)
        {
            m_result.cpuRaw = value;
            m_result.cpu = SystemInfo::normalizeCpu(value);
        }
        else
            m_result.deb = value;
    }
    else
        m_result.errors << tool + QStringLiteral("：") + m_error;
    // 仅记录固定类别与已识别架构，不采集任意外部诊断或未知原始值。
    QString detail = m_error;
    if (detail.isEmpty())
    {
        const QString known = m_query == 0 ? m_result.cpu :
            (QStringList{"amd64", "arm64", "loongarch64"}.contains(value) ? value : QString());
        detail = known.isEmpty() ? QStringLiteral("未知架构") : known;
    }
    const auto id = m_result.taskId;
    emit log(id, tool + QStringLiteral(" rc=%1：").arg(exitCode) + detail
                 + (m_stderr ? QStringLiteral("；stderr 已抑制") : QString()));
    if (m_active && m_result.taskId == id)
    {
        ++m_query;
        startQuery();
    }
}

namespace
{
class HelperProcess final : public QProcess
{
public:
    explicit HelperProcess(QObject* parent) : QProcess(parent), owner(getpid()) {}
protected:
    void setupChildProcess() override
    {
        if (setsid() < 0 || prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != owner)
            _exit(19);
    }
private:
    const pid_t owner;
};

// Qt's parser accepts duplicate keys. Inspect every key token (including
// escaped spellings) before parsing the validated single JSON object.
bool uniqueKeys(const QByteArray& data)
{
    QVector<QSet<QString>> scopes;
    for (int i = 0; i < data.size(); ++i)
    {
        const char c = data[i];
        if (c == '{')
        {
            if (scopes.size() >= 16) return false;
            scopes.append(QSet<QString>{});
        }
        else if (c == '}')
        {
            if (scopes.isEmpty()) return false;
            scopes.removeLast();
        }
        else if (c == '"')
        {
            const int start = i++;
            while (i < data.size() && data[i] != '"')
            {
                if (data[i] == '\\') ++i;
                ++i;
            }
            if (i >= data.size()) return false;
            int end = i + 1;
            while (end < data.size() && (data[end] == ' ' || data[end] == '\t')) ++end;
            if (end < data.size() && data[end] == ':')
            {
                const auto keyDoc = QJsonDocument::fromJson("[" + data.mid(start, i-start+1) + "]");
                if (!keyDoc.isArray() || scopes.isEmpty()) return false;
                const QString key = keyDoc.array().first().toString();
                if (scopes.last().contains(key)) return false;
                scopes.last().insert(key);
            }
        }
    }
    return scopes.isEmpty();
}

bool keys(const QJsonObject& value, const QStringList& expected)
{
    if (value.size() != expected.size()) return false;
    for (const auto& key : expected)
        if (!value.contains(key)) return false;
    return true;
}
} // namespace

void DriverBackend::startHelper()
{
    if (m_bundleRoot.isEmpty())
        m_bundleRoot = QCoreApplication::applicationDirPath();
    const QString name = "gpu-preflight-" + QUuid::createUuid().toString(QUuid::Id128);
    m_taskDirectory = QString("/run/user/%1/%2").arg(getuid()).arg(name);
    m_error.clear(); m_output.clear(); m_stderr = false; m_stderrBytes = 0;
    m_helperStatus.clear(); m_helperPid = 0; m_recoveryPolls = 0;
    Q_INIT_RESOURCE(preflight);
    QFile helper(":/driver/preflight.py");
    QByteArray code;
    int timeout = 120000;
    QString scenario;
    if (helper.open(QIODevice::ReadOnly)) code = helper.read(120 * 1024 + 1);
    QFile installer(":/driver/install.sh");
    if (!code.isEmpty() && installer.open(QIODevice::ReadOnly))
    {
        const auto script = installer.read(64 * 1024 + 1);
        if (script.size() <= 64 * 1024 && QCryptographicHash::hash(script, QCryptographicHash::Sha256).toHex() == GPU_INSTALL_SCRIPT_SHA256)
            code += "\nINSTALLER_SOURCE = base64.b64decode('" + script.toBase64() + "').decode('utf-8')\n";
        else code.clear();
    }
    else code.clear();
#ifdef GPU_TESTING
    scenario = m_helperScenario;
    if (!scenario.isEmpty())
    {
        QFile fixture(QStringLiteral(PREFLIGHT_STUB));
        if (!fixture.open(QIODevice::ReadOnly)) code.clear();
        else code += "\n" + fixture.read(120 * 1024 + 1);
        timeout = m_helperTimeout;
    }
    setProperty("helperStarted", true);
#endif
    if (code.isEmpty() || code.contains('\0') || code.size() + 32 > 120 * 1024 || !QFileInfo(m_bundleRoot).isAbsolute())
    {
        m_result.reason = QStringLiteral("预检入口无效，阻止安装");
        finish(); return;
    }
    code += "\nraise SystemExit(main())\n";
    // If the supervisor crashes, adopt only its session's orphan descendants.
    // The recovery path never waits on unrelated QProcess children.
    if (::prctl(PR_SET_CHILD_SUBREAPER, 1) != 0)
    {
        m_result.reason = QStringLiteral("无法建立预检回收守卫"); finish(); return;
    }
    auto* process = new HelperProcess(this);
    m_process = process;
    process->setProgram("/usr/bin/python3");
#ifdef GPU_TESTING
    if (scenario == "start-error") process->setProgram("/nonexistent/gpu-preflight-test");
#endif
    QStringList args{"-I", "-B", "-c", QString::fromUtf8(code), m_bundleRoot, name, QString::number(m_result.taskId),
                     m_result.os.family, m_result.os.version, m_result.cpu, m_result.deb, QString::number(timeout), QString::number(getpid())};
    if (!scenario.isEmpty()) args << scenario;
    process->setArguments(args);
    process->setWorkingDirectory("/");
    QProcessEnvironment env;
    env.insert("PATH", "/usr/bin:/bin"); env.insert("LC_ALL", "C"); env.insert("HOME", m_taskDirectory);
    process->setProcessEnvironment(env);
    process->setProcessChannelMode(QProcess::SeparateChannels);
    const auto read = [this, process] { if (m_process == process) drain(); };
    connect(process, &QProcess::readyReadStandardOutput, this, read);
    connect(process, &QProcess::readyReadStandardError, this, read);
    connect(process, &QProcess::started, this, [this, process] {
        if (m_process != process) return;
        m_helperPid = process->processId();
        if (getsid(process->processId()) != process->processId() || getpgid(process->processId()) != process->processId())
            stopQuery(QStringLiteral("helper 会话验证失败"));
        if (m_cancelled || !m_error.isEmpty()) process->terminate();
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (m_process != process) return;
        if (error == QProcess::FailedToStart) finishHelper(19, QProcess::CrashExit);
        else if (error != QProcess::Crashed) stopQuery(QStringLiteral("helper 读写失败"));
    });
    connect(process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, process](int rc, QProcess::ExitStatus status) { if (m_process == process) finishHelper(rc, status); });
    QTimer::singleShot(timeout + 2500, process, [this, process] {
        if (m_process != process) return;
        stopQuery(QStringLiteral("helper 超时"));

    });
    process->start();
    process->closeWriteChannel();
}

bool DriverBackend::validateHelper(int rc)
{
    if (m_output.isEmpty() || !m_output.endsWith('\n') || m_output.count('\n') != 1 || m_output.contains('\r')
        || m_output.front() != '{' || m_output.at(m_output.size()-2) != '}'
        || QString::fromUtf8(m_output).toUtf8() != m_output || !uniqueKeys(m_output)) return false;
    QJsonParseError error;
    const auto doc = QJsonDocument::fromJson(m_output, &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject()) return false;
    const auto value = doc.object();
    if (!keys(value, {"protocol","taskId","system","status","code","resource","match","zip","deb","rows","risks","identity","trust","planValid","reinstallAll","preview","previewRc"})) return false;
    const QMap<QString,int> codes{{"notChecked",12},{"platform",10},{"resource",11},{"space",12},{"cancelled",15},
                                  {"zip",11},{"deb",11},{"changed",18},{"unknown",19},{"protocol",20},{"busy",13}};
    const QString code = value["code"].toString();
    if (!codes.contains(code) || codes.value(code) != rc || value["protocol"] != QJsonValue(1)
        || value["taskId"] != QJsonValue(QString::number(m_result.taskId)) || value["status"] != QJsonValue("blocked")
        || value["system"] != QJsonValue(QJsonArray{m_result.os.family,m_result.os.version,m_result.cpu,m_result.deb})
        || value["planValid"] != QJsonValue(false) || !value["rows"].isArray()
        || !value["reinstallAll"].isBool() || !value["identity"].isNull()) return false;
    const bool complete = code == "notChecked";
    const bool matched = complete || ((code == "deb" || code == "zip") && value["resource"].isObject());
    if (value["zip"] != QJsonValue(complete || (code == "deb" && matched) ? "checked" : (code == "zip" ? "rejected" : "notChecked"))
        || value["deb"] != QJsonValue(complete ? "checked" : (code == "deb" ? "rejected" : "notChecked"))) return false;
    const auto rows = value["rows"].toArray();
    if (complete ? rows.size() != 3 : rows.size() > (matched ? 3 : 0)) return false;
    const auto risks = value["risks"].toObject();
    const QSet<QString> lockObservations{"observedFree", "busy", "unknown"};
    const QSet<QString> spaceObservations{"targetEstimateOnly", "insufficient", "unknown", "noTargetChanges"};
    const QSet<QString> dependencyObservations{"simulated", "noChanges", "blocked"};
    const int previewRc = value["previewRc"].toInt(-2);
    const auto preview = value["preview"].toString();
    if (!value["previewRc"].isDouble() || value["previewRc"].toDouble() != previewRc || !value["preview"].isString()
        || (complete ? (previewRc != 0 && previewRc != 1 && previewRc != 21) : (previewRc != -1 && previewRc != 1))
        || (previewRc == 0 ? !isReadablePlan(preview.toUtf8()) : !preview.isEmpty())) return false;
    if (!keys(risks, {"network","space","locks","dependencies"}) || risks["network"] != QJsonValue("notChecked")
        || (complete ? !dependencyObservations.contains(risks["dependencies"].toString()) || risks["dependencies"] != QJsonValue(previewRc == 0 ? "simulated" : previewRc == 21 ? "noChanges" : "blocked") : risks["dependencies"] != QJsonValue("notChecked"))
        || (complete ? !lockObservations.contains(risks["locks"].toString()) : risks["locks"] != QJsonValue("notChecked"))
        || (complete ? !spaceObservations.contains(risks["space"].toString()) : risks["space"] != QJsonValue(matched ? "snapshotChecked" : "notChecked"))
        || value["trust"] != QJsonValue(matched ? "unverified" : "notChecked")
        || value["match"] != QJsonValue(matched ? "matched" : "notChecked")) return false;
    if (matched)
    {
        const auto resource = value["resource"].toObject();
        if (!keys(resource, {"path","size","sha256","fileIdentity"})
            || resource["path"] != QJsonValue(m_bundleRoot + "/kylin/JM9_1.7.4-driver-kos-desktop-release-x86_64.zip")
            || resource["size"] != QJsonValue(7188231)
            || resource["sha256"] != QJsonValue("69d085b732342f55f0d70007009d605e96cf7bc6f7e6132479583c359b440a13")) return false;
        const auto identity = resource["fileIdentity"].toArray();
        if (identity.size() != 5 || identity.at(2).toString() != QString::number(resource["size"].toInt())) return false;
        for (const auto& field : identity)
            if (!QRegularExpression("\\A[0-9]{1,20}\\z").match(field.toString()).hasMatch()) return false;
    }
    else if (!value["resource"].isNull()) return false;
    QVector<PackageRow> packages;
    QSet<QString> expected{"mwv207-dev", "mwv207-dkms", "mwv207-vaapi"};
    const QRegularExpression version("\\A[0-9][A-Za-z0-9.+:~\\-]{0,127}\\z");
    const QSet<QString> actions{"install", "upgrade", "repair", "reinstall", "unchanged", "downgrade", "conflict", "unknown"};
    const QSet<QString> states{"absent", "residual", "installed", "partial", "unknown"};
    const bool reinstallAll = value["reinstallAll"].toBool();
    bool requiresReinstall = false, changes = false;
    qint64 groupSize = 0, groupData = 0;
    for (const auto& item : rows)
    {
        const auto row = item.toObject();
        if (!keys(row, {"name","target","architecture","size","sha256","installedSize","dataSize","current","state","held","action","requiresReinstall"})) return false;
        const auto name = row["name"].toString(), target = row["target"].toString(), arch = row["architecture"].toString();
        const auto current = row["current"].toString(), state = row["state"].toString(), action = row["action"].toString();
        if (!expected.remove(name) || !version.match(target).hasMatch() || arch != (name == "mwv207-dkms" ? "all" : "amd64")
            || !row["current"].isString() || !states.contains(state) || !actions.contains(action) || !row["held"].isBool()
            || ((state == "absent" || state == "unknown") ? !current.isEmpty() : !version.match(current).hasMatch())
            || !row["requiresReinstall"].isBool()
            || (state == "unknown" && (action != "unknown" || row["held"].toBool()))
            || !QRegularExpression("\\A[0-9a-f]{64}\\z").match(row["sha256"].toString()).hasMatch()) return false;
        const auto bounded = [&row](const char* key, int min, int max) {
            const auto field = row[key];
            return field.isDouble() && field.toDouble() == field.toInt() && field.toInt() >= min && field.toInt() <= max;
        };
        if (!bounded("size", 1, 32*1024*1024) || !bounded("installedSize", 0, 999999999)
            || !bounded("dataSize", 1024, 128*1024*1024)) return false;
        const bool held = row["held"].toBool(), needs = row["requiresReinstall"].toBool();
        if ((needs && state != "partial") || (held && state != "installed")
            || (held && action != "unchanged" && action != "conflict" && action != "unknown")
            || (!held && action == "conflict")
            || ((state == "absent" || state == "residual") && action != "install")
            || (state == "installed" && (action == "repair" || action == "install"))
            || (state == "partial" && action != "repair" && action != "downgrade" && action != "unknown")
            || (action == "reinstall" && !reinstallAll) || (previewRc == 0 && reinstallAll && action == "unchanged")
            || (previewRc == 0 && (held || action == "unknown" || action == "conflict" || action == "downgrade"))
            || (previewRc == 21 && (held || action != "unchanged"))) return false;
        requiresReinstall |= needs;
        changes |= action != "unchanged";
        groupSize += row["size"].toInt();
        groupData += row["dataSize"].toInt();
        packages.append({name, current, target, arch, action, state == "absent"});
    }
    if (requiresReinstall != reinstallAll || groupSize > 32*1024*1024 || groupData > 256*1024*1024
        || (previewRc == 0 && !changes)) return false;
    m_result.packages = packages;
    if (complete) m_result.packageStatus = QStringLiteral("已核对发布包摘要及三个组件（来源未验证）");
    else if (matched) m_result.packageStatus = QStringLiteral("发布包摘要匹配，组件检查未完成");
    m_result.preflight = value;
    return true;
}

void DriverBackend::finishHelper(int rc, QProcess::ExitStatus status)
{
    drain();
    m_process->disconnect(this);
    m_process->deleteLater();
    m_process = nullptr;
    // The trusted supervisor owns cleanup. A lingering task directory means
    // ownership/reaping is unconfirmed; never publish its output as reliable.
    struct stat taskStat{};
    const bool absent = ::lstat(m_taskDirectory.toUtf8().constData(), &taskStat) < 0 && errno == ENOENT;
    const QByteArray id = QByteArray::number(m_result.taskId);
    const QByteArray active = "PREFLIGHT_ACTIVE " + id + " ";
    const QByteArray reaped = "PREFLIGHT_REAPED " + id + "\n";
    const auto lines = m_helperStatus.split('\n');
    const bool confirmed = m_helperStatus == reaped || (lines.size() == 3 && lines[0].startsWith(active) && lines[1]+'\n' == reaped);
    if (!absent || rc == 125 || (m_helperStatus.startsWith(active) && !confirmed))
    {
        // Unexpected supervisor death: adopt and reap only descendants of
        // the verified session, then clean the exact directory it registered.
        m_finishing = true;
        recoverHelper(status == QProcess::CrashExit && !confirmed && rc != 125);
        return;
    }
    m_finishing = false;
    if (confirmed && !m_cancelled && m_error.isEmpty() && status == QProcess::NormalExit && validateHelper(rc))
    {
        const auto code = m_result.preflight["code"].toString();
        m_result.reason = code == "notChecked" ? QStringLiteral("原安装脚本预检完成；尚未执行安装")
            : code == "resource" ? QStringLiteral("驱动包缺失、不唯一或不可读；期望文件：kylin/JM9_1.7.4-driver-kos-desktop-release-x86_64.zip。请核对发布目录后重新检测。")
            : code == "zip" ? QStringLiteral("驱动 ZIP 内容校验或格式检查失败，请核对原发布包后重新检测。")
            : code == "deb" ? QStringLiteral("DEB 组件身份、架构或格式检查失败，请核对原发布包后重新检测。")
            : code == "space" ? QStringLiteral("预检临时空间不足或无法核实，请检查可用空间后重新检测。")
            : code == "changed" ? QStringLiteral("预检期间资源或系统状态发生变化，请重新检测。")
            : QStringLiteral("驱动资源预检未完成，请检查日志后重新检测。");
        if (m_result.preflight["deb"] == QJsonValue("checked"))
        {
            m_result.reason += trustedDeploymentMatches() ? QStringLiteral("；部署文件权限及摘要核对通过")
                : QStringLiteral("；可信部署缺失或与当前构建不一致");
            struct stat pending{};
            m_result.recoveryRequired = ::lstat("/usr/local/share/gpu-maintenance/install-pending", &pending) == 0 || errno != ENOENT;
            if (m_result.recoveryRequired)
                m_result.reason += QStringLiteral("；上次安装尚未确认完成，须管理员检查日志、软件包状态及依赖并确认恢复，之后重新启动工具并检测");
            const auto risks = m_result.preflight["risks"].toObject();
            const auto deps = risks["dependencies"].toString();
            m_result.reason += deps == "simulated" ? QStringLiteral("；原脚本 APT 模拟通过，依赖可能联网")
                : deps == "noChanges" ? QStringLiteral("；版本一致，无需安装") : QStringLiteral("；原脚本组件状态或 APT 预检阻断");
            const auto locks = risks["locks"].toString();
            const auto space = risks["space"].toString();
            if (deps == "blocked")
            {
                for (const auto& row : m_result.preflight["rows"].toArray())
                    if (row.toObject()["held"].toBool())
                    {
                        m_result.reason += QStringLiteral("；存在保留状态的组件");
                        break;
                    }
            }
            m_result.reason += locks == "observedFree" ? QStringLiteral("；观察时默认包管理锁未见占用（非独占）")
                : locks == "busy" ? QStringLiteral("；包管理锁被占用") : QStringLiteral("；锁状态未知");
            m_result.reason += space == "targetEstimateOnly" ? QStringLiteral("；目标包空间初步估计满足，依赖及实际安装峰值未确认")
                : space == "insufficient" ? QStringLiteral("；目标包空间估计不足或文件系统不可写")
                : space == "noTargetChanges" ? QStringLiteral("；目标包无计划变更，依赖尚未核实") : QStringLiteral("；安装空间未知");
        }
    }
    else
        m_result.reason = QStringLiteral("预检进程或协议异常，阻止安装");
    finish();
}

void DriverBackend::recoverHelper(bool allowDirectoryCleanup)
{
    bool childrenRemain = false;
    bool known = m_helperPid > 1;
    QFile children(QString("/proc/self/task/%1/children").arg(getpid()));
    if (!children.open(QIODevice::ReadOnly)) known = false;
    else
    {
        const auto list = children.read(65537);
        if (list.size() > 65536) known = false;
        else for (const auto& token : list.simplified().split(' '))
        {
            if (token.isEmpty()) continue;
            bool parsed = false;
            const pid_t pid = token.toInt(&parsed);
            if (!parsed || pid <= 1) { known = false; continue; }
            // A direct adopted descendant in this task's session; pin the PID
            // before the second membership check. No negative-PID kill.
            if (pid == m_helperPid || ::getsid(pid) != m_helperPid || ::getpgid(pid) != m_helperPid) continue;
            childrenRemain = true;
            const int fd = int(::syscall(434, pid, 0));
            if (fd < 0) { if (errno != ESRCH) known = false; continue; }
            QFile again(children.fileName());
            if (!again.open(QIODevice::ReadOnly)) known = false;
            else if (again.read(65537).simplified().split(' ').contains(token)
                     && ::getsid(pid) == m_helperPid && ::getpgid(pid) == m_helperPid)
            {
                if (::syscall(424, fd, SIGKILL, nullptr, 0) < 0 && errno != ESRCH) known = false;
                int status;
                if (::waitpid(pid, &status, WNOHANG) < 0 && errno != ECHILD && errno != EINTR) known = false;
            }
            ::close(fd);
        }
    }
    // Reaping the exact owned session group is the completion oracle, not
    // a transient empty /proc children listing.
    if (known)
    {
        for (int i = 0; i < 256; ++i)
        {
            int status;
            const auto waited = ::waitpid(-pid_t(m_helperPid), &status, WNOHANG);
            if (waited > 0) { childrenRemain = true; continue; }
            if (waited == 0) childrenRemain = true;
            else if (errno == ECHILD) childrenRemain = false;
            else if (errno != EINTR) known = false;
            break;
        }
    }
    if (known && childrenRemain && ++m_recoveryPolls < 100)
    {
        QTimer::singleShot(20, this, [this, allowDirectoryCleanup] { recoverHelper(allowDirectoryCleanup); });
        return;
    }
    // ECHILD closes every snapshot descriptor. Only a registered, empty task
    // directory can be removed here; named DEBs left by a crashed supervisor
    // are not guessed or deleted during recovery.
    // A supervisor explicitly reporting unknown cleanup must not be overridden.
    if (known && !childrenRemain && allowDirectoryCleanup)
    {
        const auto fields = m_helperStatus.split('\n').value(0).split(' ');
        bool devOk = false, inoOk = false;
        const auto dev = fields.value(2).toULongLong(&devOk), ino = fields.value(3).toULongLong(&inoOk);
        const QByteArray parentPath = QString("/run/user/%1").arg(getuid()).toUtf8();
        const QByteArray name = QFileInfo(m_taskDirectory).fileName().toUtf8();
        const int parent = ::open(parentPath.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        bool removed = false;
        if (parent >= 0)
        {
            struct stat parentStat{}, parentAgain{};
            if (::fstat(parent, &parentStat) == 0 && parentStat.st_uid == getuid() && (parentStat.st_mode & 0777) == 0700)
            {
                const int task = ::openat(parent, name.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (task >= 0)
                {
                    struct stat st{}, linked{}, after{};
                    // Never authorize cleanup by a child name/uid pattern.
                    // rmdir is nonrecursive and will fail on any unknown entry.
                    removed = devOk && inoOk && fields.size() == 4 && fields.value(0) == "PREFLIGHT_ACTIVE"
                        && fields.value(1) == QByteArray::number(m_result.taskId)
                        && ::fstat(task, &st) == 0 && st.st_dev == dev && st.st_ino == ino
                        && st.st_dev == parentStat.st_dev && st.st_uid == getuid() && (st.st_mode & 0777) == 0700
                        && ::fstatat(parent, name.constData(), &linked, AT_SYMLINK_NOFOLLOW) == 0
                        && linked.st_dev == st.st_dev && linked.st_ino == st.st_ino
                        && ::fstat(parent, &parentAgain) == 0
                        && parentAgain.st_mtim.tv_sec == parentStat.st_mtim.tv_sec && parentAgain.st_mtim.tv_nsec == parentStat.st_mtim.tv_nsec
                        && parentAgain.st_ctim.tv_sec == parentStat.st_ctim.tv_sec && parentAgain.st_ctim.tv_nsec == parentStat.st_ctim.tv_nsec
                        && ::unlinkat(parent, name.constData(), AT_REMOVEDIR) == 0
                        && ::fstat(task, &after) == 0 && after.st_nlink == 0;
                    ::close(task);
                }
            }
            ::close(parent);
        }
        struct stat taskStat{};
        if (removed && ::lstat(m_taskDirectory.toUtf8().constData(), &taskStat) < 0 && errno == ENOENT)
        {
            m_result.reason = QStringLiteral("预检监督进程异常，已回收任务，阻止安装");
            m_finishing = false;
            finish();
            return;
        }
    }
    m_finishing = true;
    emit log(m_result.taskId, QStringLiteral("预检资源回收状态未知，禁止继续检测"));
}

void DriverBackend::cancel()
{
    if (!m_active || m_finishing || m_cancelled)
        return;
    m_cancelled = true;
    if (m_process)
        stopQuery(QStringLiteral("取消"));
    else
        finish();
}

void DriverBackend::finish()
{
    if (!m_active || m_finishing)
        return;
    m_finishing = true;
    const auto id = m_result.taskId;
    if (!m_cancelled)
    {
        m_result.paired = SystemInfo::architectureMatches(m_result.cpu, m_result.deb);
        if (!m_result.paired)
            m_result.errors << QStringLiteral("CPU 与 DEB 架构未知或不匹配");
        m_result.firstTarget = m_result.errors.isEmpty()
            && SystemInfo::firstTarget(m_result.os, m_result.cpu, m_result.deb);
        if (!m_result.errors.isEmpty())
        {
            m_result.reason = QStringLiteral("系统检测失败：") + m_result.errors.join(QStringLiteral("；"));
            m_result.advice = QStringLiteral("请核对系统信息后重新检测。");
        }
        else if (m_result.firstTarget && m_result.reason.isEmpty())
            m_result.reason = QStringLiteral("系统检测通过，待驱动包预检");
        else if (!m_result.firstTarget)
            m_result.reason = QStringLiteral("非当前首发目标，尚未验证。当前首发目标为银河麒麟 V10 x86_64。");
        emit log(id, m_result.reason);
        emit result(m_result);
    }
    emit cleared(id);
    m_active = false;
    m_finishing = false;
}

#ifdef GPU_DEVELOPMENT
namespace
{
DetectionResult fakeResult(FakeBackend::Scenario scenario)
{
    DetectionResult result;
    result.source = Source::Fake;
    result.os.name = QStringLiteral("模拟银河麒麟");
    result.os.version = "V10";
    result.os.family = "kylin";
    result.cpuRaw = result.cpu = "x86_64";
    result.deb = "amd64";
    result.paired = result.firstTarget = true;
    if (scenario == FakeBackend::Scenario::Blocked)
    {
        result.reason = QStringLiteral("模拟阻断：无有效计划");
        return result;
    }
    result.planValid = true;
    result.packages.append({"fake-dkms", "1.0", "1.1", "amd64", "upgrade"});
    if (scenario == FakeBackend::Scenario::Ready)
    {
        result.ready = true;
        result.reason = QStringLiteral("模拟计划有效，本阶段未开放安装");
    }
    else
    {
        result.packages.append({"fake-user", "1.1", "1.1", "amd64", "unchanged"});
        result.packages.append({"fake-tools", "1.2", "1.1", "amd64", "downgrade"});
        result.reason = QStringLiteral("模拟降级阻断");
    }
    return result;
}
} // namespace

FakeBackend::FakeBackend(Scenario scenario) : IBackend(Source::Fake), m_fixture(fakeResult(scenario))
{
    m_timer.setSingleShot(true);
    m_timer.setInterval(150);
    connect(&m_timer, &QTimer::timeout, this, &FakeBackend::finish);
}

#ifdef GPU_TESTING
FakeBackend::FakeBackend(const DetectionResult& fixture, int delayMs)
    : IBackend(Source::Fake), m_fixture(fixture)
{
    m_timer.setSingleShot(true);
    m_timer.setInterval(qMax(0, delayMs));
    connect(&m_timer, &QTimer::timeout, this, &FakeBackend::finish);
}
#endif

void FakeBackend::check(quint64 taskId)
{
    if (m_taskId)
        return;
    m_taskId = taskId;
    m_timer.start();
}

void FakeBackend::cancel()
{
    if (!m_taskId || m_finishing)
        return;
    m_timer.stop();
    const auto id = m_taskId;
    m_finishing = true;
    emit cleared(id);
    m_taskId = 0;
    m_finishing = false;
}

void FakeBackend::finish()
{
    const auto id = m_taskId;
    if (!id || m_finishing)
        return;
    m_finishing = true;
    auto value = m_fixture;
    value.taskId = id;
    value.source = Source::Fake;
    emit log(id, value.reason);
    emit result(value);
    emit cleared(id);
    m_taskId = 0;
    m_finishing = false;
}
#endif
