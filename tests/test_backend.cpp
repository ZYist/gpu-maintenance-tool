#include "ui/MainWindow.h"
#include <QElapsedTimer>
#include <QFileDialog>
#include <QPointer>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>
#include <cerrno>
#include <csignal>

namespace {
using State = DriverController::State;
using Fixture = DriverBackend::QueryFixture;
Fixture query(const QString& scenario, const QString& trace)
{
    return {QStringLiteral(QUERY_STUB), {scenario, trace}};
}
QByteArray read(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}
QString text(MainWindow& window, const char* id)
{
    return window.findChild<QLabel*>(id)->text();
}
QPushButton* button(MainWindow& window, const char* id)
{
    return window.findChild<QPushButton*>(id);
}
QString logs(MainWindow& window)
{
    return window.findChild<QPlainTextEdit*>("logView")->toPlainText();
}
class ControlledBackend : public IBackend
{
public:
    explicit ControlledBackend(Source source = Source::Fake) : IBackend(source) {}
    int starts = 0, cancels = 0;
    quint64 active = 0;
    bool busy() const override { return active != 0; }
    void check(quint64 id) override { ++starts; active = id; }
    void cancel() override
    {
        ++cancels;
        if (active)
        {
            const auto id = active;
            active = 0;
            emit cleared(id);
        }
    }
    void finish(const DetectionResult& value)
    {
        emit result(value);
        active = 0;
        emit cleared(value.taskId);
    }
};
}

class BackendTest : public QObject
{
    Q_OBJECT
private slots:
    void initTestCase()
    {
        qRegisterMetaType<DetectionResult>();
        qRegisterMetaType<State>("State");
        qRegisterMetaType<QProcess::ExitStatus>("QProcess::ExitStatus");
        QVERIFY(QFileInfo(QStringLiteral(QUERY_STUB)).isAbsolute());
        QVERIFY(QFileInfo(QStringLiteral(QUERY_STUB)).isExecutable());
    }

    void queryLifecycle()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        for (const auto* scenario : {"ok", "delayed", "stderr", "boundary"})
        {
            const auto trace = dir.filePath(scenario);
            auto* backend = new DriverBackend(query(scenario, trace), query("ok", trace));
            MainWindow window(backend);
            window.show();
            auto* ctrl = window.controller();
            QSignalSpy results(backend, &IBackend::result), clears(backend, &IBackend::cleared);
            QSignalSpy terminal(ctrl, &DriverController::resultChanged);
            ctrl->refresh();
            QCOMPARE(ctrl->state(), State::Checking);
            QTRY_COMPARE(ctrl->state(), State::Blocked);
            QCOMPARE(results.count(), 1);
            QCOMPARE(clears.count(), 1);
            QCOMPARE(terminal.count(), 1);
            QCOMPARE(ctrl->current().source, Source::Real);
            QCOMPARE(ctrl->current().deb, QString("amd64"));
            if (QByteArray(scenario) == "boundary")
            {
                QCOMPARE(ctrl->current().cpuRaw.size(), 4096);
                QVERIFY(ctrl->current().cpu.isEmpty());
                QVERIFY(!ctrl->current().reason.contains(QStringLiteral("stdout 超过")));
            }
            else
            {
                QCOMPARE(ctrl->current().cpuRaw, QString("x86_64"));
                QCOMPARE(ctrl->current().cpu, QString("x86_64"));
                QVERIFY(ctrl->current().firstTarget);
                QVERIFY(ctrl->current().errors.isEmpty());
            }
            if (QByteArray(scenario) == "stderr")
                QVERIFY(logs(window).contains(QStringLiteral("stderr 已抑制")));
            QVERIFY(!logs(window).contains("fixture-not-a-secret"));
            QVERIFY(!logs(window).contains(QString(100, 'e')));
            QVERIFY(!button(window, "installButton")->isEnabled());
            QVERIFY(button(window, "planDetailsButton")->isEnabled());
            QCOMPARE(read(trace), QByteArray("-m ") + scenario + "\n--print-architecture ok\n");
            QTRY_VERIFY(backend->findChildren<QProcess*>().isEmpty());
            qInfo() << "fixture" << scenario << "argv=" << read(trace).trimmed()
                    << "stdout token chars=" << ctrl->current().cpuRaw.size() << "terminal=" << terminal.count();
        }
    }

    void invalidOutputAndTimeout()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto noExec = dir.filePath("non-executable");
        QFile file(noExec);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QVERIFY(file.write("not an executable") > 0);
        file.close();
        const struct { const char* scenario; const char* reason; } cases[] = {
            {"empty", "空 stdout"}, {"multiline", "畸形 stdout"}, {"oversized", "stdout 超过 4 KiB"},
            {"nonzero", "退出失败"}, {"crash", "进程崩溃"}, {"hang", "超时"},
            {"missing", "缺少固定系统工具"}, {"start-error", "启动失败"}};
        for (const auto& entry : cases)
        {
            const auto trace = dir.filePath(entry.scenario);
            auto cpu = query(entry.scenario, trace);
            if (QByteArray(entry.scenario) == "missing") cpu.program = dir.filePath("absent");
            if (QByteArray(entry.scenario) == "start-error") cpu.program = noExec;
            const bool hang = QByteArray(entry.scenario) == "hang";
            auto* backend = new DriverBackend(cpu, query("ok", trace), hang ? 100 : 5000, 50);
            MainWindow window(backend);
            window.show();
            auto* ctrl = window.controller();
            QSignalSpy results(backend, &IBackend::result), clears(backend, &IBackend::cleared);
            QSignalSpy terminal(ctrl, &DriverController::resultChanged);
            QElapsedTimer elapsed;
            elapsed.start();
            ctrl->refresh();
            QTRY_COMPARE(ctrl->state(), State::Blocked);
            const auto reason = QString::fromUtf8(entry.reason);
            QVERIFY2(ctrl->current().reason.contains(reason), entry.scenario);
            QVERIFY(!ctrl->current().os.name.isEmpty());
            QVERIFY(ctrl->current().cpuRaw.isEmpty());
            QCOMPARE(ctrl->current().deb, QString("amd64"));
            QVERIFY(!ctrl->current().firstTarget);
            QVERIFY(text(window, "blockingReasonLabel").contains(reason));
            QVERIFY(text(window, "blockingReasonLabel").contains(QStringLiteral("请核对系统信息后重新检测")));
            QCOMPARE(text(window, "cpuArchLabel"), QStringLiteral("未知"));
            QCOMPARE(text(window, "debArchLabel"), QString("amd64"));
            QCOMPARE(text(window, "osNameLabel"), ctrl->current().os.name);
            QCOMPARE(text(window, "osVersionLabel"), ctrl->current().os.version);
            QCOMPARE(text(window, "taskStatusLabel"), QStringLiteral("无法安装"));
            QVERIFY(window.findChild<QLabel*>("taskStatusLabel")->isVisible());
            QVERIFY(window.findChild<QLabel*>("driverNavigationLabel")->isVisible());
            QVERIFY(!window.findChild<QLabel*>("installDisabledReasonLabel")->isVisible());
            QCOMPARE(text(window, "installDisabledReasonLabel"), QStringLiteral("当前无法安装，请查看检测结果"));
            QVERIFY(!button(window, "installButton")->isEnabled());
            QVERIFY(button(window, "planDetailsButton")->isEnabled());
            QVERIFY(button(window, "refreshButton")->isEnabled());
            QVERIFY(!logs(window).contains("fixture-not-a-secret"));
            if (QByteArray(entry.scenario) == "nonzero") QVERIFY(logs(window).contains("rc=7"));
            if (hang) QVERIFY(elapsed.elapsed() >= 100 && elapsed.elapsed() < 1500);
            QCOMPARE(results.count(), 1);
            QCOMPARE(clears.count(), 1);
            QCOMPARE(terminal.count(), 1);
            QTRY_VERIFY(backend->findChildren<QProcess*>().isEmpty());
            QByteArray expected = "--print-architecture ok\n";
            if (cpu.program == QStringLiteral(QUERY_STUB)) expected.prepend(QByteArray("-m ") + entry.scenario + "\n");
            QCOMPARE(read(trace), expected);
            qInfo() << "fixture" << entry.scenario << reason << "ms=" << elapsed.elapsed()
                    << "argv=" << read(trace).trimmed();
        }
        // Failure in the second query and failure reading os-release must keep other trusted fields.
        const auto trace = dir.filePath("partial");
        MainWindow partial(new DriverBackend(query("ok", trace), query("empty", trace), 5000, 50, dir.filePath("absent")));
        partial.show();
        partial.controller()->refresh();
        QTRY_COMPARE(partial.controller()->state(), State::Blocked);
        QVERIFY(partial.controller()->current().os.name.isEmpty());
        QCOMPARE(partial.controller()->current().cpu, QString("x86_64"));
        QVERIFY(partial.controller()->current().deb.isEmpty());
        for (const auto* id : {"osNameLabel", "osVersionLabel", "debArchLabel"})
        {
            QCOMPARE(partial.findChild<QLabel*>(id)->isVisible(), QByteArray(id) == "osNameLabel");
            QCOMPARE(text(partial, id), QStringLiteral("未知"));
        }
        QVERIFY(partial.findChild<QLabel*>("cpuArchLabel")->isVisible());
        QCOMPARE(text(partial, "cpuArchLabel"), QString("x86_64"));
        for (const auto* id : {"currentVersionLabel", "targetVersionLabel", "packageStatusLabel"})
            QCOMPARE(text(partial, id), QStringLiteral("待预检"));
        QVERIFY(text(partial, "blockingReasonLabel").contains("os-release"));
        QVERIFY(text(partial, "blockingReasonLabel").contains(QStringLiteral("dpkg：空 stdout")));
        QVERIFY(!button(partial, "installButton")->isEnabled());
    }

    void unsupportedSystemAndArchitecture_data()
    {
        QTest::addColumn<QString>("osId");
        QTest::addColumn<QString>("version");
        QTest::addColumn<QString>("cpuScenario");
        QTest::addColumn<QString>("debScenario");
        QTest::addColumn<QString>("cpu");
        QTest::addColumn<QString>("deb");
        QTest::addColumn<QString>("reason");
        QTest::newRow("fixture-uos") << QString("uos") << QString("20") << QString("ok") << QString("ok")
            << QString("x86_64") << QString("amd64") << QStringLiteral("非当前首发目标，尚未验证");
        QTest::newRow("fixture-kylin-arm") << QString("kylin") << QString("10") << QString("aarch64") << QString("arm64")
            << QString("aarch64") << QString("arm64") << QStringLiteral("非当前首发目标，尚未验证");
        QTest::newRow("fixture-unknown-os") << QString("other") << QString("10") << QString("ok") << QString("ok")
            << QString("x86_64") << QString("amd64") << QStringLiteral("系统识别未知或冲突");
        QTest::newRow("fixture-unsupported-version") << QString("kylin") << QString("11") << QString("ok") << QString("ok")
            << QString("x86_64") << QString("amd64") << QStringLiteral("系统版本不支持");
        QTest::newRow("fixture-mismatch") << QString("kylin") << QString("10") << QString("ok") << QString("arm64")
            << QString("x86_64") << QString("arm64") << QStringLiteral("CPU 与 DEB 架构未知或不匹配");
    }

    void unsupportedSystemAndArchitecture()
    {
        QFETCH(QString, osId);
        QFETCH(QString, version);
        QFETCH(QString, cpuScenario);
        QFETCH(QString, debScenario);
        QFETCH(QString, cpu);
        QFETCH(QString, deb);
        QFETCH(QString, reason);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QFile os(dir.filePath("os-release"));
        const QString name = "fixture-" + osId;
        const auto data = QString("ID=%1\nPRETTY_NAME=%2\nVERSION_ID=%3\n").arg(osId, name, version).toUtf8();
        QVERIFY(os.open(QIODevice::WriteOnly));
        QCOMPARE(os.write(data), qint64(data.size()));
        os.close();
        const auto trace = dir.filePath("trace");
        auto* backend = new DriverBackend(query(cpuScenario, trace), query(debScenario, trace), 5000, 50, os.fileName());
        MainWindow window(backend);
        window.show();
        auto* ctrl = window.controller();
        QSignalSpy results(ctrl, &DriverController::resultChanged);
        ctrl->refresh();
        QTRY_COMPARE(ctrl->state(), State::Blocked);
        QCOMPARE(results.count(), 1);
        QCOMPARE(ctrl->current().source, Source::Real); // 测试注入真实链路，不是现场数据。
        QVERIFY(!ctrl->current().firstTarget);
        QCOMPARE(text(window, "osNameLabel"), name);
        QCOMPARE(text(window, "osVersionLabel"), version);
        QCOMPARE(text(window, "cpuArchLabel"), cpu);
        QCOMPARE(text(window, "debArchLabel"), deb);
        QCOMPARE(text(window, "taskStatusLabel"), QStringLiteral("无法安装"));
        const auto actual = text(window, "blockingReasonLabel");
        QVERIFY2(actual.contains(reason), qPrintable(actual));
        QVERIFY(!actual.contains(QStringLiteral("系统检测通过")));
        if (!ctrl->current().errors.isEmpty())
            QVERIFY(actual.contains(QStringLiteral("请核对系统信息后重新检测")));
        QVERIFY(!button(window, "installButton")->isEnabled());
        QVERIFY(button(window, "planDetailsButton")->isEnabled());
        QVERIFY(button(window, "refreshButton")->isEnabled());
        QCOMPARE(read(trace), QString("-m %1\n--print-architecture %2\n").arg(cpuScenario, debScenario).toUtf8());
        qInfo() << "fixture classification" << name << version << cpu << deb << actual;
    }

    void checkingExportSnapshot()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        auto* backend = new ControlledBackend;
        MainWindow window(backend);
        window.show();
        window.controller()->refresh();
        QCOMPARE(window.controller()->state(), State::Checking);
        emit backend->log(1, QStringLiteral("模拟检测中日志"));
        auto* log = window.findChild<QPlainTextEdit*>("logView");
        QTRY_VERIFY(log->toPlainText().contains(QStringLiteral("模拟检测中日志")));
        auto* toggle = button(window, "logToggleButton");
        QVERIFY(!log->isVisible() && log->isReadOnly());
        toggle->click();
        QVERIFY(window.findChild<QPlainTextEdit*>("logSummaryView")->isVisible());
        button(window, "fullLogToggleButton")->click();
        QVERIFY(log->isVisible() && log->isReadOnly());
        log->setFocus();
        QTest::keyClick(log, Qt::Key_A, Qt::ControlModifier);
        QVERIFY(log->textCursor().hasSelection());
        auto* save = button(window, "exportLogButton");
        QVERIFY(save->isEnabled());
        const auto snapshot = log->toPlainText().toUtf8();
        QTest::mouseClick(save, Qt::LeftButton);
        QPointer<QFileDialog> dialog(window.findChild<QFileDialog*>("exportLogDialog"));
        QVERIFY(dialog && dialog->isVisible());
        QCOMPARE(window.controller()->state(), State::Checking);
        const auto path = dir.filePath(QStringLiteral("检测中 日志.txt"));
        dialog->selectFile(path);
        DetectionResult value;
        value.taskId = 1;
        value.source = Source::Fake;
        value.reason = QStringLiteral("模拟终态新日志");
        emit backend->log(1, value.reason);
        backend->finish(value);
        QTRY_COMPARE(window.controller()->state(), State::Blocked);
        QTRY_VERIFY(log->toPlainText().contains(value.reason));
        QVERIFY(dialog && dialog->isVisible());
        QVERIFY(QMetaObject::invokeMethod(dialog, "accept"));
        QTRY_VERIFY(dialog.isNull());
        QVERIFY(QFile::exists(path));
        QCOMPARE(read(path), snapshot);
        QCOMPARE(text(window, "exportFeedbackLabel"), QStringLiteral("日志已导出：") + path);
    }

    void oneTerminalAndLateEvents()
    {
        auto* backend = new ControlledBackend;
        MainWindow window(backend);
        window.show();
        auto* ctrl = window.controller();
        QSignalSpy results(ctrl, &DriverController::resultChanged), clears(ctrl, &DriverController::cleared);
        QSignalSpy states(ctrl, &DriverController::stateChanged);
        connect(ctrl, &DriverController::resultChanged, ctrl, [ctrl] { ctrl->refresh(); ctrl->cancel(); });
        connect(ctrl, &DriverController::stateChanged, ctrl, [ctrl](quint64, State state) {
            if (state != State::Checking) { ctrl->refresh(); ctrl->cancel(); }
        });
        connect(ctrl, &DriverController::cleared, ctrl, [ctrl] { ctrl->refresh(); ctrl->cancel(); });
        DetectionResult a;
        a.source = Source::Fake; a.taskId = 1; a.os.name = "fixture-A"; a.planValid = a.ready = true;
        a.packages = {{"fake-a", "1", "2", "amd64", "upgrade"}};
        ctrl->refresh();
        backend->finish(a);
        QCOMPARE(ctrl->state(), State::Ready);
        QCOMPARE(backend->starts, 1);
        QCOMPARE(results.count(), 1);
        QVERIFY(button(window, "planDetailsButton")->isEnabled());
        ctrl->refresh();
        QCOMPARE(ctrl->taskId(), quint64(2));
        QVERIFY(ctrl->current().packages.isEmpty());
        QVERIFY(!button(window, "planDetailsButton")->isEnabled());
        const auto before = logs(window);
        emit backend->log(1, "late-A");
        emit backend->result(a);
        emit backend->cleared(1);
        QCOMPARE(logs(window), before);
        QCOMPARE(ctrl->state(), State::Checking);
        QVERIFY(ctrl->current().os.name.isEmpty());
        DetectionResult b = a;
        b.taskId = 2; b.os.name = "fixture-B"; b.ready = false; b.planValid = false; b.packages.clear();
        backend->finish(b);
        emit backend->result(a);
        emit backend->result(b);
        emit backend->cleared(2);
        emit backend->log(2, "late-B");
        QCOMPARE(ctrl->state(), State::Blocked);
        QCOMPARE(results.count(), 2);
        QCOMPARE(clears.count(), 2);
        QCOMPARE(states.count(), 4);
        QCOMPARE(backend->starts, 2);
        QCOMPARE(backend->cancels, 0);
        QCOMPARE(ctrl->current().os.name, QString("fixture-B"));
        QVERIFY(text(window, "osNameLabel").startsWith("fixture-B"));
        QCOMPARE(logs(window), before);
        QVERIFY(!button(window, "installButton")->isEnabled());
        QVERIFY(button(window, "planDetailsButton")->isEnabled());
        qInfo() << "A/B terminal count=2; late A and duplicate B ignored; terminal reentry rejected";

        // Checking is synchronous: cancel can arrive before backend->check is called.
        for (bool atState : {true, false})
        {
            auto* pending = new ControlledBackend(Source::Real);
            DriverController cancelled(pending);
            QSignalSpy done(&cancelled, &DriverController::cleared);
            if (atState)
                connect(&cancelled, &DriverController::stateChanged, &cancelled, [&](quint64, State state) {
                    if (state == State::Checking) cancelled.cancel();
                });
            else
                connect(&cancelled, &DriverController::log, &cancelled, [&] { cancelled.cancel(); });
            cancelled.refresh();
            QCOMPARE(pending->starts, 0);
            QCOMPARE(done.count(), 1);
            QVERIFY(!cancelled.busy());
            QVERIFY(cancelled.state() != State::Checking);
        }
        // Cancellation from actual backend logs can run on the same stack as check/finishQuery.
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        for (bool afterCpu : {false, true})
        {
            const auto trace = dir.filePath(afterCpu ? "after-cpu" : "before-cpu");
            auto* real = new DriverBackend(query("ok", trace), query("ok", trace));
            DriverController cancelled(real);
            QSignalSpy done(&cancelled, &DriverController::cleared), raw(real, &IBackend::result);
            connect(&cancelled, &DriverController::log, &cancelled, [&](quint64, const QString& message) {
                if (message.startsWith(afterCpu ? "uname rc=" : "os-release")) cancelled.cancel();
            });
            cancelled.refresh();
            QTRY_COMPARE(done.count(), 1);
            QCOMPARE(raw.count(), 0);
            QVERIFY(!cancelled.busy());
            QCOMPARE(cancelled.state(), State::Blocked);
            QTRY_VERIFY(real->findChildren<QProcess*>().isEmpty());
            QCOMPARE(read(trace), afterCpu ? QByteArray("-m ok\n") : QByteArray());
        }
        // Reentry into the real backend itself during result/cleared cannot launch another query.
        const auto trace = dir.filePath("terminal_reentry");
        DriverBackend real(query("ok", trace), query("ok", trace));
        QSignalSpy raw(&real, &IBackend::result), done(&real, &IBackend::cleared);
        connect(&real, &IBackend::result, &real, [&] { real.check(99); real.cancel(); });
        connect(&real, &IBackend::cleared, &real, [&] { real.check(100); real.cancel(); });
        real.check(1);
        QTRY_COMPARE(done.count(), 1);
        QCOMPARE(raw.count(), 1);
        QTRY_VERIFY(real.findChildren<QProcess*>().isEmpty());
        QCOMPARE(read(trace), QByteArray("-m ok\n--print-architecture ok\n"));
        qInfo() << "cancellation before/after first process and real terminal reentry verified";

        MainWindow fake(new FakeBackend(a, 200));
        fake.show();
        auto* fakeCtrl = fake.controller();
        QSignalSpy fakeDone(fakeCtrl, &DriverController::cleared);
        fakeCtrl->refresh();
        QCOMPARE(fakeCtrl->state(), State::Checking);
        QVERIFY(!button(fake, "installButton")->isEnabled());
        QVERIFY(!fake.close());
        QTRY_VERIFY(!fake.isVisible());
        QCOMPARE(fakeDone.count(), 1);
        QCOMPARE(fakeCtrl->state(), State::Blocked);
        QVERIFY(fakeCtrl->current().packages.isEmpty());
        QVERIFY(!fake.isVisible());
    }

    void terminalHandoff_data()
    {
        QTest::addColumn<bool>("fake");
        QTest::addColumn<bool>("cancelled");
        QTest::newRow("real-complete") << false << false;
        QTest::newRow("fake-complete") << true << false;
        QTest::newRow("real-cancel") << false << true;
        QTest::newRow("fake-cancel") << true << true;
    }

    void terminalHandoff()
    {
        QFETCH(bool, fake);
        QFETCH(bool, cancelled);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto trace = dir.filePath("handoff");
        IBackend* backend = fake ? static_cast<IBackend*>(new FakeBackend(FakeBackend::Scenario::Ready))
                                 : static_cast<IBackend*>(new DriverBackend(query("ok", trace), query("ok", trace)));
        DriverController ctrl(backend);
        const auto terminal = fake ? State::Ready : State::Blocked;
        QSignalSpy results(&ctrl, &DriverController::resultChanged), clears(&ctrl, &DriverController::cleared);
        QSignalSpy raw(backend, &IBackend::result), backendClears(backend, &IBackend::cleared);
        quint64 duringBackendClear = 0;
        connect(&ctrl, &DriverController::resultChanged, &ctrl, [&] { ctrl.refresh(); ctrl.cancel(); });
        connect(&ctrl, &DriverController::stateChanged, &ctrl, [&](quint64, State state) {
            if (state != State::Checking) { ctrl.refresh(); ctrl.cancel(); }
        });
        connect(&ctrl, &DriverController::cleared, &ctrl, [&] { ctrl.refresh(); ctrl.cancel(); });
        connect(backend, &IBackend::result, &ctrl, [&] { backend->check(99); ctrl.refresh(); });
        // Registered after the controller's backend-cleared slot: controller publication
        // has returned, but the backend is still publishing A on the same stack.
        connect(backend, &IBackend::cleared, &ctrl, [&](quint64 id) {
            if (id == 1)
            {
                backend->check(100);
                backend->cancel();
                ctrl.refresh();
                duringBackendClear = ctrl.taskId();
            }
        });
        ctrl.refresh();
        if (cancelled)
            ctrl.cancel();
        QTRY_COMPARE(backendClears.count(), 1);
        QCOMPARE(duringBackendClear, quint64(1));
        QCOMPARE(ctrl.taskId(), quint64(1));
        QCOMPARE(ctrl.state(), cancelled ? State::Blocked : terminal);
        QVERIFY(!ctrl.busy());
        QCOMPARE(results.count(), 1);
        QCOMPARE(clears.count(), 1);
        QCOMPARE(raw.count(), cancelled ? 0 : 1);
        // A subsequent ordinary event must be accepted and actually finish B.
        QTimer::singleShot(0, &ctrl, &DriverController::refresh);
        QTRY_COMPARE(clears.count(), 2);
        QCOMPARE(ctrl.taskId(), quint64(2));
        QCOMPARE(ctrl.state(), terminal);
        QVERIFY(!ctrl.busy());
        QCOMPARE(results.count(), 2);
        QCOMPARE(backendClears.count(), 2);
        QCOMPARE(raw.count(), cancelled ? 1 : 2);
        if (!fake)
        {
            const QByteArray round("-m ok\n--print-architecture ok\n");
            QCOMPARE(read(trace), cancelled ? round : round + round);
        }
        qInfo() << "terminal handoff" << (fake ? "fake" : "real") << "cancelled=" << cancelled
                << "sync refresh rejected; normal round B completed";
    }

    void cancelDuringProcessEvents_data()
    {
        QTest::addColumn<QString>("event");
        QTest::newRow("stdout") << QString("stdout");
        QTest::newRow("stderr") << QString("stderr");
        QTest::newRow("not-running") << QString("not-running");
    }

    void cancelDuringProcessEvents()
    {
        QFETCH(QString, event);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto trace = dir.filePath("cancel-events");
        const auto scenario = event == "stderr" ? "cancel-stderr" : "delayed";
        auto* backend = new DriverBackend(query(scenario, trace), query("ok", trace), 5000, 50);
        DriverController ctrl(backend);
        QSignalSpy raw(backend, &IBackend::result), done(&ctrl, &DriverController::cleared);
        ctrl.refresh();
        QTRY_VERIFY(backend->findChild<QProcess*>());
        auto* process = backend->findChild<QProcess*>();
        QTRY_COMPARE(process->state(), QProcess::Running);
        const auto child = static_cast<pid_t>(process->processId());
        int cancels = 0;
        const auto cancel = [&] { ++cancels; ctrl.cancel(); };
        if (event == "stdout")
            connect(process, &QProcess::readyReadStandardOutput, &ctrl, cancel);
        else if (event == "stderr")
            connect(process, &QProcess::readyReadStandardError, &ctrl, cancel);
        else
            connect(process, &QProcess::stateChanged, &ctrl, [&](QProcess::ProcessState state) {
                if (state == QProcess::NotRunning) cancel();
            });
        QTRY_COMPARE(done.count(), 1);
        QVERIFY(cancels > 0);
        QCOMPARE(raw.count(), 0);
        QCOMPARE(ctrl.state(), State::Blocked);
        QVERIFY(!ctrl.busy());
        QTRY_VERIFY(backend->findChildren<QProcess*>().isEmpty());
        QCOMPARE(::kill(child, 0), -1);
        QCOMPARE(errno, ESRCH);
        QCOMPARE(read(trace), QByteArray("-m ") + scenario + "\n");
        backend->setQueryFixture(query("ok", trace), query("ok", trace));
        ctrl.refresh();
        QTRY_COMPARE(done.count(), 2);
        QCOMPARE(raw.count(), 1);
        QCOMPARE(ctrl.current().deb, QString("amd64"));
        QCOMPARE(ctrl.taskId(), quint64(2));
        QVERIFY(!ctrl.busy());
        qInfo() << "cancel on" << event << "own child reaped, next query completed";
    }

    void refreshHeartbeatAndClose()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto trace = dir.filePath("delay");
        auto* backend = new DriverBackend(query("delayed", trace), query("ok", trace));
        MainWindow window(backend);
        window.show();
        auto* ctrl = window.controller();
        QSignalSpy clears(ctrl, &DriverController::cleared);
        auto* refresh = button(window, "refreshButton");
        auto* log = window.findChild<QPlainTextEdit*>("logView");
        QTimer heartbeat;
        heartbeat.setInterval(20);
        int beats = 0;
        connect(&heartbeat, &QTimer::timeout, &window, [&] { if (ctrl->busy()) ++beats; });
        heartbeat.start();
        QTest::mouseClick(refresh, Qt::LeftButton);
        QCOMPARE(ctrl->state(), State::Checking);
        QTest::mouseClick(refresh, Qt::LeftButton);
        ctrl->refresh();
        QTRY_VERIFY(read(trace).contains("-m delayed\n"));
        QVERIFY(ctrl->busy());
        QTest::keyClick(log, Qt::Key_A, Qt::ControlModifier);
        QVERIFY(log->textCursor().hasSelection());
        QTRY_COMPARE(ctrl->state(), State::Blocked);
        QVERIFY(beats >= 1);
        QCOMPARE(read(trace), QByteArray("-m delayed\n--print-architecture ok\n"));
        QCOMPARE(ctrl->taskId(), quint64(1));
        QCOMPARE(clears.count(), 1);
        qInfo() << "20ms heartbeat while delayed query=" << beats << "refresh count=1; Ctrl+A processed";
        QTRY_VERIFY(backend->findChildren<QProcess*>().isEmpty());
        backend->setQueryFixture(query("hang", trace), query("ok", trace));
        QTest::mouseClick(refresh, Qt::LeftButton);
        QTRY_VERIFY(read(trace).contains("-m hang\n"));
        auto* process = backend->findChild<QProcess*>();
        QVERIFY(process && process->state() == QProcess::Running);
        const auto child = static_cast<pid_t>(process->processId());
        QVERIFY(child > 0);
        QSignalSpy stopped(process, QOverload<int,QProcess::ExitStatus>::of(&QProcess::finished));
        QVERIFY(!window.close());
        QTRY_VERIFY(!window.isVisible());
        QCOMPARE(clears.count(), 2);
        QCOMPARE(stopped.count(), 1);
        QVERIFY(!ctrl->busy());
        QTRY_VERIFY(backend->findChildren<QProcess*>().isEmpty());
        QCOMPARE(::kill(child, 0), -1);
        QCOMPARE(errno, ESRCH);
        QCOMPARE(stopped.at(0).at(1).value<QProcess::ExitStatus>(), QProcess::CrashExit);
        QCOMPARE(read(trace), QByteArray("-m delayed\n--print-architecture ok\n-m hang\n"));
        qInfo() << "busy close own child reaped pid=" << child;
    }

    void errorRetryAndBusyClose()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto trace = dir.filePath("retry");
        auto* backend = new DriverBackend(query("ok", trace), query("ok", trace));
        MainWindow window(backend);
        window.show();
        auto* ctrl = window.controller();
        auto* refresh = button(window, "refreshButton");
        QSignalSpy results(ctrl, &DriverController::resultChanged);
        QTest::mouseClick(refresh, Qt::LeftButton);
        QTRY_COMPARE(ctrl->state(), State::Blocked);
        QCOMPARE(text(window, "debArchLabel"), QString("amd64"));
        QTRY_VERIFY(backend->findChildren<QProcess*>().isEmpty());
        backend->setQueryFixture(query("ok", trace), query("nonzero", trace));
        QTest::mouseClick(refresh, Qt::LeftButton);
        QCOMPARE(text(window, "debArchLabel"), QStringLiteral("检测中"));
        QVERIFY(ctrl->current().deb.isEmpty());
        QTRY_COMPARE(ctrl->state(), State::Blocked);
        QCOMPARE(text(window, "debArchLabel"), QStringLiteral("未知"));
        QCOMPARE(ctrl->current().cpu, QString("x86_64"));
        QVERIFY(text(window, "blockingReasonLabel").contains(QStringLiteral("退出失败")));
        QTRY_VERIFY(backend->findChildren<QProcess*>().isEmpty());
        backend->setQueryFixture(query("ok", trace), query("ok", trace));
        QTest::mouseClick(refresh, Qt::LeftButton);
        QTRY_COMPARE(ctrl->state(), State::Blocked);
        QCOMPARE(results.count(), 3);
        QCOMPARE(ctrl->current().taskId, quint64(3));
        QCOMPARE(text(window, "debArchLabel"), QString("amd64"));
        QVERIFY(ctrl->current().errors.isEmpty());
        QVERIFY(!button(window, "installButton")->isEnabled());
        QVERIFY(button(window, "planDetailsButton")->isEnabled());
        QVERIFY(window.close());
        // Synchronous QWidget close on Checking must not launch a child afterwards.
        MainWindow early(new DriverBackend(query("hang", trace), query("ok", trace)));
        early.show();
        auto* earlyCtrl = early.controller();
        QSignalSpy cleared(earlyCtrl, &DriverController::cleared);
        connect(earlyCtrl, &DriverController::stateChanged, &early, [&](quint64, State state) {
            if (state == State::Checking) early.close();
        });
        const auto previous = read(trace);
        earlyCtrl->refresh();
        QTRY_VERIFY(!early.isVisible());
        QCOMPARE(cleared.count(), 1);
        QVERIFY(!earlyCtrl->busy());
        QCOMPARE(read(trace), previous);
    }
};
QTEST_MAIN(BackendTest)
#include "test_backend.moc"
