#include "ui/MainWindow.h"
#include "ui/LogView.h"

#include <QAccessible>
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFontMetricsF>
#include <QGroupBox>
#include <QTemporaryDir>
#include <QLabel>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QRegion>
#include <QScrollArea>
#include <QSignalSpy>
#include <QTableWidget>
#include <QTextBlock>
#include <QTextDocument>
#include <QScrollBar>
#include <QHeaderView>
#include <QWheelEvent>
#include <QtTest>

namespace
{
QString independentQuery(const QString& path, const QString& argument)
{
    QProcess process;
    process.start(path, {argument});
    if (!process.waitForFinished(5000) || process.exitStatus() != QProcess::NormalExit
        || process.exitCode() != 0)
        return {};
    return QString::fromUtf8(process.readAllStandardOutput()).trimmed();
}

QMap<QString, QString> independentOs()
{
    QFile file("/etc/os-release");
    QMap<QString, QString> values;
    if (!file.open(QIODevice::ReadOnly))
        return values;
    while (!file.atEnd())
    {
        const QString line = QString::fromUtf8(file.readLine()).trimmed();
        const int pos = line.indexOf('=');
        if (pos < 1)
            continue;
        QString value = line.mid(pos + 1);
        if (value.size() >= 2 && ((value.startsWith('"') && value.endsWith('"'))
                                || (value.startsWith('\'') && value.endsWith('\''))))
            value = value.mid(1, value.size() - 2);
        values.insert(line.left(pos), value);
    }
    return values;
}

// 手动发送完成信号，确保关闭请求与检测回收之间存在可验证的时间窗。
class ExportTestBackend : public IBackend
{
public:
    ExportTestBackend() : IBackend(Source::Fake) {}
    bool busy() const override { return active != 0; }
    void check(quint64 id) override { active = id; }
    void cancel() override { ++cancels; }
    void finish()
    {
        DetectionResult value;
        value.source = Source::Fake;
        value.taskId = active;
        value.reason = QStringLiteral("模拟检测结束");
        emit result(value);
        active = 0;
        emit cleared(value.taskId);
    }
    quint64 active = 0;
    int cancels = 0;
};
// 仅测试库注入合成脚本；正式 FakeBackend 不提供安装入口。
class InstallTestBackend : public IBackend
{
public:
    explicit InstallTestBackend(const QString& script) : IBackend(Source::Fake), m_script(script) {}
    bool busy() const override { return false; }
    void cancel() override {}
    void check(quint64 id) override
    {
        DetectionResult value;
        value.source = Source::Fake;
        value.taskId = id;
        value.ready = value.planValid = true;
        value.packages.append({"fake-dkms", "1.0", "2.0", "amd64", "upgrade"});
        emit result(value);
        emit cleared(id);
    }
    QStringList installationCommand(const DetectionResult& result) const override
    {
        return result.ready ? QStringList{"/bin/bash", m_script} : QStringList{};
    }
private:
    QString m_script;
};
} // namespace

class GuiTest : public QObject
{
    Q_OBJECT
private slots:
    void accessibleFieldIdentity()
    {
        auto window = createDefaultWindow({"gpu-maintenance-tool"});
        QVERIFY(window);
        const struct { const char* id; const char* description; } fields[] = {
            {"osNameLabel", "操作系统"}, {"osVersionLabel", "系统版本"},
            {"cpuArchLabel", "CPU 架构"}, {"debArchLabel", "DEB 架构"},
            {"currentVersionLabel", "当前驱动版本"}, {"targetVersionLabel", "待安装版本"},
            {"gpuStatusLabel", "GPU 运行验证"}, {"packageStatusLabel", "安装包状态"},
            {"blockingReasonLabel", "阻断原因"}, {"taskStatusLabel", "任务状态"},
            {"exportFeedbackLabel", "导出结果"}
        };
        const auto verifyFields = [&] {
            for (const auto& field : fields)
            {
                auto* widget = window->findChild<QLabel*>(field.id);
                QVERIFY2(widget, field.id);
                auto* iface = QAccessible::queryAccessibleInterface(widget);
                QVERIFY2(iface && iface->isValid(), field.id);
                QCOMPARE(iface->role(), QAccessible::StaticText);
                const auto description = QString::fromUtf8(field.description);
                const auto diagnostic = QStringLiteral("%1 Description: expected=%2; actual=%3")
                    .arg(QString::fromLatin1(field.id), description, iface->text(QAccessible::Description));
                QVERIFY2(iface->text(QAccessible::Description) == description, qPrintable(diagnostic));
                QCOMPARE(iface->text(QAccessible::Name), widget->text());
                QVERIFY(iface->state().readOnly);
                QVERIFY(!iface->state().focusable);
            }
        };
        QCOMPARE(window->controller()->state(), DriverController::State::Idle);
        verifyFields();
        if (QTest::currentTestFailed())
            return;
        QCOMPARE(window->findChild<QLabel*>("taskStatusLabel")->text(), QStringLiteral("等待检测"));
        QTRY_COMPARE_WITH_TIMEOUT(window->controller()->state(), DriverController::State::Blocked, 12000);
        verifyFields();
        if (QTest::currentTestFailed())
            return;
        auto* refresh = window->findChild<QPushButton*>("refreshButton");
        QTest::mouseClick(refresh, Qt::LeftButton);
        QCOMPARE(window->controller()->state(), DriverController::State::Checking);
        verifyFields();
        for (const auto* name : {"osNameLabel", "osVersionLabel", "cpuArchLabel", "debArchLabel"})
            QCOMPARE(window->findChild<QLabel*>(name)->text(), QStringLiteral("检测中"));
        QCOMPARE(window->findChild<QLabel*>("taskStatusLabel")->text(), QStringLiteral("正在检测"));
        QTRY_COMPARE_WITH_TIMEOUT(window->controller()->state(), DriverController::State::Blocked, 12000);
        verifyFields();
    }

    void accessibleObjectContract()
    {
        auto window = createDefaultWindow({"gpu-maintenance-tool"});
        QVERIFY(window);
        const struct { const char* id; const QMetaObject* type; QAccessible::Role role; } objects[] = {
            {"mainWindow", &MainWindow::staticMetaObject, QAccessible::Window},
            {"navigationPanel", &QWidget::staticMetaObject, QAccessible::Client},
            {"driverNavigationLabel", &QLabel::staticMetaObject, QAccessible::StaticText},
            {"driverPage", &QWidget::staticMetaObject, QAccessible::Client},
            {"driverContentScrollArea", &QScrollArea::staticMetaObject, QAccessible::Client},
            {"driverTitleLabel", &QLabel::staticMetaObject, QAccessible::StaticText},
            {"systemInfoPanel", &QGroupBox::staticMetaObject, QAccessible::Grouping},
            {"osNameLabel", &QLabel::staticMetaObject, QAccessible::StaticText},
            {"osVersionLabel", &QLabel::staticMetaObject, QAccessible::StaticText},
            {"cpuArchLabel", &QLabel::staticMetaObject, QAccessible::StaticText},
            {"debArchLabel", &QLabel::staticMetaObject, QAccessible::StaticText},
            {"currentVersionLabel", &QLabel::staticMetaObject, QAccessible::StaticText},
            {"targetVersionLabel", &QLabel::staticMetaObject, QAccessible::StaticText},
            {"gpuStatusLabel", &QLabel::staticMetaObject, QAccessible::StaticText},
            {"installPlanPanel", &QGroupBox::staticMetaObject, QAccessible::Grouping},
            {"packageStatusLabel", &QLabel::staticMetaObject, QAccessible::StaticText},
            {"blockingReasonLabel", &QLabel::staticMetaObject, QAccessible::StaticText},
            {"planSummaryLabel", &QLabel::staticMetaObject, QAccessible::StaticText},
            {"taskStatusLabel", &QLabel::staticMetaObject, QAccessible::StaticText},
            {"exportFeedbackLabel", &QLabel::staticMetaObject, QAccessible::StaticText},
            {"detectionProgressBar", &QProgressBar::staticMetaObject, QAccessible::ProgressBar},
            {"installDisabledReasonLabel", &QLabel::staticMetaObject, QAccessible::StaticText},
            {"refreshButton", &QPushButton::staticMetaObject, QAccessible::Button},
            {"planDetailsButton", &QPushButton::staticMetaObject, QAccessible::Button},
            {"installButton", &QPushButton::staticMetaObject, QAccessible::Button},
            {"exportLogButton", &QPushButton::staticMetaObject, QAccessible::Button},
            {"logView", &QPlainTextEdit::staticMetaObject, QAccessible::EditableText}
        };
        for (const auto& entry : objects)
        {
            auto matches = window->findChildren<QObject*>(QString::fromLatin1(entry.id));
            if (window->objectName() == QString::fromLatin1(entry.id))
                matches.prepend(window.get());
            const auto diagnostic = QStringLiteral("%1: %2 matches").arg(entry.id).arg(matches.size());
            QVERIFY2(matches.size() == 1, qPrintable(diagnostic));
            QCOMPARE(matches.first()->metaObject(), entry.type);
            auto* iface = QAccessible::queryAccessibleInterface(matches.first());
            QVERIFY2(iface && iface->isValid(), entry.id);
            QCOMPARE(iface->role(), entry.role);
        }
        const auto iface = [&](const char* id) {
            return QAccessible::queryAccessibleInterface(window->findChild<QWidget*>(id));
        };
        auto* main = QAccessible::queryAccessibleInterface(window.get());
        QCOMPARE(main->text(QAccessible::Name), window->windowTitle());
        QCOMPARE(main->text(QAccessible::Description), QStringLiteral("显卡维护工具主窗口"));
        QCOMPARE(iface("navigationPanel")->text(QAccessible::Name), QStringLiteral("功能导航"));
        QCOMPARE(iface("driverPage")->text(QAccessible::Name), QStringLiteral("驱动安装页面"));
        QCOMPARE(iface("driverContentScrollArea")->text(QAccessible::Name), QStringLiteral("驱动安装内容"));
        QCOMPARE(iface("driverNavigationLabel")->text(QAccessible::Name), QStringLiteral("驱动安装"));
        QCOMPARE(iface("driverNavigationLabel")->text(QAccessible::Description), QStringLiteral("当前业务导航"));
        QCOMPARE(iface("driverTitleLabel")->text(QAccessible::Name), QStringLiteral("驱动安装"));
        QCOMPARE(iface("driverTitleLabel")->text(QAccessible::Description), QStringLiteral("页面标题"));
        QCOMPARE(iface("systemInfoPanel")->text(QAccessible::Name), QStringLiteral("系统与驱动"));
        QCOMPARE(iface("installPlanPanel")->text(QAccessible::Name), QStringLiteral("包检测与安装计划"));
        QCOMPARE(iface("planSummaryLabel")->text(QAccessible::Description), QStringLiteral("计划摘要"));
        QCOMPARE(iface("installDisabledReasonLabel")->text(QAccessible::Name), QStringLiteral("检测完成后可安装"));
        QCOMPARE(iface("installButton")->text(QAccessible::Description), QStringLiteral("检测完成后可安装"));

        auto* progress = iface("detectionProgressBar");
        QCOMPARE(progress->text(QAccessible::Name), QStringLiteral("检测进度"));
        QCOMPARE(progress->text(QAccessible::Description), QStringLiteral("不确定进度"));
        QVERIFY(progress->state().invisible);
        QVERIFY(progress->state().readOnly);
        auto* value = progress->valueInterface();
        QVERIFY(value);
        QCOMPARE(value->minimumValue().toInt(), 0);
        QCOMPARE(value->maximumValue().toInt(), 0);
        QCOMPARE(value->currentValue().toInt(), -1);
        QVERIFY(iface("exportFeedbackLabel")->state().invisible);
        QVERIFY(iface("exportLogButton")->state().disabled);
        QTRY_COMPARE_WITH_TIMEOUT(window->controller()->state(), DriverController::State::Blocked, 12000);
        auto* refresh = window->findChild<QPushButton*>("refreshButton");
        auto* log = iface("logView");
        QCOMPARE(log->text(QAccessible::Name), QStringLiteral("完整执行日志"));
        QVERIFY(log->state().readOnly && log->state().focusable);
        QVERIFY(log->textInterface());
        const auto logText = log->textInterface()->text(0, log->textInterface()->characterCount());
        QVERIFY(logText.contains("[task_id=1]"));
        QCOMPARE(logText, window->findChild<QPlainTextEdit*>("logView")->toPlainText());
        const struct { const char* id; const char* name; bool disabled; } buttons[] = {
            {"refreshButton", "重新检测", false}, {"exportLogButton", "导出日志", false},
            {"installButton", "开始安装", true}, {"planDetailsButton", "检测详情", false}
        };
        for (const auto& button : buttons)
        {
            auto* access = iface(button.id);
            QCOMPARE(access->text(QAccessible::Name), QString::fromUtf8(button.name));
            QCOMPARE(bool(access->state().disabled), button.disabled);
            QVERIFY(access->actionInterface());
            QCOMPARE(access->actionInterface()->actionNames().contains(QAccessibleActionInterface::pressAction()),
                     !button.disabled);
        }
        window->activateWindow();
        refresh->setFocus();
        QTRY_VERIFY(iface("refreshButton")->state().focused);
        QTest::keyClick(refresh, Qt::Key_Tab);
        QVERIFY(iface("planDetailsButton")->state().focused);
        QTest::keyClick(window->findChild<QPushButton*>("planDetailsButton"), Qt::Key_Tab);
        auto* toggle = window->findChild<QPushButton*>("logToggleButton");
        QVERIFY(toggle->hasFocus() && !toggle->isChecked());
        QTest::keyClick(toggle, Qt::Key_Space);
        QVERIFY(toggle->isChecked());
        QTest::keyClick(toggle, Qt::Key_Tab);
        auto* fullToggle = window->findChild<QPushButton*>("fullLogToggleButton");
        auto* summary = window->findChild<QPlainTextEdit*>("logSummaryView");
        QVERIFY(fullToggle->hasFocus() && summary->isVisible() && log->state().invisible);
        QTest::keyClick(fullToggle, Qt::Key_Tab);
        QVERIFY(summary->hasFocus() && summary->isReadOnly());
        QVERIFY(!summary->toPlainText().contains("task_id="));
        QTest::keyClick(summary, Qt::Key_Backtab);
        QTest::keyClick(fullToggle, Qt::Key_Space);
        QTest::keyClick(fullToggle, Qt::Key_Tab);
        QVERIFY(log->state().focused);
        QTest::keyClick(window->findChild<QPlainTextEdit*>("logView"), Qt::Key_Tab);
        QVERIFY(iface("exportLogButton")->state().focused);
        QTest::mouseClick(refresh, Qt::LeftButton);
        QCOMPARE(window->controller()->state(), DriverController::State::Checking);
        QVERIFY(!progress->state().invisible);
        QVERIFY(iface("refreshButton")->state().disabled);
        QVERIFY(iface("installButton")->state().disabled);
        QVERIFY(iface("planDetailsButton")->state().disabled);
        QTRY_COMPARE_WITH_TIMEOUT(window->controller()->state(), DriverController::State::Blocked, 12000);
        QVERIFY(progress->state().invisible);
        QVERIFY(!iface("refreshButton")->state().disabled);
    }

    void accessibleExportDialog()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        auto window = createDefaultWindow({"gpu-maintenance-tool"});
        QVERIFY(window);
        QTRY_COMPARE_WITH_TIMEOUT(window->controller()->state(), DriverController::State::Blocked, 12000);
        auto* feedback = window->findChild<QLabel*>("exportFeedbackLabel");
        QVERIFY(feedback);
        auto* feedbackAccess = QAccessible::queryAccessibleInterface(feedback);
        QVERIFY(feedbackAccess && feedbackAccess->state().invisible);
        auto* exportButton = window->findChild<QPushButton*>("exportLogButton");
        QVERIFY(exportButton && exportButton->isEnabled());
        window->activateWindow();
        exportButton->setFocus();
        QTRY_VERIFY(exportButton->hasFocus());
        QTest::keyClick(exportButton, Qt::Key_Space);
        auto dialogs = window->findChildren<QObject*>("exportLogDialog");
        QCOMPARE(dialogs.size(), 1);
        auto* dialog = qobject_cast<QFileDialog*>(dialogs.first());
        QVERIFY(dialog && dialog->isVisible());
        QCOMPARE(dialog->acceptMode(), QFileDialog::AcceptSave);
        QCOMPARE(dialog->windowTitle(), QStringLiteral("导出检测日志"));
        QCOMPARE(dialog->parentWidget(), window.get());
        QVERIFY(dialog->isModal());
        QVERIFY(!dialog->testOption(QFileDialog::DontUseNativeDialog));
        auto* access = QAccessible::queryAccessibleInterface(dialog);
        QVERIFY(access && access->isValid());
        QCOMPARE(access->role(), QAccessible::Dialog);
        QCOMPARE(access->text(QAccessible::Name), dialog->windowTitle());
        QCOMPARE(access->text(QAccessible::Description), QStringLiteral("选择日志保存位置"));
        const QString output = directory.filePath("test.txt");
        dialog->selectFile(output);
        QPointer<QFileDialog> guard(dialog);
        QTest::keyClick(dialog, Qt::Key_Escape);
        QTRY_VERIFY(guard.isNull());
        QTRY_VERIFY(exportButton->hasFocus());
        QVERIFY(QAccessible::queryAccessibleInterface(exportButton)->state().focused);
        QVERIFY(!QFile::exists(output));
        QVERIFY(feedbackAccess->state().invisible);
        QTest::mouseClick(exportButton, Qt::LeftButton);
        dialog = window->findChild<QFileDialog*>("exportLogDialog");
        QVERIFY(dialog);
        guard = dialog;
        dialog->selectFile(output);
        QVERIFY(QMetaObject::invokeMethod(dialog, "accept"));
        QTRY_VERIFY(guard.isNull());
        QVERIFY(QFile::exists(output));
        QVERIFY(!feedbackAccess->state().invisible);
        QTRY_VERIFY(exportButton->hasFocus());
        QCOMPARE(feedbackAccess->text(QAccessible::Description), QStringLiteral("导出结果"));
        QCOMPARE(feedbackAccess->text(QAccessible::Name), QStringLiteral("日志已导出：") + output);
    }

    void exportDialogReentry_data()
    {
        QTest::addColumn<int>("route");
        QTest::addColumn<bool>("accept");
        QTest::newRow("button-after-log") << 0 << true;
        QTest::newRow("direct-after-log") << 1 << false;
        QTest::newRow("queued-after-log") << 2 << true;
    }

    void exportDialogReentry()
    {
        QFETCH(int, route);
        QFETCH(bool, accept);
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        auto* backend = new ExportTestBackend;
        MainWindow window(backend);
        window.show();
        window.activateWindow();
        window.controller()->refresh();
        QCOMPARE(window.controller()->state(), DriverController::State::Checking);
        auto* log = static_cast<LogView*>(window.findChild<QPlainTextEdit*>("logView"));
        auto* save = window.findChild<QPushButton*>("exportLogButton");
        auto* feedback = window.findChild<QLabel*>("exportFeedbackLabel");
        QVERIFY(log && save && feedback);
        QTRY_VERIFY(save->isEnabled());
        const QByteArray snapshot = log->toPlainText().toUtf8();
        QVERIFY(snapshot.contains(QStringLiteral("模拟数据／非实测").toUtf8()));
        save->setFocus();
        QTRY_VERIFY(save->hasFocus());
        QTest::keyClick(save, Qt::Key_Space);
        QPointer<QFileDialog> dialog(window.findChild<QFileDialog*>("exportLogDialog"));
        QVERIFY(dialog && dialog->isVisible());
        QCOMPARE(window.findChildren<QFileDialog*>("exportLogDialog").size(), 1);
        const auto first = directory.filePath("first.txt");
        dialog->selectFile(first);
        // 信号走真实控制器和日志定时批次，防止只禁用按钮却被后续日志重新启用。
        const auto late = QStringLiteral("模拟导出选择期间追加的日志");
        emit backend->log(backend->active, late);
        QTRY_VERIFY(log->toPlainText().contains(late));
        QVERIFY(log->toPlainText().toUtf8() != snapshot);
        QCOMPARE(window.controller()->state(), DriverController::State::Checking);
        if (route == 0)
            save->click();
        else if (route == 1)
            log->exportLog();
        else
        {
            QVERIFY(QMetaObject::invokeMethod(save, "clicked", Qt::QueuedConnection, Q_ARG(bool, false)));
            QCoreApplication::sendPostedEvents(save, QEvent::MetaCall);
        }
        QCoreApplication::processEvents();
        QCOMPARE(window.findChildren<QFileDialog*>("exportLogDialog").size(), 1);
        QCOMPARE(window.findChild<QFileDialog*>("exportLogDialog"), dialog.data());
        QVERIFY(dialog->isVisible());
        QCOMPARE(QApplication::activeModalWidget(), static_cast<QWidget*>(dialog.data()));
        QVERIFY(!save->hasFocus());
        QVERIFY(!save->isEnabled());
        QVERIFY(!QFile::exists(first));
        QVERIFY(!feedback->isVisible());

        QSignalSpy finished(dialog.data(), &QDialog::finished);
        if (accept)
            QVERIFY(QMetaObject::invokeMethod(dialog.data(), "accept"));
        else
            QTest::keyClick(dialog.data(), Qt::Key_Escape);
        QTRY_VERIFY(dialog.isNull());
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.first().first().toInt(), int(accept ? QDialog::Accepted : QDialog::Rejected));
        QTRY_VERIFY(save->isEnabled() && save->hasFocus());
        QVERIFY(QAccessible::queryAccessibleInterface(save)->state().focused);
        QCOMPARE(QFile::exists(first), accept);
        if (accept)
        {
            QFile file(first);
            QVERIFY(file.open(QIODevice::ReadOnly));
            QCOMPARE(file.readAll(), snapshot);
            QCOMPARE(feedback->text(), QStringLiteral("日志已导出：") + first);
            QVERIFY(feedback->isVisible());
        }
        else
            QVERIFY(!feedback->isVisible());

        backend->finish();
        QTRY_COMPARE(window.controller()->state(), DriverController::State::Blocked);
        const QByteArray latest = log->toPlainText().toUtf8();
        QVERIFY(latest.contains(late.toUtf8()));
        QTest::keyClick(save, Qt::Key_Space);
        dialog = window.findChild<QFileDialog*>("exportLogDialog");
        QVERIFY(dialog && dialog->isVisible());
        const auto second = directory.filePath("second.txt");
        dialog->selectFile(second);
        QVERIFY(QMetaObject::invokeMethod(dialog.data(), "accept"));
        QTRY_VERIFY(dialog.isNull());
        QFile file(second);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), latest);
        QCOMPARE(feedback->text(), QStringLiteral("日志已导出：") + second);
        QTRY_VERIFY(save->hasFocus());
    }

    void exportDialogClose_data()
    {
        QTest::addColumn<bool>("checking");
        QTest::newRow("terminal") << false;
        QTest::newRow("checking") << true;
    }

    void exportDialogClose()
    {
        QFETCH(bool, checking);
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        auto* backend = new ExportTestBackend;
        int focusRestores = 0;
        MainWindow window(backend);
        window.show();
        window.activateWindow();
        window.controller()->refresh();
        if (!checking)
            backend->finish();
        QCOMPARE(window.controller()->state(), checking ? DriverController::State::Checking : DriverController::State::Blocked);
        auto* log = static_cast<LogView*>(window.findChild<QPlainTextEdit*>("logView"));
        auto* save = window.findChild<QPushButton*>("exportLogButton");
        auto* feedback = window.findChild<QLabel*>("exportFeedbackLabel");
        QVERIFY(log && save && feedback);
        QTRY_VERIFY(save->isEnabled());
        save->setFocus();
        QTRY_VERIFY(save->hasFocus());
        QTest::keyClick(save, Qt::Key_Space);
        QPointer<QFileDialog> dialog(window.findChild<QFileDialog*>("exportLogDialog"));
        QVERIFY(dialog && dialog->isVisible());
        const auto chosen = directory.filePath("not-saved.txt");
        dialog->selectFile(chosen);
        QTRY_VERIFY(!save->hasFocus());
        QSignalSpy finished(dialog.data(), &QDialog::finished);
        connect(qApp, &QApplication::focusChanged, &window, [&](QWidget*, QWidget* now) {
            if (now == save)
                ++focusRestores;
        });

        const auto pending = QStringLiteral("模拟关闭前待刷新的日志");
        if (checking)
            emit backend->log(backend->active, pending);
        QCOMPARE(window.close(), !checking);
        QCOMPARE(backend->cancels, checking ? 1 : 0);
        QCOMPARE(window.isVisible(), checking);
        QTRY_VERIFY_WITH_TIMEOUT(dialog.isNull(), 1000);
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.first().first().toInt(), int(QDialog::Rejected));
        QVERIFY(!QFile::exists(chosen));
        QVERIFY(!save->isEnabled());
        QVERIFY(!save->hasFocus());
        QCOMPARE(focusRestores, 0);
        // 此刻 Checking 尚未回收；即使旧 clicked 已排队或直接调用，也不可重新打开保存窗。
        QVERIFY(QMetaObject::invokeMethod(save, "clicked", Qt::QueuedConnection, Q_ARG(bool, false)));
        QCoreApplication::sendPostedEvents(save, QEvent::MetaCall);
        log->exportLog();
        QVERIFY(window.findChildren<QFileDialog*>("exportLogDialog").isEmpty());
        if (checking)
        {
            QVERIFY(window.controller()->busy());
            backend->finish();
        }
        QTRY_VERIFY(!window.isVisible());
        QVERIFY(!window.controller()->busy());
        QVERIFY(!backend->busy());
        if (checking)
            QTRY_VERIFY(log->toPlainText().contains(pending));
        QVERIFY(!save->isEnabled());
        QVERIFY(window.findChildren<QFileDialog*>("exportLogDialog").isEmpty());
        QVERIFY(!QFile::exists(chosen));
        QVERIFY(!feedback->isVisible());
        QCOMPARE(focusRestores, 0);
    }

    void exportNestedDialogClose_data()
    {
        QTest::addColumn<bool>("checking");
        QTest::addColumn<bool>("staleDirectory");
        QTest::addColumn<bool>("clearInsidePrompt");
        QTest::addColumn<bool>("closeAfterNo");
        QTest::newRow("terminal-overwrite") << false << false << false << false;
        QTest::newRow("checking-overwrite") << true << false << false << false;
        QTest::newRow("checking-overwrite-early-clear") << true << false << true << false;
        QTest::newRow("terminal-stale-directory") << false << true << false << false;
        QTest::newRow("checking-stale-directory") << true << true << false << false;
        QTest::newRow("checking-overwrite-child-finished") << true << false << false << true;
    }

    void exportNestedDialogClose()
    {
        QFETCH(bool, checking);
        QFETCH(bool, staleDirectory);
        QFETCH(bool, clearInsidePrompt);
        QFETCH(bool, closeAfterNo);
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        QFile sentinel(directory.filePath("sentinel.txt"));
        const QByteArray original("existing simulated log\n");
        QVERIFY(sentinel.open(QIODevice::WriteOnly));
        QCOMPARE(sentinel.write(original), qint64(original.size()));
        sentinel.close();
        const auto chosen = sentinel.fileName();
        auto* backend = new ExportTestBackend;
        int focusRestores = 0;
        MainWindow window(backend);
        window.show();
        window.activateWindow();
        window.controller()->refresh();
        if (!checking)
            backend->finish();
        QCOMPARE(window.controller()->state(), checking ? DriverController::State::Checking : DriverController::State::Blocked);
        auto* log = static_cast<LogView*>(window.findChild<QPlainTextEdit*>("logView"));
        auto* save = window.findChild<QPushButton*>("exportLogButton");
        auto* feedback = window.findChild<QLabel*>("exportFeedbackLabel");
        QVERIFY(log && save && feedback);
        QTRY_VERIFY(save->isEnabled());
        save->setFocus();
        QTRY_VERIFY(save->hasFocus());
        QTest::keyClick(save, Qt::Key_Space);
        QPointer<QFileDialog> dialog(window.findChild<QFileDialog*>("exportLogDialog"));
        QVERIFY(dialog && dialog->isVisible());
        dialog->selectFile(chosen);
        QCOMPARE(dialog->selectedFiles(), QStringList{chosen});
        QComboBox* historyCombo = nullptr;
        const auto missing = directory.filePath("recently-removed");
        if (staleDirectory)
        {
            // 保持 AcceptSave/AnyFile；实际历史目录在选择期间消失，触发 Qt 自己的错误提示。
            QVERIFY(QDir().mkpath(missing));
            dialog->setHistory({missing});
            for (auto* combo : dialog->findChildren<QComboBox*>())
                if (combo->currentText() == directory.path())
                {
                    QVERIFY(!historyCombo);
                    historyCombo = combo;
                }
            QVERIFY(historyCombo);
            historyCombo->showPopup();
            const int index = historyCombo->findText(missing);
            historyCombo->hidePopup();
            QVERIFY(index >= 0);
            historyCombo->setCurrentIndex(index);
            QVERIFY(QDir().rmdir(missing));
        }
        QSignalSpy finished(dialog.data(), &QDialog::finished);
        QSignalSpy selected(dialog.data(), &QFileDialog::fileSelected);
        connect(qApp, &QApplication::focusChanged, &window, [&](QWidget*, QWidget* now) {
            if (now == save)
                ++focusRestores;
        });

        QPointer<QMessageBox> prompt;
        int finishedInsidePrompt = -1;
        bool sawPrompt = false, correctButtons = false, singleDialog = false;
        bool parentIntact = false, promptDismissed = false, closeAccepted = false, mainVisible = false;
        QTimer timer;
        int attempts = 0;
        timer.setInterval(10);
        connect(&timer, &QTimer::timeout, &window, [&] {
            auto* modal = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            auto* box = qobject_cast<QMessageBox*>(modal);
            if (box && dialog && box->parentWidget() == dialog && box->isVisible())
            {
                timer.stop();
                prompt = box;
                sawPrompt = true;
                correctButtons = box->standardButtons() == (staleDirectory ? QMessageBox::StandardButtons(QMessageBox::Ok)
                    : QMessageBox::StandardButtons(QMessageBox::Yes | QMessageBox::No));
                correctButtons &= box->text().contains(staleDirectory ? missing : QFileInfo(chosen).fileName());
                log->exportLog();
                singleDialog = window.findChildren<QFileDialog*>("exportLogDialog").size() == 1
                    && QApplication::activeModalWidget() == box && !save->isEnabled();
                qInfo() << "real nested QFileDialog message box" << box->standardButtons();
                const auto requestClose = [&] {
                    closeAccepted = window.close();
                    finishedInsidePrompt = finished.count();
                    parentIntact = dialog && dialog->isVisible();
                    mainVisible = window.isVisible();
                    promptDismissed = prompt && !prompt->isVisible();
                    if (clearInsidePrompt)
                        backend->finish();
                };
                if (closeAfterNo)
                {
                    // finished 在 exec 退栈之前发出，此时 activeModalWidget 已经回到父窗。
                    connect(box, &QDialog::finished, &window, requestClose);
                    box->button(QMessageBox::No)->click();
                }
                else
                    requestClose();
                // RED 下也先结束子循环，不给仍在 Qt 调用栈上的父窗处理 deferred delete 的机会。
                if (prompt && prompt->isVisible())
                    prompt->reject();
            }
            else if (++attempts >= 100)
            {
                timer.stop();
                if (modal && dialog && modal->parentWidget() == dialog)
                    modal->reject();
            }
        });
        timer.start();
        const bool invoked = staleDirectory
            ? QMetaObject::invokeMethod(historyCombo, "activated", Qt::DirectConnection, Q_ARG(QString, missing))
            : QMetaObject::invokeMethod(dialog.data(), "accept");
        timer.stop();
        QVERIFY(invoked);
        QVERIFY2(sawPrompt && correctButtons, "QFileDialog must enter its actual overwrite or missing-directory QMessageBox");
        QVERIFY(singleDialog);
        QCOMPARE(finishedInsidePrompt, 0);
        QVERIFY2(parentIntact, "the parent selector must survive and remain open until its accept stack unwinds");
        QVERIFY(!closeAccepted && mainVisible);
        QVERIFY(promptDismissed && prompt.isNull());
        QTRY_VERIFY_WITH_TIMEOUT(dialog.isNull(), 1000);
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.first().first().toInt(), int(QDialog::Rejected));
        QCOMPARE(selected.count(), 0);
        QCOMPARE(backend->cancels, checking ? 1 : 0);
        QVERIFY(!save->isEnabled() && !save->hasFocus());
        QVERIFY(!feedback->isVisible());
        QCOMPARE(focusRestores, 0);
        if (checking && !clearInsidePrompt)
            QVERIFY(window.isVisible() && window.controller()->busy() && backend->busy());
        QVERIFY(QMetaObject::invokeMethod(save, "clicked", Qt::QueuedConnection, Q_ARG(bool, false)));
        QCoreApplication::sendPostedEvents(save, QEvent::MetaCall);
        log->exportLog();
        QVERIFY(window.findChildren<QFileDialog*>("exportLogDialog").isEmpty());
        if (checking && !clearInsidePrompt)
            backend->finish();
        QTRY_VERIFY(!window.isVisible());
        QVERIFY(!window.controller()->busy() && !backend->busy());
        QVERIFY(!save->isEnabled() && !save->hasFocus());
        QVERIFY(!feedback->isVisible());
        QCOMPARE(focusRestores, 0);
        QVERIFY(sentinel.open(QIODevice::ReadOnly));
        QCOMPARE(sentinel.readAll(), original);
        if (staleDirectory)
            QVERIFY(!QFile::exists(missing));
    }

    void longExportFeedback_data()
    {
        QTest::addColumn<QSize>("size");
        QTest::addColumn<bool>("failCommit");
        QTest::newRow("800x560-success") << QSize(800, 560) << false;
        QTest::newRow("800x560-failure") << QSize(800, 560) << true;
        QTest::newRow("1000x680-success") << QSize(1000, 680) << false;
        QTest::newRow("1000x680-failure") << QSize(1000, 680) << true;
    }

    void longExportFeedback()
    {
        QFETCH(QSize, size);
        QFETCH(bool, failCommit);
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        QString parent = directory.path();
        for (int i = 0; i < 4; ++i)
            parent += '/' + QStringLiteral("长路径 导出目录").repeated(5) + QString::number(i);
        QVERIFY(QDir().mkpath(parent));
        const QString output = parent + QStringLiteral("/检测 日志.txt");
        QVERIFY(!QFile::exists(output));
        // 合法可写路径先实证，不能让选择器拒绝目标来冒充 commit 失败。
        QFile writableProbe(output);
        QVERIFY(writableProbe.open(QIODevice::WriteOnly));
        QCOMPARE(writableProbe.write("fixture"), qint64(7));
        writableProbe.close();
        QVERIFY(writableProbe.remove());
        MainWindow window(new FakeBackend(FakeBackend::Scenario::Blocked));
        window.resize(size);
        window.show();
        window.activateWindow();
        window.controller()->refresh();
        QTRY_COMPARE(window.controller()->state(), DriverController::State::Blocked);
        QCOMPARE(window.size(), size);
        auto* log = static_cast<LogView*>(window.findChild<QPlainTextEdit*>("logView"));
        auto* save = window.findChild<QPushButton*>("exportLogButton");
        auto* feedback = window.findChild<QLabel*>("exportFeedbackLabel");
        auto* scroll = window.findChild<QScrollArea*>("driverContentScrollArea");
        QVERIFY(log && save && feedback && scroll);
        QTRY_VERIFY(save->isEnabled());
        const QByteArray snapshot = log->toPlainText().toUtf8();
        QVERIFY(!snapshot.isEmpty());
        save->setFocus();
        QTRY_VERIFY(save->hasFocus());
        QTest::keyClick(save, Qt::Key_Space);
        QPointer<QFileDialog> dialog(window.findChild<QFileDialog*>("exportLogDialog"));
        QVERIFY(dialog && dialog->isVisible());
        dialog->selectFile(output);
        QSignalSpy selected(dialog.data(), &QFileDialog::fileSelected);
        if (failCommit)
            log->failNextCommitForTest();
        QVERIFY(QMetaObject::invokeMethod(dialog.data(), "accept"));
        QTRY_VERIFY(dialog.isNull());
        QCOMPARE(selected.count(), 1);
        QCOMPARE(selected.first().first().toString(), output);
        QVERIFY(feedback->isVisible());
        QVERIFY(feedback->wordWrap());
        QCOMPARE(feedback->textFormat(), Qt::PlainText);
        const QString text = feedback->text();
        if (failCommit)
        {
            const auto prefix = QStringLiteral("日志导出失败：");
            const auto suffix = QStringLiteral("。请选择可写入的位置后重试。");
            QVERIFY(text.startsWith(prefix) && text.endsWith(suffix));
            QVERIFY(text.size() > prefix.size() + suffix.size());
            QVERIFY(!text.contains(QStringLiteral("日志已导出")));
            QVERIFY(!QFile::exists(output));
        }
        else
        {
            QCOMPARE(text, QStringLiteral("日志已导出：") + output);
            QFile file(output);
            QVERIFY(file.open(QIODevice::ReadOnly));
            QCOMPARE(file.readAll(), snapshot);
        }
        QCOMPARE(log->toPlainText().toUtf8(), snapshot);
        auto* access = QAccessible::queryAccessibleInterface(feedback);
        QVERIFY(access && access->isValid() && !access->state().invisible);
        QCOMPARE(access->text(QAccessible::Name), text);
        QCOMPARE(access->text(QAccessible::Description), QStringLiteral("导出结果"));
        QTRY_VERIFY(save->hasFocus());
        QVERIFY(QAccessible::queryAccessibleInterface(save)->state().focused);
        QTRY_VERIFY_WITH_TIMEOUT(feedback->width() > 0 && feedback->height() >= feedback->heightForWidth(feedback->width()), 1000);
        if (!failCommit)
            QVERIFY(QFontMetricsF(feedback->font(), feedback).horizontalAdvance(text) > feedback->contentsRect().width());
        QCOMPARE(scroll->horizontalScrollBar()->maximum(), 0);
        const auto fullyVisible = [&] {
            if (!window.rect().contains(QRect(feedback->mapTo(&window, QPoint()), feedback->size())))
                return false;
            if (scroll->viewport()->isAncestorOf(feedback)
                && !scroll->viewport()->rect().contains(QRect(feedback->mapTo(scroll->viewport(), QPoint()), feedback->size())))
                return false;
            return QRegion(feedback->rect()).subtracted(feedback->visibleRegion()).isEmpty();
        };
        auto* bar = scroll->verticalScrollBar();
        qInfo() << "actual export feedback (offscreen)" << size << "commit failure fixture" << failCommit
                << "text units" << text.size() << "label" << feedback->size()
                << "required height" << feedback->heightForWidth(feedback->width())
                << "viewport" << scroll->viewport()->size() << "initial scroll" << bar->value() << bar->maximum();
        // 使用真实滚轮事件阅读正文，而不是直接改滚动条的 value 或调用 ensureVisible。
        if (!fullyVisible())
        {
            QVERIFY(scroll->viewport()->isAncestorOf(feedback) && bar->isVisible());
            const int before = bar->value();
            for (int step = 0; step < 100 && !fullyVisible(); ++step)
            {
                const int delta = feedback->mapTo(scroll->viewport(), QPoint()).y() < 0 ? 120 : -120;
                const QPoint pos = bar->rect().center();
                QWheelEvent wheel(QPointF(pos), QPointF(bar->mapToGlobal(pos)), QPoint(), QPoint(0, delta),
                                  Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
                QApplication::sendEvent(bar, &wheel);
                QCoreApplication::processEvents();
            }
            QVERIFY(bar->value() != before);
        }
        QVERIFY2(fullyVisible(), "the complete feedback, including its last wrapped line, must be inside the visible widget area");
        qInfo() << "actual feedback visible region" << feedback->visibleRegion().boundingRect()
                << "final scroll" << bar->value();
        QVERIFY(save->isEnabled() && save->hasFocus());
        QVERIFY(QAccessible::queryAccessibleInterface(save)->state().focused);
        auto* refresh = window.findChild<QPushButton*>("refreshButton");
        QVERIFY(refresh && refresh->isEnabled());
        QTest::keyClick(save, Qt::Key_Tab);
        QVERIFY(refresh->hasFocus());
        QTest::keyClick(refresh, Qt::Key_Backtab);
        QVERIFY(save->hasFocus());
        QTRY_VERIFY(QRegion(save->rect()).subtracted(save->visibleRegion()).isEmpty());
        // 失败必须发生在实际保存链路；同一个合法路径不注入失败后可成功重试。
        if (failCommit)
        {
            QTest::keyClick(save, Qt::Key_Space);
            dialog = window.findChild<QFileDialog*>("exportLogDialog");
            QVERIFY(dialog && dialog->isVisible());
            dialog->selectFile(output);
            QVERIFY(QMetaObject::invokeMethod(dialog.data(), "accept"));
            QTRY_VERIFY(dialog.isNull());
            QFile file(output);
            QVERIFY(file.open(QIODevice::ReadOnly));
            QCOMPARE(file.readAll(), snapshot);
            QCOMPARE(feedback->text(), QStringLiteral("日志已导出：") + output);
            QTRY_VERIFY(save->hasFocus());
        }
    }

    void realDefaultAutoDetection()
    {
        auto window = createDefaultWindow({"gpu-maintenance-tool"});
        QVERIFY(window);
        auto* controller = window->controller();
        QVERIFY(controller->findChild<DriverBackend*>());
        QSignalSpy resultSpy(controller, &DriverController::resultChanged);
        QTRY_COMPARE_WITH_TIMEOUT(controller->state(), DriverController::State::Blocked, 12000);
        QCOMPARE(resultSpy.count(), 1);
        const auto os = independentOs();
        const auto cpu = independentQuery("/usr/bin/uname", "-m");
        const auto deb = independentQuery("/usr/bin/dpkg", "--print-architecture");
        QVERIFY(!os.value("PRETTY_NAME").isEmpty());
        QVERIFY(!os.value("VERSION_ID").isEmpty());
        QVERIFY(!cpu.isEmpty());
        QVERIFY(!deb.isEmpty());
        const auto result = controller->current();
        QCOMPARE(result.source, Source::Real);
        QCOMPARE(result.taskId, quint64(1));
        QCOMPARE(result.os.name, os.value("PRETTY_NAME"));
        QCOMPARE(result.os.version, os.value("VERSION_ID"));
        QCOMPARE(result.cpuRaw, cpu);
        QCOMPARE(result.deb, deb);
        QVERIFY(result.errors.isEmpty());
        QVERIFY(result.firstTarget);
        QCOMPARE(window->findChild<QLabel*>("osNameLabel")->text(), os.value("PRETTY_NAME"));
        QCOMPARE(window->findChild<QLabel*>("osVersionLabel")->text(), os.value("VERSION_ID"));
        QCOMPARE(window->findChild<QLabel*>("cpuArchLabel")->text(), cpu);
        QCOMPARE(window->findChild<QLabel*>("taskStatusLabel")->text(), QStringLiteral("无法安装"));
        QVERIFY(window->findChild<QLabel*>("taskStatusLabel")->isVisible());
        QVERIFY(!window->findChild<QPushButton*>("installButton")->isEnabled());
        QVERIFY(window->findChild<QPushButton*>("planDetailsButton")->isEnabled());
        const auto actual = window->findChild<QLabel*>("debArchLabel")->text();
        const auto message = QStringLiteral("DEB widget binding: expected=%1; actual=%2").arg(deb, actual);
        QVERIFY2(actual == deb, qPrintable(message));
    }

    void refreshInvalidatesAndRetainsLog()
    {
        auto window = createDefaultWindow({"gpu-maintenance-tool"});
        QVERIFY(window);
        auto* controller = window->controller();
        QTRY_COMPARE_WITH_TIMEOUT(controller->state(), DriverController::State::Blocked, 12000);
        auto* log = window->findChild<QPlainTextEdit*>("logView");
        const QString first = log->toPlainText();
        QVERIFY(first.contains("task_id=1"));
        auto* refresh = window->findChild<QPushButton*>("refreshButton");
        QTest::mouseClick(refresh, Qt::LeftButton);
        QCOMPARE(controller->state(), DriverController::State::Checking);
        QCOMPARE(controller->taskId(), quint64(2));
        for (const auto* name : {"osNameLabel", "osVersionLabel", "cpuArchLabel", "debArchLabel"})
            QCOMPARE(window->findChild<QLabel*>(name)->text(), QStringLiteral("检测中"));
        QVERIFY(controller->current().deb.isEmpty());
        QVERIFY(!refresh->isEnabled());
        QVERIFY(!window->findChild<QPushButton*>("planDetailsButton")->isEnabled());
        QVERIFY(!window->findChild<QPushButton*>("installButton")->isEnabled());
        controller->refresh();
        QTest::mouseClick(refresh, Qt::LeftButton);
        QCOMPARE(controller->taskId(), quint64(2));
        QTRY_COMPARE_WITH_TIMEOUT(controller->state(), DriverController::State::Blocked, 12000);
        QVERIFY(log->toPlainText().startsWith(first));
        QVERIFY(log->toPlainText().contains("task_id=2"));
        QVERIFY(log->isReadOnly());
        QVERIFY(log->toPlainText().size() <= 512 * 1024);
        QVERIFY(log->document()->blockCount() <= 5000);
        QVERIFY(refresh->isEnabled());
        QCOMPARE(window->findChild<QLabel*>("debArchLabel")->text(), controller->current().deb);
    }

    void installNeverEnabled()
    {
        auto window = createDefaultWindow({"gpu-maintenance-tool"});
        QVERIFY(window);
        auto* install = window->findChild<QPushButton*>("installButton");
        QVERIFY(install->isVisible());
        QVERIFY(!install->isEnabled());
        auto* controller = window->controller();
        QCOMPARE(controller->state(), DriverController::State::Idle);
        qRegisterMetaType<DriverController::State>("State");
        QSignalSpy changes(controller, &DriverController::stateChanged);
        QVERIFY(changes.isValid());
        QTRY_COMPARE_WITH_TIMEOUT(controller->state(), DriverController::State::Blocked, 12000);
        QCOMPARE(changes.count(), 2);
        QCOMPARE(changes.at(0).at(0).toULongLong(), quint64(1));
        QCOMPARE(changes.at(0).at(1).value<DriverController::State>(), DriverController::State::Checking);
        QCOMPARE(changes.at(1).at(0).toULongLong(), quint64(1));
        QCOMPARE(changes.at(1).at(1).value<DriverController::State>(), DriverController::State::Blocked);
        QVERIFY(!install->isEnabled());
        QVERIFY(window->findChild<QPushButton*>("planDetailsButton")->isEnabled());
        for (const auto* name : {"currentVersionLabel", "targetVersionLabel", "packageStatusLabel"})
            QCOMPARE(window->findChild<QLabel*>(name)->text(), QStringLiteral("待预检"));
        QCOMPARE(window->findChild<QLabel*>("gpuStatusLabel")->text(), QStringLiteral("未知（本阶段不验证真实 GPU）"));
        QCOMPARE(window->findChild<QLabel*>("blockingReasonLabel")->text().trimmed(), QStringLiteral("驱动包缺失、不唯一或不可读；期望文件：kylin/JM9_1.7.4-driver-kos-desktop-release-x86_64.zip。请核对发布目录后重新检测。"));
        QCOMPARE(controller->current().preflight.value("code").toString(), QString("resource"));
        QVERIFY(controller->current().packages.isEmpty());
        QVERIFY(!createDefaultWindow({"gpu-maintenance-tool", "--bad-option"}));
        QVERIFY(!createDefaultWindow({"gpu-maintenance-tool", "--test-size", "800x560"}));
    }

    void realResourceMatchGui()
    {
        const auto root = qEnvironmentVariable("GPU_PHASE2_REAL_ASSETS");
        QVERIFY(!root.isEmpty());
        MainWindow window(new DriverBackend(root + "/default"));
        window.show();
        auto* controller = window.controller();
        auto* details = window.findChild<QPushButton*>("planDetailsButton");
        auto* install = window.findChild<QPushButton*>("installButton");
        QVERIFY(details && install);
        controller->refresh();
        QTRY_VERIFY_WITH_TIMEOUT(controller->state() == DriverController::State::Blocked
            || controller->state() == DriverController::State::UpToDate, 140000);
        QCOMPARE(controller->current().packages.size(), 3);
        QVERIFY(!controller->current().planValid);
        QCOMPARE(controller->current().preflight.value("trust").toString(), QString("unverified"));
        QVERIFY(details->isEnabled());
        QVERIFY(!install->isEnabled());
        QVERIFY(window.findChild<QLabel*>("packageStatusLabel")->text().contains(QStringLiteral("来源未验证")));
        auto* components = window.findChild<QTableWidget*>("componentTable");
        QVERIFY(components);
        QCOMPARE(components->rowCount(), 3);
        QCOMPARE(components->columnCount(), 4);
        QVERIFY(!window.findChild<QPlainTextEdit*>("logView")->isVisible());
        details->click();
        auto* table = window.findChild<QTableWidget*>("packageTable");
        QVERIFY(table);
        const auto* diagnostic = window.findChild<QPlainTextEdit*>("diagnosticDetailsText");
        QVERIFY(diagnostic && diagnostic->isReadOnly());
        for (const auto& text : {QStringLiteral("包管理锁："), QStringLiteral("磁盘空间："), QStringLiteral("依赖："), QStringLiteral("ZIP 完整性："), QStringLiteral("包 SHA-256"), QStringLiteral("来源真实性：未验证（完整性校验不代表来源认证）")})
            QVERIFY2(diagnostic->toPlainText().contains(text), qPrintable(text));
        const auto* reason = window.findChild<QLabel*>("detailsReasonLabel");
        QVERIFY(reason && reason->text().contains(QStringLiteral("锁")));
        const auto previewRc = controller->current().preflight.value("previewRc").toInt(-1);
        QVERIFY(previewRc == 0 || previewRc == 1 || previewRc == 21);
        QVERIFY(reason->text().contains(previewRc == 21 ? QStringLiteral("无需安装") : QStringLiteral("APT")));
        QCOMPARE(controller->state(), previewRc == 21 ? DriverController::State::UpToDate : DriverController::State::Blocked);
        if (previewRc == 21)
        {
            QCOMPARE(window.findChild<QLabel*>("taskStatusLabel")->text(), QStringLiteral("驱动版本一致，无需安装"));
            QCOMPARE(install->accessibleDescription(), QStringLiteral("版本一致，无需安装"));
            for (const auto& row : controller->current().packages)
            {
                QCOMPARE(row.current, row.target);
                QCOMPARE(row.action, QString("unchanged"));
            }
        }
        auto* preview = window.findChild<QPlainTextEdit*>("aptPreviewText");
        if (previewRc == 0)
        {
            QVERIFY(preview && preview->isReadOnly());
            QCOMPARE(preview->toPlainText(), controller->current().preflight.value("preview").toString());
            QVERIFY(preview->toPlainText().contains(QStringLiteral("APT 完整安装计划")));
        }
        else QVERIFY(!preview);
        QCOMPARE(table->rowCount(), 3);
        QCOMPARE(table->columnCount(), 5);
        for (int i = 0; i < 3; ++i)
        {
            const auto& row = controller->current().packages.at(i);
            QCOMPARE(table->item(i, 0)->text(), row.name);
            QCOMPARE(components->item(i, 0)->text(), row.name);
            QCOMPARE(components->item(i, 1)->text(), table->item(i, 1)->text());
            QCOMPARE(components->item(i, 2)->text(), row.target);
            QCOMPARE(components->item(i, 3)->text(), row.action == "unchanged" ? QStringLiteral("一致") : table->item(i, 4)->text());
            QCOMPARE(table->item(i, 2)->text(), row.target);
            QCOMPARE(table->item(i, 3)->text(), row.architecture);
        }
        window.findChild<QPushButton*>("closeDetailsButton")->click();
        QVERIFY(!install->isEnabled());
        auto* toggle = window.findChild<QPushButton*>("logToggleButton");
        auto* log = window.findChild<QPlainTextEdit*>("logView");
        const auto retained = log->toPlainText();
        auto* summary = window.findChild<QPlainTextEdit*>("logSummaryView");
        toggle->click();
        QVERIFY(summary->isVisible() && !log->isVisible());
        auto* fullToggle = window.findChild<QPushButton*>("fullLogToggleButton");
        fullToggle->click();
        QVERIFY(log->isVisible() && !summary->isVisible());
        toggle->click();
        QVERIFY(!log->isVisible() && !summary->isVisible());
        QCOMPARE(log->toPlainText(), retained);
    }

    void isolatedInstallerLifecycle()
    {
        using State = DriverController::State;
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QString script = temp.filePath("fake-install.sh");
        for (const QString& mode : {QString("cancel"), QString("success"), QString("unknown"), QString("denied"), QString("unchanged"), QString("early-cancel"), QString("missing-plan"), QString("changed"), QString("low-space"), QString("busy-lock"), QString("unknown-condition"), QString("late-low-space"), QString("late-busy-lock"), QString("late-unknown-condition"), QString("long-plan"), QString("oversize-plan"), QString("invalid-plan"), QString("failed-after-success"), QString("component-mismatch"), QString("auth-failure")})
        {
            QFile fixture(script);
            QVERIFY(fixture.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QByteArray body = "printf 'FAKE APT plan\\n' >&2\n";
            QByteArray plan = "FAKE complete plan\ncomponent 1.0 -> 2.0\nlast risk";
            if (mode == "long-plan")
                plan = QByteArray("FAKE package detail 1.0 -> 2.0\n").repeated(3500) + "last risk";
            if (mode == "oversize-plan") plan = QByteArray(131073, 'A');
            if (mode == "invalid-plan") plan = QByteArray("FAKE\x1b[31m");
            if (mode == "denied") body += "exit 126\n";
            else if (mode == "auth-failure") body += "exit 1\n";
            else if (mode == "unchanged") body += "exit 21\n";
            else
            {
                if (mode == "early-cancel") body += "sleep 0.3\n";
                if (mode != "missing-plan")
                    body += "printf 'GPU_GUI_PLAN_V1 " + plan.toBase64() + "\\n'\n";
                body += "printf 'GPU_GUI_CONFIRM_V1\\n'\nread -r reply || exit 15\n"
                        "test \"$reply\" = y || exit 15\n";
                if (mode == "changed") body += "exit 18\n";
                if (mode == "low-space") body += "exit 12\n";
                if (mode == "busy-lock") body += "exit 13\n";
                if (mode == "unknown-condition") body += "exit 19\n";
                body += "printf 'GPU_GUI_INSTALLING_V1\\n'\n"
                        "printf 'FAKE package verification\\n' >&2\nsleep 0.3\n";
                if (mode == "late-low-space") body += "exit 12\n";
                if (mode == "late-busy-lock") body += "exit 13\n";
                if (mode == "late-unknown-condition") body += "exit 19\n";
                if (mode == "component-mismatch") body += "printf 'FAKE component version mismatch\\n' >&2\nexit 1\n";
                if (mode == "success" || mode == "failed-after-success") body += "printf 'GPU_GUI_SUCCESS_V1\\n'\n";
                if (mode == "failed-after-success") body += "exit 1\n";
            }
            QCOMPARE(fixture.write(body), qint64(body.size()));
            fixture.close();
            MainWindow window(new InstallTestBackend(script));
            window.show();
            auto* controller = window.controller();
            auto* install = window.findChild<QPushButton*>("installButton");
            controller->refresh();
            QCOMPARE(controller->state(), State::Ready);
            QVERIFY(install->isEnabled());
            QVERIFY(!window.findChild<QPlainTextEdit*>("logSummaryView")->isVisible());
            install->click();
            QVERIFY(window.findChild<QPlainTextEdit*>("logSummaryView")->isVisible());
            if (mode == "denied" || mode == "auth-failure" || mode == "unchanged")
            {
                const auto expected = mode == "denied" ? State::InstallCancelled : mode == "auth-failure" ? State::InstallFailed : State::NoChanges;
                QTRY_COMPARE(controller->state(), expected);
                if (mode == "unchanged")
                {
                    QVERIFY(controller->current().packages.isEmpty());
                    QCOMPARE(controller->current().currentVersion, QStringLiteral("待重新检测"));
                }
                auto* log = window.findChild<QPlainTextEdit*>("logView");
                const auto resultText = mode == "denied" ? QStringLiteral("已取消，未执行安装")
                    : mode == "auth-failure" ? QStringLiteral("授权或预检失败")
                    : QStringLiteral("软件包版本一致，无需安装；请重新检测");
                QTRY_VERIFY(log->toPlainText().contains(resultText));
                if (mode != "unchanged")
                {
                    controller->refresh();
                    QCOMPARE(controller->state(), State::Ready);
                    QVERIFY(install->isEnabled());
                    install->click();
                    QTRY_COMPARE(controller->state(), expected);
                    QVERIFY(!controller->busy());
                }
                continue;
            }
            if (mode == "early-cancel")
            {
                QCOMPARE(controller->state(), State::PreparingInstall);
                QVERIFY(window.findChild<QPushButton*>("cancelInstallButton")->isVisible());
                window.findChild<QPushButton*>("cancelInstallButton")->click();
                QVERIFY(!controller->canCancelInstall());
                QTRY_COMPARE(controller->state(), State::InstallCancelled);
                QVERIFY(!window.findChild<QPushButton*>("confirmInstallButton")->isVisible());
                QVERIFY(!controller->busy());
                controller->refresh();
                QCOMPARE(controller->state(), State::Ready);
                QVERIFY(install->isEnabled());
                install->click();
                QTRY_COMPARE(controller->state(), State::ConfirmingInstall);
                controller->cancel();
                QTRY_COMPARE(controller->state(), State::InstallCancelled);
                continue;
            }
            if (mode == "missing-plan" || mode == "oversize-plan" || mode == "invalid-plan")
            {
                QTRY_COMPARE(controller->state(), State::InstallUnknown);
                QVERIFY(!window.findChild<QPushButton*>("confirmInstallButton")->isVisible());
                continue;
            }
            QTRY_COMPARE(controller->state(), State::ConfirmingInstall);
            QVERIFY(!install->isEnabled());
            window.findChild<QPushButton*>("confirmInstallButton")->click();
            auto* confirmation = window.findChild<QPlainTextEdit*>("installConfirmationPlan");
            QVERIFY(confirmation && confirmation->isVisible() && confirmation->isReadOnly());
            QCOMPARE(confirmation->toPlainText(), QString::fromUtf8(plan));
            if (mode == "long-plan")
            {
                confirmation->moveCursor(QTextCursor::End);
                QCOMPARE(confirmation->textCursor().block().text(), QString("last risk"));
                window.findChild<QPushButton*>("cancelPlanButton")->click();
                QTRY_COMPARE(controller->state(), State::InstallCancelled);
                continue;
            }
            auto* log = window.findChild<QPlainTextEdit*>("logView");
            QTRY_VERIFY(log->toPlainText().contains("FAKE APT plan"));
            controller->refresh();
            controller->prepareInstall();
            QCOMPARE(controller->taskId(), quint64(2));
            QVERIFY(!window.close());
            if (mode == "cancel")
            {
                window.findChild<QPushButton*>("cancelPlanButton")->click();
                QTRY_COMPARE(controller->state(), State::InstallCancelled);
                QVERIFY(!log->toPlainText().contains("FAKE package verification"));
            }
            else
            {
                window.findChild<QPushButton*>("approvePlanButton")->click();
                QCOMPARE(controller->state(), State::RecheckingInstall);
                if (mode == "changed" || mode == "low-space" || mode == "busy-lock" || mode == "unknown-condition")
                {
                    const auto expected = mode == "changed" ? State::PlanChanged : mode == "low-space" ? State::InstallSpaceInsufficient
                        : mode == "busy-lock" ? State::InstallBusy : State::InstallConditionsUnknown;
                    QTRY_COMPARE(controller->state(), expected);
                    QVERIFY(install->accessibleDescription().contains(QStringLiteral("未执行安装")));
                    if (mode == "low-space") QVERIFY(install->accessibleDescription().contains(QStringLiteral("磁盘空间不足")));
                    if (mode == "busy-lock") QVERIFY(install->accessibleDescription().contains(QStringLiteral("包管理器繁忙")));
                    QVERIFY(!log->toPlainText().contains("FAKE package verification"));
                    continue;
                }
                controller->cancel();
                QVERIFY(!window.close());
                window.findChild<QPushButton*>("logToggleButton")->setChecked(false);
                QTRY_COMPARE(controller->state(), mode == "success" ? State::InstallSucceeded : State::InstallUnknown);
                QTRY_VERIFY(log->toPlainText().contains("FAKE package verification"));
                auto* components = window.findChild<QTableWidget*>("componentTable");
                QVERIFY(components && components->rowCount() == 1);
                if (mode == "success")
                {
                    QCOMPARE(controller->current().packages.first().current, QString("2.0"));
                    QCOMPARE(components->item(0, 1)->text(), QString("2.0"));
                    QCOMPARE(components->item(0, 3)->text(), QStringLiteral("一致"));
                }
                else
                {
                    QVERIFY(window.findChild<QPlainTextEdit*>("logSummaryView")->isVisible());
                    QVERIFY(window.findChild<QLabel*>("statusHintLabel")->text().contains(QStringLiteral("安装前检测结果")));
                    QCOMPARE(components->item(0, 1)->text(), QString("1.0"));
                    QVERIFY(!log->toPlainText().contains(QStringLiteral("软件包安装验证成功")));
                    QTRY_VERIFY(log->toPlainText().contains(QStringLiteral("可能部分完成")));
                    QCOMPARE(controller->current().packages.first().current, QString("1.0"));
                    if (mode == "component-mismatch")
                        QTRY_VERIFY(log->toPlainText().contains("FAKE component version mismatch"));
                    controller->refresh();
                    QCOMPARE(controller->state(), State::Blocked);
                    QVERIFY(!controller->canPrepareInstall());
                    QVERIFY(!install->isEnabled());
                }
            }
            QVERIFY(!controller->busy());
            QVERIFY(!install->isEnabled());
        }
    }

    void fakeArgumentPolicy()
    {
        auto real = createDefaultWindow({"gpu-maintenance-tool"});
        QVERIFY(real);
        QVERIFY(real->controller()->findChild<DriverBackend*>());
        QCOMPARE(real->controller()->current().source, Source::Real);
        for (const QStringList& args : {QStringList{"--fake-scenario"},
                 QStringList{"--fake-scenario", "unknown"}, QStringList{"--fake-scenario", "Ready"},
                 QStringList{"--fake-scenario=ready"}, QStringList{"--fake-scenario", "ready", "extra"},
                 QStringList{"--fake-scenario", "ready", "--fake-scenario", "mixed"},
                 QStringList{"--test-open-details"}, QStringList{"--desktop-test", "--fake-scenario", "ready"},
                 QStringList{"--desktop-test", "--test-open-details"},
                 QStringList{"--fake-scenario", "mixed", "--test-open-details"},
                 QStringList{"--fake-scenario", "ready", "--desktop-test", "--test-open-details"},
                 QStringList{"--fake-scenario", "blocked", "--desktop-test", "--test-open-details"},
                 QStringList{"--test-log-stress"}, QStringList{"--desktop-test", "--test-log-stress"},
                 QStringList{"--fake-scenario", "mixed", "--test-log-stress"},
                 QStringList{"--fake-scenario", "ready", "--desktop-test", "--test-log-stress"},
                 QStringList{"--fake-scenario", "blocked", "--desktop-test", "--test-log-stress"},
                 QStringList{"--desktop-test", "--fake-scenario", "ready", "--test-log-stress"},
                 QStringList{"--fake-scenario", "mixed", "--desktop-test", "--test-log-stress", "--test-open-details"}})
        {
            QStringList command{"gpu-maintenance-tool"};
            command << args;
            QVERIFY(!createDefaultWindow(command));
            QProcess process;
            process.start(QCoreApplication::applicationDirPath() + "/gpu-maintenance-tool", args);
            QVERIFY(process.waitForFinished(5000));
            QCOMPARE(process.exitStatus(), QProcess::NormalExit);
            QCOMPARE(process.exitCode(), 2);
        }
        QTRY_COMPARE_WITH_TIMEOUT(real->controller()->state(), DriverController::State::Blocked, 12000);
        QVERIFY(!real->controller()->findChild<FakeBackend*>());
        for (const auto* scenario : {"ready", "blocked", "mixed"})
        {
            auto window = createDefaultWindow({"gpu-maintenance-tool", "--fake-scenario", scenario});
            QVERIFY2(window, scenario);
            QVERIFY(!window->controller()->findChild<DriverBackend*>());
            QVERIFY(window->controller()->findChild<FakeBackend*>());
            auto observed = createDefaultWindow({"gpu-maintenance-tool", "--fake-scenario", scenario, "--desktop-test"});
            QVERIFY(observed && observed->controller()->findChild<FakeBackend*>());
        }
        auto observed = createDefaultWindow({"gpu-maintenance-tool", "--fake-scenario", "mixed", "--desktop-test", "--test-open-details"});
        QVERIFY(observed);
        QTRY_VERIFY(observed->findChild<QDialog*>("planDetailsDialog"));
        QVERIFY(observed->findChild<QDialog*>("planDetailsDialog")->isVisible());
        QCOMPARE(observed->findChild<QTableWidget*>("packageTable")->rowCount(), 3);
    }

    void fakeScenariosAndProvenance()
    {
        const QString mark = QStringLiteral("模拟数据／非实测");
        for (const auto* scenario : {"ready", "blocked", "mixed"})
        {
            auto window = createDefaultWindow({"gpu-maintenance-tool", "--fake-scenario", scenario});
            QVERIFY2(window, scenario);
            auto* controller = window->controller();
            auto* install = window->findChild<QPushButton*>("installButton");
            auto* details = window->findChild<QPushButton*>("planDetailsButton");
            auto* log = window->findChild<QPlainTextEdit*>("logView");
            auto text = [&](const char* id) { return window->findChild<QLabel*>(id)->text(); };
            const auto verifySource = [&] {
                QCOMPARE(controller->current().source, Source::Fake);
                QVERIFY(window->windowTitle().contains(mark));
                for (const auto* id : {"osNameLabel", "osVersionLabel", "cpuArchLabel", "debArchLabel",
                         "currentVersionLabel", "targetVersionLabel", "gpuStatusLabel", "packageStatusLabel",
                         "blockingReasonLabel", "planSummaryLabel", "taskStatusLabel"})
                {
                    QVERIFY2(text(id).contains(mark), id);
                    auto* widget = window->findChild<QLabel*>(id);
                    auto* iface = QAccessible::queryAccessibleInterface(widget);
                    QCOMPARE(iface->text(QAccessible::Name), widget->text());
                    QVERIFY(!iface->text(QAccessible::Description).isEmpty());
                }
                QVERIFY(text("gpuStatusLabel").contains(QStringLiteral("未知（本阶段不验证真实 GPU）")));
                QVERIFY(!install->isEnabled());
                QCOMPARE(controller->source(), Source::Fake);
                QVERIFY(!controller->findChild<QProcess*>());
                QVERIFY(log->accessibleName().contains(mark));
            };
            QCOMPARE(controller->state(), DriverController::State::Idle);
            QVERIFY(!details->isEnabled());
            verifySource();
            if (QTest::currentTestFailed()) return;
            // First detection is automatically queued by the shared entry point.
            QTRY_COMPARE(controller->state(), DriverController::State::Checking);
            verifySource();
            if (QTest::currentTestFailed()) return;
            QTRY_VERIFY(controller->state() != DriverController::State::Checking);
            verifySource();
            if (QTest::currentTestFailed()) return;
            const bool ready = QByteArray(scenario) == "ready";
            const bool blocked = QByteArray(scenario) == "blocked";
            QCOMPARE(controller->state(), ready ? DriverController::State::Ready : DriverController::State::Blocked);
            QVERIFY(details->isEnabled());
            QCOMPARE(controller->current().packages.size(), ready ? 1 : (blocked ? 0 : 3));
            QCOMPARE(controller->current().planValid, !blocked);
            QVERIFY(text("taskStatusLabel").contains(ready ? QStringLiteral("模拟计划就绪（不可安装）") : QStringLiteral("无法安装")));
            QVERIFY(text("osNameLabel").contains(QStringLiteral("模拟")));
            QVERIFY(text("cpuArchLabel").contains("x86_64"));
            QVERIFY(text("debArchLabel").contains("amd64"));
            if (blocked)
                QVERIFY(text("blockingReasonLabel").contains(QStringLiteral("模拟阻断：无有效计划")));
            else if (!ready)
                QVERIFY(text("blockingReasonLabel").contains(QStringLiteral("模拟降级阻断")));
            QVERIFY(!log->toPlainText().isEmpty());
            for (const auto& line : log->toPlainText().split('\n'))
            {
                QVERIFY(line.contains(mark));
                QVERIFY(!line.contains("[真实]"));
            }
        }
    }

    void detailsRowsAndFocus()
    {
        auto window = createDefaultWindow({"gpu-maintenance-tool", "--fake-scenario", "ready"});
        QVERIFY(window);
        auto* controller = window->controller();
        auto* details = window->findChild<QPushButton*>("planDetailsButton");
        auto* refresh = window->findChild<QPushButton*>("refreshButton");
        QTRY_VERIFY(details->isEnabled());
        window->activateWindow();
        refresh->setFocus();
        QTRY_VERIFY(refresh->hasFocus());
        QTest::keyClick(refresh, Qt::Key_Tab);
        QVERIFY(details->hasFocus());
        QTest::keyClick(details, Qt::Key_Space);
        auto* dialog = window->findChild<QDialog*>("planDetailsDialog");
        QVERIFY(dialog && dialog->isVisible());
        QCOMPARE(dialog->windowTitle(), QStringLiteral("逐包计划（模拟数据／非实测）"));
        auto* table = dialog->findChild<QTableWidget*>("packageTable");
        QVERIFY(table);
        QTRY_VERIFY(table->hasFocus());
        QCOMPARE(table->rowCount(), 1);
        QCOMPARE(table->columnCount(), 5);
        QCOMPARE(table->editTriggers(), QAbstractItemView::EditTriggers(QAbstractItemView::NoEditTriggers));
        QVERIFY(!table->isSortingEnabled());
        const QStringList headers = {QStringLiteral("包名"), QStringLiteral("当前版本"),
            QStringLiteral("目标版本"), QStringLiteral("DEB 架构"), QStringLiteral("动作")};
        const QStringList row = {"fake-dkms", "1.0", "1.1", "amd64", QStringLiteral("升级")};
        for (int col = 0; col < 5; ++col)
        {
            QCOMPARE(table->horizontalHeaderItem(col)->text(), headers.at(col));
            QCOMPARE(table->item(0, col)->text(), row.at(col));
            QVERIFY(!(table->item(0, col)->flags() & Qt::ItemIsEditable));
            QCOMPARE(table->item(0, col)->toolTip(), row.at(col));
        }
        auto* dialogAccess = QAccessible::queryAccessibleInterface(dialog);
        auto* tableAccess = QAccessible::queryAccessibleInterface(table);
        QCOMPARE(dialogAccess->role(), QAccessible::Dialog);
        QCOMPARE(dialogAccess->text(QAccessible::Name), dialog->windowTitle());
        QCOMPARE(dialogAccess->text(QAccessible::Description), QStringLiteral("只读逐包计划"));
        QCOMPARE(window->findChildren<QObject*>("planDetailsDialog").size(), 1);
        QCOMPARE(window->findChildren<QObject*>("packageTable").size(), 1);
        QCOMPARE(window->findChildren<QObject*>("closeDetailsButton").size(), 1);
        auto* reason = dialog->findChild<QLabel*>("detailsReasonLabel");
        QVERIFY(reason);
        auto* shortReasonScroll = dialog->findChild<QScrollArea*>("detailsReasonScrollArea");
        QVERIFY(shortReasonScroll);
        QCOMPARE(shortReasonScroll->verticalScrollBar()->maximum(), 0);
        QCOMPARE(shortReasonScroll->horizontalScrollBar()->maximum(), 0);
        QCOMPARE(shortReasonScroll->focusPolicy(), Qt::NoFocus);
        QCOMPARE(reason->accessibleDescription(), QStringLiteral("计划原因"));
        QVERIFY(reason->text().contains(QStringLiteral("模拟数据／非实测")));
        QCOMPARE(tableAccess->role(), QAccessible::Table);
        QCOMPARE(tableAccess->text(QAccessible::Name), QStringLiteral("逐包计划表格（模拟数据／非实测）"));
        QCOMPARE(tableAccess->text(QAccessible::Description), QStringLiteral("只读包名、版本、架构及动作"));
        QVERIFY(tableAccess->tableInterface());
        QCOMPARE(tableAccess->tableInterface()->columnCount(), 5);
        QCOMPARE(tableAccess->tableInterface()->rowCount(), 1);
        QPointer<QDialog> guard(dialog);
        QTest::keyClick(table, Qt::Key_Escape);
        QTRY_VERIFY(guard.isNull());
        QTRY_VERIFY(details->hasFocus());
        QTest::mouseClick(details, Qt::LeftButton);
        dialog = window->findChild<QDialog*>("planDetailsDialog");
        QVERIFY(dialog);
        guard = dialog;
        auto* close = dialog->findChild<QPushButton*>("closeDetailsButton");
        QVERIFY(close);
        QCOMPARE(close->accessibleName(), QStringLiteral("关闭详情"));
        auto* closeAccess = QAccessible::queryAccessibleInterface(close);
        QCOMPARE(closeAccess->role(), QAccessible::Button);
        QVERIFY(closeAccess->actionInterface()->actionNames().contains(QAccessibleActionInterface::pressAction()));
        table = dialog->findChild<QTableWidget*>("packageTable");
        QTRY_VERIFY(table->hasFocus());
        QTest::keyClick(table, Qt::Key_Tab);
        QVERIFY(close->hasFocus());
        QTest::mouseClick(close, Qt::LeftButton);
        QTRY_VERIFY(guard.isNull());
        QTRY_VERIFY(details->hasFocus());
        QTest::mouseClick(details, Qt::LeftButton);
        guard = window->findChild<QDialog*>("planDetailsDialog");
        QVERIFY(guard);
        auto* log = window->findChild<QPlainTextEdit*>("logView");
        const auto firstLog = log->toPlainText();
        controller->refresh();
        QCOMPARE(controller->state(), DriverController::State::Checking);
        QVERIFY(!details->isEnabled());
        QVERIFY(controller->current().packages.isEmpty());
        for (const auto* id : {"currentVersionLabel", "targetVersionLabel", "packageStatusLabel", "planSummaryLabel"})
            QVERIFY(window->findChild<QLabel*>(id)->text().contains(QStringLiteral("检测中")));
        QTRY_VERIFY(guard.isNull());
        QTRY_VERIFY(details->isEnabled());
        QCOMPARE(controller->taskId(), quint64(2));
        QVERIFY(log->toPlainText().startsWith(firstLog));
        QVERIFY(log->toPlainText().contains("[task_id=2]"));
        for (const auto& line : log->toPlainText().split('\n'))
            QVERIFY(line.contains(QStringLiteral("模拟数据／非实测")));
    }

    void mixedVersionsAndActions()
    {
        auto window = createDefaultWindow({"gpu-maintenance-tool", "--fake-scenario", "mixed"});
        QVERIFY(window);
        auto* details = window->findChild<QPushButton*>("planDetailsButton");
        QTRY_VERIFY(details->isEnabled());
        QCOMPARE(window->controller()->state(), DriverController::State::Blocked);
        QVERIFY(window->findChild<QLabel*>("currentVersionLabel")->text().contains(QStringLiteral("混合版本")));
        QTest::mouseClick(details, Qt::LeftButton);
        auto* dialog = window->findChild<QDialog*>("planDetailsDialog");
        QVERIFY(dialog);
        auto* table = dialog->findChild<QTableWidget*>("packageTable");
        QVERIFY(table);
        QCOMPARE(table->rowCount(), 3);
        QCOMPARE(table->columnCount(), 5);
        const QStringList rows[] = {{"fake-dkms", "1.0", "1.1", "amd64", QStringLiteral("升级")},
            {"fake-user", "1.1", "1.1", "amd64", QStringLiteral("无动作")},
            {"fake-tools", "1.2", "1.1", "amd64", QStringLiteral("降级（阻止）")}};
        for (int row = 0; row < 3; ++row)
            for (int col = 0; col < 5; ++col)
                QCOMPARE(table->item(row, col)->text(), rows[row].at(col));
        QVERIFY(dialog->findChild<QLabel*>("detailsReasonLabel")->text().contains(QStringLiteral("模拟降级阻断")));
        QVERIFY(!window->findChild<QPushButton*>("installButton")->isEnabled());
        dialog->reject();

        DetectionResult fixture;
        fixture.source = Source::Fake;
        fixture.planValid = true;
        fixture.reason = QStringLiteral("模拟阻断：部分未知");
        fixture.packages = {{"fake-install", {}, "2.0", "amd64", "install", true},
            {"fake-reinstall", "2.0", "2.0", "amd64", "reinstall"},
            {"fake-conflict", {}, {}, {}, "conflict"},
            {QString(300, 'x'), QString(200, '1'), "2.0", "amd64", "upgrade"},
            {"fake-unknown", {}, "2.0", "amd64", {}}};
        for (int i = 0; i < 20; ++i)
            fixture.packages.append({QString("fake-extra-%1").arg(i), "2.0", "2.0", "amd64", "unchanged"});
        MainWindow injected(new FakeBackend(fixture, 300));
        injected.show();
        auto* ctrl = injected.controller();
        auto* injectedDetails = injected.findChild<QPushButton*>("planDetailsButton");
        auto* backend = ctrl->findChild<FakeBackend*>();
        QVERIFY(backend);
        int terminal = 0;
        connect(ctrl, &DriverController::resultChanged, &injected, [&](const DetectionResult&) { ctrl->refresh(); });
        connect(ctrl, &DriverController::stateChanged, &injected, [&](quint64, DriverController::State state) {
            if (state != DriverController::State::Checking)
            {
                ++terminal;
                ctrl->refresh();
            }
        });
        connect(ctrl, &DriverController::cleared, &injected, [&](quint64) { ctrl->refresh(); });
        ctrl->refresh();
        QCOMPARE(ctrl->state(), DriverController::State::Checking);
        DetectionResult wrongSource;
        wrongSource.taskId = ctrl->taskId();
        wrongSource.source = Source::Real;
        wrongSource.os.name = "wrong-source";
        emit backend->result(wrongSource);
        QTRY_COMPARE(ctrl->state(), DriverController::State::Blocked);
        QCOMPARE(ctrl->taskId(), quint64(1));
        QCOMPARE(terminal, 1);
        QCOMPARE(ctrl->current().source, Source::Fake);
        QCOMPARE(ctrl->current().packages.size(), fixture.packages.size());
        QVERIFY(injectedDetails->isEnabled());
        QVERIFY(injected.findChild<QLabel*>("currentVersionLabel")->text().contains(QStringLiteral("混合版本（部分未知）")));
        QVERIFY(injected.findChild<QLabel*>("targetVersionLabel")->text().contains(QStringLiteral("未知")));
        QVERIFY(!injected.findChild<QLabel*>("targetVersionLabel")->text().contains("2.0"));
        QVERIFY(!injected.findChild<QPushButton*>("installButton")->isEnabled());
        QTest::mouseClick(injectedDetails, Qt::LeftButton);
        dialog = injected.findChild<QDialog*>("planDetailsDialog");
        QVERIFY(dialog);
        table = dialog->findChild<QTableWidget*>("packageTable");
        QCOMPARE(table->rowCount(), fixture.packages.size());
        QCOMPARE(table->columnCount(), 5);
        QCOMPARE(table->item(0, 1)->text(), QStringLiteral("未安装"));
        QCOMPARE(table->item(0, 4)->text(), QStringLiteral("安装"));
        QCOMPARE(table->item(1, 4)->text(), QStringLiteral("重装"));
        for (int col : {1, 2, 3})
            QCOMPARE(table->item(2, col)->text(), QStringLiteral("未知"));
        QCOMPARE(table->item(2, 4)->text(), QStringLiteral("冲突（阻止）"));
        QCOMPARE(table->item(4, 4)->text(), QStringLiteral("未知"));
        QCOMPARE(table->item(3, 0)->text(), fixture.packages.at(3).name);
        QCOMPARE(table->item(3, 0)->toolTip(), fixture.packages.at(3).name);
        QCOMPARE(table->item(3, 1)->toolTip(), fixture.packages.at(3).current);
        QTRY_VERIFY(table->horizontalScrollBar()->maximum() > 0);
        QTRY_VERIFY(table->verticalScrollBar()->maximum() > 0);
        QFont enlarged = table->font();
        enlarged.setPointSizeF(enlarged.pointSizeF() * 1.5);
        table->setFont(enlarged);
        QTRY_VERIFY(table->horizontalScrollBar()->maximum() > 0);
        QCOMPARE(table->item(3, 0)->toolTip(), fixture.packages.at(3).name);
        dialog->reject();

        // An empty or explicitly invalid simulated model never enables the detail entry.
        for (bool empty : {true, false})
        {
            DetectionResult invalid = fixture;
            invalid.ready = true;
            invalid.planValid = empty;
            if (empty)
                invalid.packages.clear();
            MainWindow noPlan(new FakeBackend(invalid));
            noPlan.show();
            noPlan.controller()->refresh();
            QTRY_COMPARE(noPlan.controller()->state(), DriverController::State::Blocked);
            auto* button = noPlan.findChild<QPushButton*>("planDetailsButton");
            QVERIFY(button->isEnabled());
            auto* mainTable = noPlan.findChild<QTableWidget*>("componentTable");
            QVERIFY(mainTable);
            QCOMPARE(mainTable->rowCount(), empty ? 0 : invalid.packages.size());
            for (const auto* id : {"currentVersionLabel", "targetVersionLabel"})
                QVERIFY(noPlan.findChild<QLabel*>(id)->text().startsWith(QStringLiteral("未知")));
            button->click();
            auto* diagnostic = noPlan.findChild<QDialog*>("planDetailsDialog");
            QVERIFY(diagnostic && diagnostic->findChild<QPlainTextEdit*>("diagnosticDetailsText"));
            diagnostic->reject();
            QVERIFY(!noPlan.findChild<QPushButton*>("installButton")->isEnabled());
        }
    }

    void fieldStatesAndNavigation()
    {
        // 固定标签及零／一／多可信字段都经过实际 Widget 状态更新。
        const auto mark = QStringLiteral("（模拟数据／非实测）");
        const QStringList ids = {"osNameLabel", "osVersionLabel", "cpuArchLabel", "debArchLabel"};
        const QStringList labels = {QStringLiteral("操作系统"), QStringLiteral("系统版本"),
            QStringLiteral("CPU 架构"), QStringLiteral("DEB 架构")};
        const QStringList values = {QStringLiteral("模拟系统"), "V10", "x86_64", "amd64"};
        for (int count : {0, 1, 4})
        {
            DetectionResult fixture;
            fixture.source = Source::Fake;
            fixture.reason = QStringLiteral("模拟检测失败");
            fixture.advice = QStringLiteral("请核对后重新检测。");
            if (count >= 1)
                fixture.os.name = values.at(0);
            if (count == 4)
            {
                fixture.os.version = values.at(1);
                fixture.cpu = fixture.cpuRaw = values.at(2);
                fixture.deb = values.at(3);
            }
            MainWindow window(new FakeBackend(fixture, 300));
            window.show();
            auto* nav = window.findChild<QLabel*>("driverNavigationLabel");
            auto* panel = window.findChild<QGroupBox*>("systemInfoPanel");
            auto* refresh = window.findChild<QPushButton*>("refreshButton");
            auto* details = window.findChild<QPushButton*>("planDetailsButton");
            auto* install = window.findChild<QPushButton*>("installButton");
            QVERIFY(nav && panel && refresh && details && install);
            const auto check = [&](const QStringList& expected) {
                QVERIFY(nav->isVisible());
                QCOMPARE(nav->text(), QStringLiteral("驱动安装"));
                auto* navigation = window.findChild<QWidget*>("navigationPanel");
                QVERIFY(navigation);
                QCOMPARE(navigation->findChildren<QLabel*>().size(), 1);
                QVERIFY(navigation->findChildren<QAbstractButton*>().isEmpty());
                for (int i = 0; i < ids.size(); ++i)
                {
                    auto* field = window.findChild<QLabel*>(ids.at(i));
                    QVERIFY(field);
                    QCOMPARE(field->isVisible(), i == 0 || i == 2);
                    QCOMPARE(field->accessibleDescription(), labels.at(i));
                    QCOMPARE(field->text(), expected.at(i) + mark);
                }
                for (const auto* id : {"currentVersionLabel", "targetVersionLabel", "gpuStatusLabel"})
                    QVERIFY(!window.findChild<QLabel*>(id)->isVisible());
                QCOMPARE(window.findChild<QLabel*>("gpuStatusLabel")->text(), fixture.gpu + mark);
                QVERIFY(!install->isEnabled());
                QCOMPARE(details->isEnabled(), window.controller()->state() == DriverController::State::Blocked);
            };
            const auto repeated = [](const QString& text) { return QStringList{text, text, text, text}; };
            check(repeated(QStringLiteral("待检测")));
            if (QTest::currentTestFailed()) return;
            for (const auto* id : {"currentVersionLabel", "targetVersionLabel", "packageStatusLabel"})
                QCOMPARE(window.findChild<QLabel*>(id)->text(), QStringLiteral("待预检") + mark);
            QTest::mouseClick(refresh, Qt::LeftButton);
            QCOMPARE(window.controller()->state(), DriverController::State::Checking);
            check(repeated(QStringLiteral("检测中")));
            if (QTest::currentTestFailed()) return;
            QVERIFY(!refresh->isEnabled());
            auto* progress = window.findChild<QProgressBar*>("detectionProgressBar");
            QVERIFY(progress->isVisible() && !progress->isTextVisible());
            QCOMPARE(progress->minimum(), 0);
            QCOMPARE(progress->maximum(), 0);
            QCOMPARE(window.findChild<QLabel*>("blockingReasonLabel")->text(), QStringLiteral("正在检测系统与架构…") + mark);
            auto* status = window.findChild<QLabel*>("taskStatusLabel");
            QVERIFY(status->isVisible());
            QCOMPARE(status->text(), QStringLiteral("正在检测") + mark);
            auto* disabled = window.findChild<QLabel*>("installDisabledReasonLabel");
            QVERIFY(!disabled->isVisible());
            QCOMPARE(disabled->text(), QStringLiteral("正在检测，暂不可安装"));
            for (const auto* id : {"currentVersionLabel", "targetVersionLabel", "packageStatusLabel"})
                QCOMPARE(window.findChild<QLabel*>(id)->text(), QStringLiteral("检测中") + mark);
            QTRY_COMPARE(window.controller()->state(), DriverController::State::Blocked);
            auto expected = values;
            for (int i = count; i < expected.size(); ++i)
                expected[i] = QStringLiteral("未知");
            check(expected);
            if (QTest::currentTestFailed()) return;
            QVERIFY(refresh->isEnabled() && !progress->isVisible());
            QCOMPARE(status->text(), QStringLiteral("无法安装") + mark);
            QCOMPARE(window.findChild<QLabel*>("blockingReasonLabel")->text(), fixture.reason + ' ' + fixture.advice + mark);
            details->click();
            auto* diagnostic = window.findChild<QPlainTextEdit*>("diagnosticDetailsText");
            QVERIFY(diagnostic && diagnostic->isVisible() && diagnostic->isReadOnly());
            for (int i = 0; i < labels.size(); ++i)
                QVERIFY(diagnostic->toPlainText().contains(labels.at(i) + QStringLiteral("：") + expected.at(i) + mark));
            QVERIFY(diagnostic->toPlainText().contains(fixture.gpu));
            window.findChild<QDialog*>("planDetailsDialog")->reject();
            qInfo() << "field cardinality fixture (non-measured) known=" << count;
        }
    }

    void layoutAndKeyboard()
    {
        const auto mark = QStringLiteral("（模拟数据／非实测）");
        DetectionResult fixture;
        fixture.source = Source::Fake;
        fixture.os.name = QStringLiteral("<b>LONG OS</b> ") + QStringLiteral("系统描述 ").repeated(48);
        fixture.os.version = "fixture-version";
        fixture.reason = QStringLiteral("<img src='not-loaded'> ") + QStringLiteral("阻断原因 ").repeated(80);
        fixture.advice = QStringLiteral("请核对后重新检测。");
        fixture.planValid = true;
        const auto package = QStringLiteral("<b>fake-package</b>-") + QString(450, 'x');
        fixture.packages = {{package, "1.0", "2.0", "amd64", "upgrade"}};
        const struct FontRestore
        {
            QFont original = QApplication::font();
            ~FontRestore() { QApplication::setFont(original); }
        } restore;
        const auto enlarge = [](QFont font) {
            if (font.pointSizeF() > 0)
                font.setPointSizeF(font.pointSizeF() * 1.5);
            else
                font.setPixelSize(qRound(font.pixelSize() * 1.5));
            return font;
        };
        for (const QSize size : {QSize(1000, 680), QSize(800, 560)})
        {
            for (bool largeFont : {false, true})
            {
                // Change the default once before creating widgets; descendants inherit it.
                QApplication::setFont(largeFont ? enlarge(restore.original) : restore.original);
                MainWindow window(new FakeBackend(fixture));
                if (largeFont)
                {
                    auto* log = window.findChild<QPlainTextEdit*>("logView");
                    QVERIFY(log);
                    const QFontMetricsF originalMetrics(log->font(), log);
                    log->setFont(enlarge(log->font()));
                    const QFontMetricsF enlargedMetrics(log->font(), log);
                    const qreal heightRatio = enlargedMetrics.height() / originalMetrics.height();
                    const qreal widthRatio = enlargedMetrics.horizontalAdvance("0123456789")
                        / originalMetrics.horizontalAdvance("0123456789");
                    qInfo() << "offscreen log font fixture (direct injection, not system font measurement):"
                            << "height ratio" << heightRatio << "advance ratio" << widthRatio;
                    // Allow rasterizer/font hinting rounding, rather than claiming exact pixel scaling.
                    QVERIFY(heightRatio >= 1.35 && heightRatio <= 1.65);
                    QVERIFY(widthRatio >= 1.35 && widthRatio <= 1.65);
                }
                window.resize(size);
                window.show();
                window.activateWindow();
                window.controller()->refresh();
                QTRY_COMPARE(window.controller()->state(), DriverController::State::Blocked);
                QCOMPARE(window.size(), size);
                QCOMPARE(window.minimumSize(), QSize(800, 560));
                auto* scroll = window.findChild<QScrollArea*>("driverContentScrollArea");
                auto* refresh = window.findChild<QPushButton*>("refreshButton");
                auto* details = window.findChild<QPushButton*>("planDetailsButton");
                auto* log = window.findChild<QPlainTextEdit*>("logView");
                auto* save = window.findChild<QPushButton*>("exportLogButton");
                auto* install = window.findChild<QPushButton*>("installButton");
                auto* status = window.findChild<QLabel*>("taskStatusLabel");
                auto* disabled = window.findChild<QLabel*>("installDisabledReasonLabel");
                auto* os = window.findChild<QLabel*>("osNameLabel");
                auto* reason = window.findChild<QLabel*>("blockingReasonLabel");
                QVERIFY(scroll && refresh && details && log && save && install && status && disabled && os && reason);
                auto* nav = window.findChild<QWidget*>("navigationPanel");
                QVERIFY(nav);
                QCOMPARE(nav->findChildren<QLabel*>().size(), 1);
                QCOMPARE(nav->findChild<QLabel*>()->text(), QStringLiteral("驱动安装"));
                QVERIFY(nav->findChildren<QAbstractButton*>().isEmpty());
                for (auto* label : window.findChildren<QLabel*>())
                {
                    QVERIFY(label->textFormat() == Qt::PlainText);
                    QVERIFY(!label->text().contains(QStringLiteral("固件升级")));
                    QVERIFY(!label->text().contains(QStringLiteral("设备信息")));
                }
                QCOMPARE(os->text(), fixture.os.name + mark);
                QCOMPARE(reason->text(), fixture.reason + ' ' + fixture.advice + mark);
                QVERIFY(os->wordWrap() && reason->wordWrap());
                // Long labels must have their full wrapped height available, not just text properties.
                for (auto* label : {os, reason, status})
                {
                    // 等待 Qt 的 LayoutRequest 实际完成，保持全高断言。
                    QTRY_VERIFY2(label->height() >= label->heightForWidth(label->width()), qPrintable(label->objectName()));
                    QVERIFY(label->width() > 0);
                }
                QVERIFY(scroll->verticalScrollBar()->maximum() > 0);
                if (scroll->horizontalScrollBar()->maximum())
                {
                    qInfo() << "layout geometry" << size << largeFont << scroll->viewport()->size()
                            << scroll->widget()->size() << scroll->widget()->minimumSizeHint();
                    for (auto* widget : scroll->widget()->findChildren<QWidget*>())
                        if (widget->minimumSizeHint().width() > 200 || widget->minimumWidth() > 200)
                            qInfo() << widget->objectName() << widget->metaObject()->className()
                                    << widget->size() << widget->minimumSizeHint() << widget->minimumSize();
                }
                QTRY_COMPARE(scroll->horizontalScrollBar()->maximum(), 0);
                QCOMPARE(scroll->widget()->width(), scroll->viewport()->width());
                const auto fullyVisible = [](QWidget* widget, QWidget* container) {
                    return widget->isVisible() && container->rect().contains(QRect(widget->mapTo(container, QPoint()), widget->size()));
                };
                auto* navLabel = nav->findChild<QLabel*>();
                QVERIFY(fullyVisible(nav, &window) && fullyVisible(navLabel, nav));
                QVERIFY(navLabel->height() >= navLabel->heightForWidth(navLabel->width()));
                for (auto* action : {refresh, install})
                {
                    QVERIFY(action->width() >= action->sizeHint().width());
                    QVERIFY(action->height() >= action->sizeHint().height());
                }
                for (auto* widget : {static_cast<QWidget*>(install)})
                {
                    QVERIFY(fullyVisible(widget, &window));
                    QVERIFY(!scroll->isAncestorOf(widget));
                }
                QCOMPARE(disabled->text(), QStringLiteral("当前无法安装，请查看检测结果"));
                QVERIFY(!install->isEnabled() && refresh->isEnabled() && details->isEnabled() && save->isEnabled());
                QVERIFY(log->isReadOnly() && log->toPlainText().contains(QStringLiteral("<img src='not-loaded'>")));
                refresh->setFocus();
                QTRY_VERIFY(refresh->hasFocus());
                QTest::keyClick(refresh, Qt::Key_Tab);
                QVERIFY(details->hasFocus());
                QVERIFY(fullyVisible(details, scroll->viewport()));
                QTest::keyClick(details, Qt::Key_Space);
                auto* dialog = window.findChild<QDialog*>("planDetailsDialog");
                QVERIFY(dialog && dialog->isVisible());
                auto* table = dialog->findChild<QTableWidget*>("packageTable");
                QVERIFY(table);
                QTRY_VERIFY(table->hasFocus());
                QCOMPARE(table->item(0, 0)->text(), package);
                QCOMPARE(table->item(0, 0)->toolTip(), Qt::convertFromPlainText(package));
                QVERIFY(table->horizontalScrollBar()->maximum() > 0);
                auto* close = dialog->findChild<QPushButton*>("closeDetailsButton");
                QVERIFY(close && fullyVisible(close, dialog));
                auto* reasonScroll = dialog->findChild<QScrollArea*>("detailsReasonScrollArea");
                QVERIFY(reasonScroll);
                QCOMPARE(dialog->findChildren<QScrollArea*>("detailsReasonScrollArea").size(), 1);
                auto* reasonAccess = QAccessible::queryAccessibleInterface(reasonScroll);
                QVERIFY(reasonAccess && reasonAccess->isValid());
                QCOMPARE(reasonAccess->text(QAccessible::Name), QStringLiteral("计划原因滚动区"));
                QCOMPARE(reasonAccess->text(QAccessible::Description), QStringLiteral("只读计划原因；内容超出时可用方向键或翻页键阅读"));
                auto* fullReason = dialog->findChild<QLabel*>("detailsReasonLabel");
                QVERIFY(fullReason && fullReason->textFormat() == Qt::PlainText);
                QCOMPARE(fullReason->text(), reason->text());
                auto* bar = reasonScroll->verticalScrollBar();
                QTRY_VERIFY(bar->maximum() > 0);
                QVERIFY(fullReason->height() >= fullReason->heightForWidth(fullReason->width()));
                QTRY_COMPARE(reasonScroll->horizontalScrollBar()->maximum(), 0);
                QCOMPARE(reasonScroll->focusPolicy(), Qt::StrongFocus);
                QVERIFY(reasonAccess->state().focusable);
                qInfo() << "details reason fixture" << largeFont << reasonScroll->viewport()->size()
                        << fullReason->size() << "wrapped height" << fullReason->heightForWidth(fullReason->width())
                        << "scroll range" << bar->maximum();
                {
                    QCOMPARE(bar->value(), 0);
                    QTest::keyClick(table, Qt::Key_Tab);
                    QVERIFY2(reasonScroll->hasFocus(), "overflowing details reason must be reachable from the table by Tab");
                    QTest::keyClick(reasonScroll, Qt::Key_Down);
                    QVERIFY(bar->value() > 0);
                    const int down = bar->value();
                    QTest::keyClick(reasonScroll, Qt::Key_Up);
                    QVERIFY(bar->value() < down);
                    const int beforePage = bar->value();
                    QTest::keyClick(reasonScroll, Qt::Key_PageDown);
                    QVERIFY(bar->value() > beforePage);
                    for (int page = 0; page < 100 && bar->value() < bar->maximum(); ++page)
                        QTest::keyClick(reasonScroll, Qt::Key_PageDown);
                    QCOMPARE(bar->value(), bar->maximum());
                    QVERIFY(reasonScroll->viewport()->rect().contains(fullReason->mapTo(reasonScroll->viewport(), fullReason->rect().bottomLeft())));
                    QTest::keyClick(reasonScroll, Qt::Key_Tab);
                    QVERIFY(close->hasFocus());
                    QTest::keyClick(close, Qt::Key_Backtab);
                    QVERIFY(reasonScroll->hasFocus());
                    // Change actual content, not the scrollbar's synthetic range.
                    const auto longText = fullReason->text();
                    fullReason->setText(QStringLiteral("短原因") + mark);
                    QTRY_COMPARE(bar->maximum(), 0);
                    QTRY_COMPARE(reasonScroll->focusPolicy(), Qt::NoFocus);
                    QVERIFY(!reasonAccess->state().focusable);
                    QVERIFY(close->hasFocus());
                    QTest::keyClick(close, Qt::Key_Backtab);
                    QVERIFY(table->hasFocus());
                    QTest::keyClick(table, Qt::Key_Tab);
                    QVERIFY(close->hasFocus());
                    fullReason->setText(longText);
                    QTRY_VERIFY(bar->maximum() > 0);
                    QTRY_COMPARE(reasonScroll->focusPolicy(), Qt::StrongFocus);
                    QVERIFY(reasonAccess->state().focusable);
                    QTest::keyClick(close, Qt::Key_Backtab);
                    QVERIFY(reasonScroll->hasFocus());
                    QPointer<QDialog> dialogGuard(dialog);
                    QTest::keyClick(reasonScroll, Qt::Key_Escape);
                    QTRY_VERIFY(dialogGuard.isNull());
                }
                QTRY_VERIFY(details->hasFocus());
                QTest::keyClick(details, Qt::Key_Tab);
                auto* toggle = window.findChild<QPushButton*>("logToggleButton");
                QVERIFY(toggle->hasFocus() && !toggle->isChecked());
                QTest::keyClick(toggle, Qt::Key_Space);
                QTest::keyClick(toggle, Qt::Key_Tab);
                auto* fullToggle = window.findChild<QPushButton*>("fullLogToggleButton");
                QVERIFY(fullToggle->hasFocus());
                QTest::keyClick(fullToggle, Qt::Key_Space);
                QTest::keyClick(fullToggle, Qt::Key_Tab);
                QVERIFY(log->hasFocus());
                QVERIFY(!log->visibleRegion().isEmpty());
                QTest::keyClick(log, Qt::Key_Tab);
                QVERIFY(save->hasFocus());
                QVERIFY(fullyVisible(save, scroll->viewport()));
                QTest::keyClick(save, Qt::Key_Tab);
                QVERIFY(refresh->hasFocus());
                QVERIFY(fullyVisible(refresh, &window));
                QVERIFY(!scroll->isAncestorOf(refresh));
                qInfo("layout fixture non-measured size=%dx%d enlarged=%d content-scroll=%d", size.width(), size.height(), largeFont, scroll->verticalScrollBar()->maximum());
                // 长底层诊断移入只读详情，保持完整文本及可滚动阅读。
                auto* summary = window.findChild<QLabel*>("planSummaryLabel");
                QVERIFY(summary && !summary->isVisible());
                const auto longSummary = QStringLiteral("模拟计划摘要 ").repeated(90) + mark;
                summary->setText(longSummary);
                details->click();
                auto* diagnostic = window.findChild<QPlainTextEdit*>("diagnosticDetailsText");
                QVERIFY(diagnostic && diagnostic->isVisible() && diagnostic->isReadOnly());
                QVERIFY(diagnostic->toPlainText().contains(longSummary));
                QTRY_VERIFY(diagnostic->verticalScrollBar()->maximum() > 0);
                window.findChild<QDialog*>("planDetailsDialog")->reject();
            }
        }
    }

    void desktopLogStressArguments()
    {
        // Exercise the real Debug binary; never print its text buffer in test diagnostics.
        QProcess process;
        process.start(QCoreApplication::applicationDirPath() + "/gpu-maintenance-tool",
                      {"--desktop-test", "--fake-scenario", "mixed", "--test-log-stress"});
        QVERIFY(process.waitForStarted(5000));
        QByteArray report;
        QElapsedTimer elapsed;
        elapsed.start();
        while (elapsed.elapsed() < 1000 && process.state() != QProcess::NotRunning)
        {
            process.waitForReadyRead(50);
            report += process.readAllStandardOutput();
            if (report.contains("DESKTOP_STATE\n"))
                break;
        }
        const bool accepted = report.contains("DESKTOP_STATE\n") && process.state() != QProcess::NotRunning;
        // This is the offscreen argument probe, not a normal X11 close claim.
        if (process.state() != QProcess::NotRunning)
        {
            process.terminate();
            if (!process.waitForFinished(2000))
            {
                process.kill();
                process.waitForFinished(2000);
            }
        }
        QVERIFY(accepted);
        QVERIFY(report.contains("mode=fake\n"));
    }

    void exportUtf8Snapshot()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        auto window = createDefaultWindow({"gpu-maintenance-tool"});
        QVERIFY(window);
        auto* controller = window->controller();
        QTRY_COMPARE_WITH_TIMEOUT(controller->state(), DriverController::State::Blocked, 12000);
        auto* log = window->findChild<QPlainTextEdit*>("logView");
        auto* exportButton = window->findChild<QPushButton*>("exportLogButton");
        QVERIFY(exportButton->isEnabled());
        const QByteArray snapshot = log->toPlainText().toUtf8();
        QVERIFY(snapshot.contains(QStringLiteral("真实").toUtf8()));
        const QString output = directory.filePath(QStringLiteral("检测日志.txt"));
        QTest::mouseClick(exportButton, Qt::LeftButton);
        auto* dialog = window->findChild<QFileDialog*>();
        QVERIFY(dialog);
        dialog->selectFile(output);
        controller->refresh();
        QTRY_COMPARE_WITH_TIMEOUT(controller->state(), DriverController::State::Blocked, 12000);
        QVERIFY(log->toPlainText().toUtf8() != snapshot);
        QPointer<QFileDialog> guard(dialog);
        QVERIFY(QMetaObject::invokeMethod(dialog, "accept"));
        QTRY_VERIFY(guard.isNull());
        QFile file(output);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), snapshot);
        file.close();
        QVERIFY(window->findChild<QLabel*>("exportFeedbackLabel")->text().contains(QStringLiteral("日志已导出")));
        QTest::mouseClick(exportButton, Qt::LeftButton);
        dialog = window->findChild<QFileDialog*>();
        QVERIFY(dialog);
        guard = dialog;
        dialog->selectFile(directory.filePath("cancelled.txt"));
        dialog->reject();
        QTRY_VERIFY(guard.isNull());
        QVERIFY(!QFile::exists(directory.filePath("cancelled.txt")));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), snapshot);
        file.close();

    }
};
QTEST_MAIN(GuiTest)
#include "test_gui.moc"
