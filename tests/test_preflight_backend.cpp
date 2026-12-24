#include "backend/driver/DriverBackend.h"
#include <QDir>
#include <QFileInfo>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QFile>
#include <QtTest>
#include <QCryptographicHash>
#include <QJsonArray>
#include "core/DriverController.h"
#include "ui/MainWindow.h"
#include <QPushButton>
#include <signal.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>

class PreflightBackendTest : public QObject
{
    Q_OBJECT
private:
    QString realRoot() const { return qEnvironmentVariable("GPU_PHASE2_REAL_ASSETS") + "/中文 空格"; }
    QString fakeRoot() const { return qEnvironmentVariable("GPU_PHASE2_FAKE_ASSETS"); }
    QStringList ownedDirs() const
    {
        return QDir(QString("/run/user/%1").arg(getuid())).entryList({"gpu-preflight-*"}, QDir::Dirs | QDir::NoDotAndDotDot);
    }
    QJsonObject resultFor(DriverBackend& backend, quint64 id)
    {
        QSignalSpy rows(&backend, &IBackend::result), clears(&backend, &IBackend::cleared);
        backend.check(id);
        if (!clears.wait(140000) || rows.count() != 1 || clears.count() != 1 || backend.busy())
            return {};
        const auto result = rows.first().first().value<DetectionResult>();
        if (result.taskId != id || result.source != Source::Real || result.ready || result.planValid)
            return {};
        return result.preflight;
    }
    void rejectCleanupReplacement(const QString& scenario, const QString& sentinelName)
    {
        // The rename and sentinel live entirely in this test's own tmpfs fixture.
        const QString runtime = QString("/run/user/%1").arg(getuid());
        QTemporaryDir fixture(runtime+"/FAKE-cleanup-XXXXXX"); QVERIFY(fixture.isValid());
        const auto before = ownedDirs();
        DriverBackend backend(fixture.path());
        backend.setHelperFixture(scenario);
        QSignalSpy rows(&backend, &IBackend::result), clears(&backend, &IBackend::cleared), logs(&backend, &IBackend::log);
        backend.check(91);
        auto unknown = [&] {
            for (const auto& line : logs)
                if (line.at(1).toString().contains(QStringLiteral("预检资源回收状态未知"))) return true;
            return false;
        };
        QTRY_VERIFY_WITH_TIMEOUT(clears.count() || unknown(), 6000);
        QFile marker(fixture.filePath("task-path")); QVERIFY(marker.open(QIODevice::ReadOnly));
        const QString task = QString::fromUtf8(marker.readAll());
        QVERIFY(task.startsWith(runtime+"/gpu-preflight-"));
        QVERIFY(QRegularExpression("\\Agpu-preflight-[0-9a-f]{32}\\z").match(QFileInfo(task).fileName()).hasMatch());
        QVERIFY(!before.contains(QFileInfo(task).fileName()));
        QFile worker(fixture.filePath("worker")); QVERIFY(worker.open(QIODevice::ReadOnly));
        bool ok = false; const pid_t pid = worker.readAll().toInt(&ok);
        QVERIFY(ok && pid > 1 && ::kill(pid, 0) == -1 && errno == ESRCH);
        QFile sentinel(task+"/"+sentinelName);
        const QByteArray contents = sentinel.open(QIODevice::ReadOnly) ? sentinel.readAll() : QByteArray();
        sentinel.close();
        // Move only this known synthetic root into the fixture for test teardown.
        if (QFileInfo::exists(task)) QVERIFY(QDir().rename(task, fixture.filePath("retained")));
        QCOMPARE(ownedDirs(), before);
        QCOMPARE(contents, QByteArray("FAKE sentinel untouched"));
        QVERIFY(unknown());
        QVERIFY(backend.busy());
        QCOMPARE(clears.count(), 0);
        QCOMPARE(rows.count(), 0);
        backend.cancel(); backend.check(92);
        QVERIFY(backend.busy());
        qInfo() << "FAKE_CLEANUP_PRESERVED" << scenario;
    }
private slots:
    void initTestCase() { qRegisterMetaType<DetectionResult>(); }
    void embeddedHelperRealSnapshot()
    {
        const auto before = ownedDirs();
        auto* backend = new DriverBackend(realRoot());
        DriverController controller(backend);
        QSignalSpy raw(backend, &IBackend::result), clears(&controller, &DriverController::cleared);
        QSignalSpy results(&controller, &DriverController::resultChanged);
        QElapsedTimer elapsed; elapsed.start();
        controller.refresh();
        QTRY_COMPARE_WITH_TIMEOUT(clears.count(), 1, 140000);
        QVERIFY(elapsed.elapsed() < 140000);
        QCOMPARE(raw.count(), 1);
        QCOMPARE(results.count(), 1);
        const auto result = controller.current();
        QCOMPARE(result.taskId, quint64(1));
        QCOMPARE(result.source, Source::Real);
        QVERIFY(!result.ready && !result.planValid);
        QVERIFY(!controller.canPrepareInstall());
        QCOMPARE(result.packages.size(), 3);
        const auto protocol = result.preflight;
        QCOMPARE(protocol.value("code").toString(), QString("notChecked"));
        QCOMPARE(protocol.value("match").toString(), QString("matched"));
        QCOMPARE(protocol.value("zip").toString(), QString("checked"));
        QCOMPARE(protocol.value("deb").toString(), QString("checked"));
        const auto rows = protocol.value("rows").toArray();
        QCOMPARE(rows.size(), 3);
        QSet<QString> components;
        for (int i = 0; i < rows.size(); ++i)
        {
            const auto row = rows.at(i).toObject();
            const auto& package = result.packages.at(i);
            components.insert(package.name);
            QCOMPARE(package.name, row.value("name").toString());
            QCOMPARE(package.target, row.value("target").toString());
            QCOMPARE(package.current, row.value("current").toString());
            QCOMPARE(package.action, row.value("action").toString());
            QCOMPARE(package.architecture, row.value("architecture").toString());
        }
        const QSet<QString> expectedComponents{"mwv207-dev", "mwv207-dkms", "mwv207-vaapi"};
        QCOMPARE(components, expectedComponents);
        QCOMPARE(protocol.value("trust").toString(), QString("unverified"));
        const auto risks = protocol.value("risks").toObject();
        QCOMPARE(risks.value("network").toString(), QString("notChecked"));
        const int previewRc = protocol.value("previewRc").toInt(-1);
        QVERIFY(previewRc == 0 || previewRc == 1 || previewRc == 21);
        QCOMPARE(controller.state(), previewRc == 21 && !result.recoveryRequired
            ? DriverController::State::UpToDate : DriverController::State::Blocked);
        QCOMPARE(risks.value("dependencies").toString(), QString(previewRc == 0 ? "simulated" : previewRc == 21 ? "noChanges" : "blocked"));
        if (previewRc == 0)
        {
            const auto preview = protocol.value("preview").toString();
            QVERIFY(isReadablePlan(preview.toUtf8()));
            QVERIFY(preview.contains(QStringLiteral("APT 完整安装计划")));
            QVERIFY(preview.contains(QStringLiteral("Inst ")) || preview.contains(QStringLiteral("Conf ")));
            for (const auto& row : result.packages)
                QVERIFY(preview.contains(row.name) && preview.contains(row.target));
        }
        else QVERIFY(protocol.value("preview").toString().isEmpty());
        QMap<QString, QString> installed;
        for (const auto& item : rows)
        {
            const auto row = item.toObject();
            if (row["state"] == QJsonValue("installed") && !row["held"].toBool())
                installed.insert(row["name"].toString(), row["current"].toString());
            else if (row["state"] == QJsonValue("absent"))
                installed.insert(row["name"].toString(), QString());
        }
        const QMap<QString, QString> known{{"mwv207-dev", "1.6.10-0kylin1"}, {"mwv207-dkms", ""}, {"mwv207-vaapi", "1.6.2-0kylin1"}};
        if (installed == known)
        {
            QCOMPARE(previewRc, 0);
            for (const auto& package : result.packages)
                QCOMPARE(package.action, QString(package.name == "mwv207-dev" ? "upgrade" : package.name == "mwv207-dkms" ? "install" : "unchanged"));
        }
        QVERIFY((QSet<QString>{"observedFree", "busy", "unknown"}.contains(risks.value("locks").toString())));
        QVERIFY((QSet<QString>{"targetEstimateOnly", "insufficient", "unknown", "noTargetChanges"}.contains(risks.value("space").toString())));
        QVERIFY(result.reason.contains(QStringLiteral("锁")));
        QVERIFY(result.reason.contains(QStringLiteral("空间")) || risks.value("space") == QJsonValue("noTargetChanges"));
        QVERIFY(result.reason.contains(QStringLiteral("部署文件权限及摘要核对通过"))
            || result.reason.contains(QStringLiteral("可信部署缺失或与当前构建不一致")));
        QVERIFY(!result.reason.contains(QStringLiteral("真实执行尚未通过安全验收，禁止安装")));
        qInfo().noquote() << "REAL_RISK_OBSERVATIONS" << risks;
        const auto resource = protocol.value("resource").toObject();
        const auto filePath = realRoot() + "/kylin/JM9_1.7.4-driver-kos-desktop-release-x86_64.zip";
        QFile original(filePath); QVERIFY(original.open(QIODevice::ReadOnly));
        QCryptographicHash digest(QCryptographicHash::Sha256); QVERIFY(digest.addData(&original));
        QCOMPARE(resource.value("path").toString(), filePath);
        QCOMPARE(resource.value("size").toInt(), int(original.size()));
        QCOMPARE(resource.value("sha256").toString(), QString::fromLatin1(digest.result().toHex()));
        QCOMPARE(resource.value("sha256").toString(), qEnvironmentVariable("GPU_PHASE2_ASSET_SHA256"));
        struct stat st{};
        QVERIFY(::fstat(original.handle(), &st) == 0);
        const QJsonArray expectedIdentity{QString::number(st.st_dev), QString::number(st.st_ino),
            QString::number(st.st_size), QString::number(qint64(st.st_mtim.tv_sec)*1000000000+st.st_mtim.tv_nsec),
            QString::number(qint64(st.st_ctim.tv_sec)*1000000000+st.st_ctim.tv_nsec)};
        QCOMPARE(resource.value("fileIdentity").toArray(), expectedIdentity);
        QCOMPARE(ownedDirs(), before);
        QCOMPARE(raw.first().first().value<DetectionResult>().preflight, protocol);
        qInfo().noquote() << "REAL_EMBEDDED" << resource << "ms=" << elapsed.elapsed();
    }
    void helperProtocolAndLifecycle()
    {
        QTemporaryDir fixture(fakeRoot()+"/FAKE-protocol-XXXXXX"); QVERIFY(fixture.isValid());
        const auto before = ownedDirs();
        DriverBackend backend(fixture.path());
        backend.setHelperFixture("valid");
        QCOMPARE(resultFor(backend, 21).value("code").toString(), QString("resource"));
        quint64 id = 21;
        for (const auto* scenario : {"missing", "bad", "stdout", "stderr", "wrong-task", "wrong-type", "missing-field", "duplicate", "nested-duplicate", "unknown-field", "invalid-utf8", "extra", "wrong-rc", "start-error"})
        {
            backend.setHelperFixture(scenario);
            QSignalSpy rows(&backend, &IBackend::result), clears(&backend, &IBackend::cleared);
            backend.check(++id);
            QTRY_COMPARE_WITH_TIMEOUT(clears.count(), 1, 6000);
            QCOMPARE(rows.count(), 1);
            const auto value = rows.first().first().value<DetectionResult>();
            QCOMPARE(value.taskId, id);
            QVERIFY(value.preflight.isEmpty());
            QVERIFY(!value.ready && !value.planValid);
            QCOMPARE(ownedDirs(), before);
            qInfo() << "FAKE_PROTOCOL_REJECTED" << scenario;
        }
        backend.setHelperFixture("valid");
        ++id;
        QCOMPARE(resultFor(backend, id).value("taskId").toString(), QString::number(id));
    }
    void nonTargetNeverStartsHelper()
    {
        QTemporaryDir fixture(fakeRoot()+"/FAKE-non-target-XXXXXX"); QVERIFY(fixture.isValid());
        QFile os(fixture.filePath("os-release")); QVERIFY(os.open(QIODevice::WriteOnly));
        QCOMPARE(os.write("ID=uos\nVERSION_ID=20\n"), qint64(21)); os.close();
        const auto trace = fixture.filePath("query");
        DriverBackend backend({QStringLiteral(QUERY_STUB), {"ok", trace}}, {QStringLiteral(QUERY_STUB), {"ok", trace}}, 5000, 50, os.fileName());
        backend.setHelperFixture("tree");
        QSignalSpy rows(&backend, &IBackend::result), clears(&backend, &IBackend::cleared);
        const auto before = ownedDirs();
        backend.check(45);
        QTRY_COMPARE(clears.count(), 1);
        QCOMPARE(rows.count(), 1);
        const auto value = rows.first().first().value<DetectionResult>();
        QVERIFY(!value.firstTarget && value.preflight.isEmpty());
        QCOMPARE(ownedDirs(), before);
        QVERIFY(!backend.property("helperStarted").toBool());
        QVERIFY(!QFileInfo::exists(fixture.filePath("worker")));
        qInfo() << "FAKE_NON_TARGET_NO_HELPER" << value.os.family << value.os.version;
    }
    void networkGuardRejectsSockets()
    {
        QTemporaryDir fixture(fakeRoot()+"/FAKE-network-XXXXXX"); QVERIFY(fixture.isValid());
        DriverBackend backend(fixture.path()); backend.setHelperFixture("network");
        QCOMPARE(resultFor(backend, 31).value("code").toString(), QString("resource"));
        backend.setHelperFixture("guard-fail");
        QVERIFY(resultFor(backend, 32).isEmpty());
        QVERIFY(!backend.busy());
        QVERIFY(!QFileInfo::exists(fixture.filePath("guard-ran")));
        qInfo() << "FAKE_NETWORK_GUARD" << "anonymous UNIX stream IPC passed; external sockets/other socketpairs/io_uring denied; guard failure did not run worker";
    }
    void helperProcessTreeReaped()
    {
        const auto before = ownedDirs();
        for (const auto* scenario : {"tree", "staged-tree", "crash-tree", "timeout", "supervisor-crash"})
        {
            QTemporaryDir fixture(fakeRoot()+"/FAKE-tree-XXXXXX"); QVERIFY(fixture.isValid());
            auto* backend = new DriverBackend(fixture.path());
            backend->setHelperFixture(scenario, 1500);
            MainWindow window(backend); window.show();
            auto* controller = window.controller();
            QSignalSpy clears(backend, &IBackend::cleared), results(backend, &IBackend::result);
            QTimer heartbeat; heartbeat.setInterval(20); int beats = 0;
            connect(&heartbeat, &QTimer::timeout, &window, [&]{ ++beats; }); heartbeat.start();
            controller->refresh();
            QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(fixture.filePath("grandchild")), 5000);
            QList<pid_t> pids;
            for (const auto* name : {"worker", "child", "grandchild"})
            {
                QTRY_VERIFY(QFileInfo(fixture.filePath(name)).size() > 0);
                QFile pid(fixture.filePath(name)); QVERIFY(pid.open(QIODevice::ReadOnly));
                bool ok; const auto n = pid.readAll().toInt(&ok); QVERIFY(ok && n > 1); pids << n;
            }
            QVERIFY(controller->busy());
            const bool cancelRound = QByteArray(scenario) == "tree" || QByteArray(scenario) == "staged-tree";
            if (cancelRound) window.close();
            QTRY_COMPARE_WITH_TIMEOUT(clears.count(), 1, 5000);
            QVERIFY(!controller->busy());
            QCOMPARE(results.count(), cancelRound ? 0 : 1);
            for (pid_t pid : pids) { QVERIFY(::kill(pid, 0) == -1 && errno == ESRCH); }
            QCOMPARE(ownedDirs(), before);
            QVERIFY(beats >= 2);
            QVERIFY(!window.findChild<QPushButton*>("installButton")->isEnabled());
            qInfo() << "FAKE_TREE_REAPED" << scenario << pids << "heartbeat" << beats;
        }
    }
    void helperCleanupRootSwap()
    {
        rejectCleanupReplacement("cleanup-root-swap", "sentinel");
    }
    void helperCleanupForeignSnapshot()
    {
        rejectCleanupReplacement("cleanup-foreign", "gpu-preflight-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/snapshot.zip");
    }
    void helperRecoveryForeignSnapshot()
    {
        rejectCleanupReplacement("recovery-foreign", "gpu-preflight-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/snapshot.zip");
    }
    void backendFixtureIsolation()
    {
        qRegisterMetaType<DetectionResult>();
        // Real read-only backend and explicitly simulated backend have independent task IDs.
        DriverBackend real;
        FakeBackend fake(FakeBackend::Scenario::Ready);
        QSignalSpy realResults(&real, &IBackend::result), fakeResults(&fake, &IBackend::result);
        QSignalSpy realClears(&real, &IBackend::cleared), fakeClears(&fake, &IBackend::cleared);
        real.check(41);
        fake.check(82);
        QTRY_COMPARE_WITH_TIMEOUT(realResults.count(), 1, 12000);
        QTRY_COMPARE(fakeResults.count(), 1);
        QTRY_COMPARE(realClears.count(), 1);
        QTRY_COMPARE(fakeClears.count(), 1);
        const auto measured = qvariant_cast<DetectionResult>(realResults.at(0).at(0));
        const auto simulated = qvariant_cast<DetectionResult>(fakeResults.at(0).at(0));
        QCOMPARE(measured.source, Source::Real);
        QCOMPARE(simulated.source, Source::Fake);
        QCOMPARE(measured.taskId, quint64(41));
        QCOMPARE(simulated.taskId, quint64(82));
        QCOMPARE(realClears.at(0).at(0).toULongLong(), quint64(41));
        QCOMPARE(fakeClears.at(0).at(0).toULongLong(), quint64(82));
        QVERIFY(!real.busy());
        QVERIFY(!fake.busy());
        QProcess product;
        product.start(QCoreApplication::applicationDirPath() + "/gpu-maintenance-tool",
                      {"--query-fixture", "FAKE"});
        QVERIFY(product.waitForFinished(5000));
        QCOMPARE(product.exitStatus(), QProcess::NormalExit);
        QCOMPARE(product.exitCode(), 2);
        // The registered runner must allocate its own fixture working root.
        QCOMPARE(QFileInfo(QDir::currentPath()).fileName(), QString("phase2-backend-fixtures"));
        const QDir fakeRoot(qEnvironmentVariable("GPU_PHASE2_FAKE_ASSETS"));
        const QDir realRoot(qEnvironmentVariable("GPU_PHASE2_REAL_ASSETS"));
        QVERIFY(fakeRoot.exists() && realRoot.exists());
        QVERIFY(fakeRoot.canonicalPath() != realRoot.canonicalPath());
        QTemporaryDir fixture(fakeRoot.filePath("FAKE-backend-XXXXXX"));
        QVERIFY(fixture.isValid());
        QFile marker(fixture.filePath("fixture.txt"));
        QVERIFY(marker.open(QIODevice::WriteOnly));
        QCOMPARE(marker.write("FAKE only"), qint64(9));
        marker.close();
        QVERIFY(!QFileInfo::exists(realRoot.filePath("fixture.txt")));
    }
};
QTEST_MAIN(PreflightBackendTest)
#include "test_preflight_backend.moc"
