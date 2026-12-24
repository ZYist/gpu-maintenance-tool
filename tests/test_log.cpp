#include "ui/LogView.h"
#include "ui/MainWindow.h"
#include <QClipboard>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QLabel>
#include <QPushButton>
#include <QScrollBar>
#include <QTemporaryDir>
#include <QTextBlock>
#include <QVBoxLayout>
#include <QtTest>

namespace
{
using Channel = LogView::Channel;
const auto Marker = QStringLiteral("日志已达到保留上限，较早记录已丢弃。");
const auto Fake = QStringLiteral("模拟数据／非实测");
QByteArray read(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}
bool write(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}
bool safe(const QString& text)
{
    for (const auto* word : {"FAKE-PASS", "FAKE-TOKEN", "FAKE-PEM", "FAKE-OVERSIZE", "fixture-not-a-secret"})
        if (text.contains(QLatin1String(word)))
            return false;
    return true;
}
bool completePairs(const QString& text)
{
    for (int i = 0; i < text.size(); ++i)
    {
        if (text.at(i).isHighSurrogate())
        {
            if (++i == text.size() || !text.at(i).isLowSurrogate())
                return false;
        }
        else if (text.at(i).isLowSurrogate())
            return false;
    }
    return true;
}
bool bounded(const LogView& view)
{
    return view.document()->characterCount() <= LogView::CharacterLimit
        && view.document()->blockCount() <= LogView::BlockLimit
        && view.unfinishedUnits() <= LogView::CharacterLimit
        && view.pendingUnits() <= LogView::CharacterLimit
        && view.largestBatch() <= LogView::BatchLimit;
}
void chunks(LogView& view, quint64 id, const QByteArray& data, Channel channel = Channel::Primary)
{
    for (int i = 0; i < data.size(); i += LogView::ChunkLimit)
        view.feed(id, channel, data.mid(i, LogView::ChunkLimit));
}
void copyAll(LogView& view)
{
    QTest::keyClick(&view, Qt::Key_A, Qt::ControlModifier);
    QTest::keyClick(&view, Qt::Key_C, Qt::ControlModifier);
}
struct Harness : QWidget
{
    LogView* view = new LogView(Source::Fake, this);
    QPushButton* button = new QPushButton(QStringLiteral("导出日志"), this);
    QLabel* feedback = new QLabel(this);
    Harness()
    {
        auto* layout = new QVBoxLayout(this);
        layout->addWidget(view);
        layout->addWidget(button);
        layout->addWidget(feedback);
        feedback->hide();
        view->bindExport(button, feedback, this);
        resize(720, 320);
        show();
    }
};
// Compare the full retained record sequence to an independently generated suffix.
bool retainedSuffix(const QString& text, const QStringList& expected)
{
    auto rows = text.split('\n');
    if (rows.isEmpty() || !rows.takeFirst().startsWith(Marker) || rows.isEmpty()
        || rows.size() > expected.size())
        return false;
    const int offset = expected.size() - rows.size();
    const QString separator = QStringLiteral("[task_id=1] ");
    for (int i = 0; i < rows.size(); ++i)
    {
        const int start = rows.at(i).indexOf(separator);
        if (start < 0 || !rows.at(i).contains(Fake)
            || rows.at(i).mid(start + separator.size()) != expected.at(offset + i))
            return false;
    }
    return true;
}
}

class LogTest : public QObject
{
    Q_OBJECT
    std::unique_ptr<QTemporaryDir> m_samples;
    QString samplePath(const QString& name) const { return m_samples->filePath(name); }
private slots:
    void initTestCase()
    {
        QVERIFY(QDir().mkpath("../test/log-fixtures"));
        m_samples = std::make_unique<QTemporaryDir>("../test/log-fixtures/attempt-XXXXXX");
        QVERIFY(m_samples->isValid());
        m_samples->setAutoRemove(false);
        qInfo().noquote() << "LOG_FIXTURE_DIR=" + QFileInfo(m_samples->path()).fileName();
    }

    void summaryAndFullLog()
    {
        Harness h;
        auto& view = *h.view;
        auto* summary = new QPlainTextEdit(&h);
        h.layout()->addWidget(summary);
        view.bindSummary(summary);
        view.beginRound(1);
        const auto combined = QStringLiteral("原安装脚本预检完成；尚未执行安装；可信部署缺失或与当前构建不一致；版本一致，无需安装；锁状态未知；目标包无计划变更，依赖尚未核实");
        view.appendDiagnostic(1, QStringLiteral("os-release 识别完成：kylin"));
        view.appendDiagnostic(1, "uname rc=0：x86_64");
        view.appendDiagnostic(1, QStringLiteral("dpkg rc=0：未知架构"));
        view.appendDiagnostic(1, "dpkg rc=0：空 stdout");
        view.appendDiagnostic(1, "uname rc=7：退出失败；stderr 已抑制");
        view.appendDiagnostic(1, combined);
        view.feed(1, Channel::Primary, "password=FAKE-PASS\n");
        const auto longText = QString(2048, 'x');
        view.appendDiagnostic(1, longText);
        view.endRound(1);
        QTRY_COMPARE(view.pendingUnits(), 0);
        const auto raw = view.toPlainText();
        const auto text = summary->toPlainText();
        QVERIFY(raw.contains(combined) && raw.contains("[task_id=1] uname rc=7"));
        QVERIFY(text.contains(QStringLiteral("操作系统识别结果：银河麒麟")));
        QVERIFY(text.contains(QStringLiteral("系统架构检测结果：x86_64")));
        QVERIFY(text.contains(QStringLiteral("DEB 架构未确认：未知架构")));
        QVERIFY(text.contains(QStringLiteral("DEB 架构检测失败：空 stdout")));
        QVERIFY(text.contains(QStringLiteral("系统架构检测失败：退出失败")));
        QVERIFY(text.contains(QStringLiteral("辅助输出已抑制")));
        QVERIFY(!text.contains("rc=") && !text.contains("task_id=") && !text.contains(QStringLiteral("通过")));
        QVERIFY(text.contains(QStringLiteral("驱动资源预检流程结束")));
        for (const auto& part : combined.section(QStringLiteral("；"), 1).split(QStringLiteral("；")))
            QVERIFY2(text.split('\n').filter(part).size() == 1, qPrintable(part));
        QVERIFY(text.split('\n').size() > raw.split('\n').size());
        QVERIFY(text.contains(longText) && safe(text) && safe(raw));
        QVERIFY(summary->isReadOnly());
        for (auto* widget : {static_cast<QPlainTextEdit*>(&view), summary})
        {
            QCOMPARE(widget->lineWrapMode(), QPlainTextEdit::WidgetWidth);
            QCOMPARE(widget->wordWrapMode(), QTextOption::WrapAtWordBoundaryOrAnywhere);
            QTRY_COMPARE(widget->horizontalScrollBar()->maximum(), 0);
            QTRY_VERIFY(widget->document()->lastBlock().layout()->lineCount() > 1);
        }
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto path = dir.filePath("raw.txt");
        view.setTestPathSelector([&] { return path; });
        view.exportLog();
        QCOMPARE(read(path), raw.toUtf8());
        view.beginRound(2);
        view.appendDiagnostic(2, QStringLiteral("系统检测失败：CPU 与 DEB 架构未知或不匹配；dpkg：退出失败"));
        view.endRound(2);
        QVERIFY(summary->toPlainText().startsWith(text));
        QVERIFY(summary->toPlainText().contains(QStringLiteral("系统检测异常：dpkg：退出失败")));
        QVERIFY(view.toPlainText().contains("task_id=2"));
        view.beginRound(3);
        // 摘要不得在长记录半写入、被截断或淘汰时推断结果或留下孤立记录。
        const auto huge = QString(LogView::CharacterLimit - 2048, 'v');
        view.appendDiagnostic(3, huge);
        QTRY_VERIFY(view.pendingUnits() > 0 && view.toPlainText().endsWith(QString(100, 'v')));
        QVERIFY(summary->toPlainText().contains(QStringLiteral("正在接收长日志")));
        QVERIFY(!summary->toPlainText().contains(QString(100, 'v')));
        auto selected = summary->document()->find(QStringLiteral("系统检测异常"));
        QVERIFY(!selected.isNull());
        summary->setTextCursor(selected);
        view.appendDiagnostic(3, QString(20000, 'w'));
        view.endRound(3);
        QTRY_COMPARE_WITH_TIMEOUT(view.pendingUnits(), 0, 5000);
        QVERIFY(view.toPlainText().startsWith(Marker) && summary->toPlainText().startsWith(Marker));
        QVERIFY(!summary->toPlainText().contains(QString(100, 'v')));
        QVERIFY(view.toPlainText().endsWith(QString(20000, 'w')));
        QVERIFY(summary->toPlainText().endsWith(QStringLiteral("…（本条摘要已省略后续内容，请查看完整日志）")));
        QCOMPARE(summary->textCursor().selectedText(), QStringLiteral("系统检测异常"));
        QCOMPARE(summary->document()->blockCount(), view.document()->blockCount());
        QVERIFY(safe(summary->toPlainText()) && bounded(view));
        view.beginRound(4);
        // 两个视图停在同一超长记录的中部，而非第一视觉行。
        for (auto* widget : {static_cast<QPlainTextEdit*>(&view), summary})
        {
            widget->verticalScrollBar()->setValue(widget->document()->lastBlock().firstLineNumber() + 4);
            QVERIFY(widget->verticalScrollBar()->value() > widget->document()->lastBlock().firstLineNumber());
        }
        const int rawPosition = view.cursorForPosition(QPoint(0, 0)).positionInBlock();
        const int summaryPosition = summary->cursorForPosition(QPoint(0, 0)).positionInBlock();
        view.appendDiagnostic(4, "new record");
        view.endRound(4);
        QTRY_VERIFY(view.toPlainText().endsWith("new record"));
        QCOMPARE(view.cursorForPosition(QPoint(0, 0)).positionInBlock(), rawPosition);
        QCOMPARE(summary->cursorForPosition(QPoint(0, 0)).positionInBlock(), summaryPosition);
        view.beginRound(5);
        view.feed(5, Channel::Primary, "GPU_TRANSACTION_CHECK_RC=18\nGPU_TRANSACTION_CHECK_RC=0\n");
        view.appendDiagnostic(5, QStringLiteral("原安装脚本预检完成；尚未执行安装；部署文件权限及摘要核对通过；版本一致，无需安装；观察时默认包管理锁未见占用（非独占）；目标包无计划变更，依赖尚未核实"));
        view.endRound(5);
        QTRY_VERIFY(summary->toPlainText().contains(QStringLiteral("依赖尚未核实")));
        QVERIFY(summary->toPlainText().contains(QStringLiteral("不代表资源来源真实性已验证")));
        QVERIFY(summary->toPlainText().contains(QStringLiteral("安装前事务清单复核未通过")));
        QVERIFY(summary->toPlainText().contains(QStringLiteral("尚不能确认安装结果")));
        QVERIFY(view.toPlainText().contains("GPU_TRANSACTION_CHECK_RC=18"));
    }

    void decodeAndRedact()
    {
        Harness h;
        auto& view = *h.view;
        view.beginRound(1);
        const QByteArray unicode = QStringLiteral("中文😀").toUtf8();
        for (int i = 0; i < unicode.size(); ++i)
        {
            view.feed(1, Channel::Primary, unicode.mid(i, 1));
            if (i == 0)
                view.feed(1, Channel::Auxiliary, "auxiliary\n");
        }
        view.feed(1, Channel::Primary, " <b>literal</b>\x1b[31m red\x1b[0m\n");
        view.feed(1, Channel::Primary, "\x1b]0;hidden title\x1b");
        view.feed(1, Channel::Primary, "\\visible after OSC\n");
        view.feed(1, Channel::Primary, "pass");
        view.feed(1, Channel::Primary, "word=FAKE-PASS with spaces\n");
        view.feed(1, Channel::Auxiliary, "to");
        view.feed(1, Channel::Primary, "primary independent\n");
        view.feed(1, Channel::Auxiliary, "ken: FAKE-TOKEN\n-----BEGIN RSA PRI");
        view.feed(1, Channel::Auxiliary, "VATE KEY-----\nFAKE-PEM\n-----END EC PRIVATE KEY-----\nFAKE-PEM-MISMATCH\n-----END RSA PRIVATE KEY-----\nPEM recovery\n");
        view.feed(1, Channel::Primary, QStringLiteral("密码：FAKE-PASS\n私钥=FAKE-PEM\n").toUtf8());
        view.feed(1, Channel::Primary, QByteArray("invalid \xff tail \xe4\xb8"));
        view.finishChannel(1, Channel::Primary);
        view.feed(1, Channel::Auxiliary, "aux tail without newline");
        view.endRound(1);
        QTRY_VERIFY(view.toPlainText().contains("aux tail without newline"));
        const auto text = view.toPlainText();
        QVERIFY(text.contains(QStringLiteral("中文😀 <b>literal</b> red")));
        QVERIFY(text.contains("auxiliary") && text.contains("primary independent") && text.contains("PEM recovery"));
        QVERIFY(text.contains(QStringLiteral("invalid � tail �")));
        QVERIFY(!text.contains(QChar(27)) && !text.contains("[31m"));
        QVERIFY(!text.contains("hidden title") && text.contains("visible after OSC"));
        QVERIFY(safe(text));
        QVERIFY(completePairs(text));
        copyAll(view);
        QCOMPARE(QApplication::clipboard()->text(), text);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto path = dir.filePath("safe.txt");
        view.setTestPathSelector([&] { return path; });
        QTest::mouseClick(h.button, Qt::LeftButton);
        QCOMPARE(read(path), text.toUtf8());
        QVERIFY(safe(QString::fromUtf8(read(path))));
        // Exercise the actual real backend path with a controlled stderr fixture.
        const DriverBackend::QueryFixture cpu{QStringLiteral(QUERY_STUB), {"stderr", dir.filePath("query-trace")}};
        const DriverBackend::QueryFixture deb{QStringLiteral(QUERY_STUB), {"ok", dir.filePath("query-trace")}};
        MainWindow real(new DriverBackend(cpu, deb));
        real.show();
        real.controller()->refresh();
        QTRY_COMPARE(real.controller()->state(), DriverController::State::Blocked);
        const auto actual = real.findChild<QPlainTextEdit*>("logView")->toPlainText();
        QVERIFY(actual.contains(QStringLiteral("stderr 已抑制")));
        QVERIFY(safe(actual) && !actual.contains(QString(100, 'e')));
        auto* realLog = static_cast<LogView*>(real.findChild<QPlainTextEdit*>("logView"));
        copyAll(*realLog);
        QCOMPARE(QApplication::clipboard()->text(), actual);
        const auto actualPath = dir.filePath("real-backend-fixture.txt");
        realLog->setTestPathSelector([&] { return actualPath; });
        QTest::mouseClick(real.findChild<QPushButton*>("exportLogButton"), Qt::LeftButton);
        QCOMPARE(read(actualPath), actual.toUtf8());
        QVERIFY(safe(QString::fromUtf8(read(actualPath))));
    }

    void recordTimeAndDpkgProgress()
    {
        Harness h;
        auto& view = *h.view;
        view.beginRound(1);
        view.appendDiagnostic(1, "before progress");
        const auto first = view.toPlainText();
        QTest::qWait(30);
        const auto progress = QStringLiteral("(正在读取数据库 ... 5%\r(正在读取数据库 ... 100%\r\n").toUtf8();
        for (char byte : progress)
            view.feed(1, Channel::Primary, QByteArray(1, byte));
        view.feed(1, Channel::Primary, "pass\rword=FAKE-PASS\r\ncompleted\r\n");
        view.endRound(1);
        QTRY_COMPARE(view.pendingUnits(), 0);
        const auto rows = view.toPlainText().split('\n');
        QCOMPARE(rows.size(), 5);
        QCOMPARE(rows.first(), first);
        QVERIFY(rows[1].left(25) != rows.first().left(25));
        QVERIFY(rows[1].endsWith(QStringLiteral("(正在读取数据库 ... 5%")));
        QVERIFY(rows[2].endsWith(QStringLiteral("(正在读取数据库 ... 100%")));
        QVERIFY(rows[3].endsWith(QStringLiteral("敏感诊断已抑制")));
        QVERIFY(rows[4].endsWith("completed"));
        QVERIFY(safe(view.toPlainText()));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto path = dir.filePath("progress.txt");
        view.setTestPathSelector([&] { return path; });
        QTest::mouseClick(h.button, Qt::LeftButton);
        QCOMPARE(read(path), view.toPlainText().toUtf8());
    }

    void boundsAndLongLines()
    {
        Harness h;
        auto& view = *h.view;
        view.beginRound(1);
        const QByteArray longLine = QByteArray(64 * 1024, 'L') + QStringLiteral("😀末尾").toUtf8();
        chunks(view, 1, longLine + '\n');
        QTRY_VERIFY_WITH_TIMEOUT(view.toPlainText().contains(QString::fromUtf8(longLine)), 5000);
        copyAll(view);
        QVERIFY(QApplication::clipboard()->text().contains(QString::fromUtf8(longLine)));
        QVERIFY(bounded(view));
        QTemporaryDir longExport;
        QVERIFY(longExport.isValid());
        const auto longPath = longExport.filePath("long.txt");
        view.setTestPathSelector([&] { return longPath; });
        QTest::mouseClick(h.button, Qt::LeftButton);
        QCOMPARE(read(longPath), view.toPlainText().toUtf8());
        QVERIFY(read(longPath).contains(longLine));
        // Fill below, then across the character cap independently of the block cap.
        for (int i = 0; i < 6; ++i)
        {
            chunks(view, 1, longLine + '\n');
            QTRY_COMPARE_WITH_TIMEOUT(view.pendingUnits(), 0, 5000);
            QVERIFY(bounded(view));
        }
        QVERIFY(!view.toPlainText().contains(Marker));
        for (int i = 0; i < 3; ++i)
        {
            chunks(view, 1, longLine + '\n');
            QTRY_COMPARE_WITH_TIMEOUT(view.pendingUnits(), 0, 5000);
            QVERIFY(bounded(view));
        }
        QVERIFY(view.toPlainText().contains(Marker));
        QVERIFY(completePairs(view.toPlainText()));
        QVERIFY(view.toPlainText().contains(Fake));
        view.feed(1, Channel::Primary, "password=FAKE-OVERSIZE");
        for (int i = 0; i < 132; ++i)
        {
            view.feed(1, Channel::Primary, QByteArray(4096, 'x'));
            QVERIFY(bounded(view));
            QVERIFY(safe(view.toPlainText()));
        }
        view.feed(1, Channel::Primary, "\nrecovered\n");
        view.endRound(1);
        QTRY_VERIFY(view.toPlainText().contains("recovered"));
        QVERIFY(view.toPlainText().contains(QStringLiteral("抑制")));
        QVERIFY(safe(view.toPlainText()) && bounded(view));

        LogView lines(Source::Fake);
        lines.beginRound(1);
        for (int i = 0; i < 4990; ++i)
            lines.feed(1, Channel::Primary, "line\n");
        QTRY_COMPARE_WITH_TIMEOUT(lines.document()->blockCount(), 4990, 6000);
        QVERIFY(!lines.toPlainText().contains(Marker));
        for (int i = 0; i < 30; ++i)
            lines.feed(1, Channel::Primary, "new line\n");
        QTRY_COMPARE_WITH_TIMEOUT(lines.pendingUnits(), 0, 5000);
        QCOMPARE(lines.document()->blockCount(), LogView::BlockLimit);
        QVERIFY(lines.toPlainText().startsWith(Marker));
        QVERIFY(bounded(lines));

        // A nearly capacity-sized record must survive multiple batches and retain
        // its source. Flood pending while it is partially displayed, then retain
        // only complete records and a marker.
        LogView nearCap(Source::Fake);
        nearCap.beginRound(1);
        const QByteArray almost = QByteArray(LogView::CharacterLimit - 1024, 'l')
            + QStringLiteral("😀end").toUtf8();
        chunks(nearCap, 1, almost + '\n');
        QTRY_VERIFY(nearCap.toPlainText().contains(QStringLiteral("😀end")));
        QVERIFY(nearCap.toPlainText().contains(QString::fromUtf8(almost)));
        QVERIFY(bounded(nearCap));
        nearCap.feed(1, Channel::Primary, "next record\n");
        QTRY_VERIFY(nearCap.toPlainText().endsWith("next record"));
        chunks(nearCap, 1, almost + '\n');
        QTRY_VERIFY(nearCap.pendingUnits() > 0 && nearCap.toPlainText().endsWith(QString(100, 'l')));
        for (int i = 0; i < 7000; ++i)
            nearCap.feed(1, Channel::Primary, "replacement record\n");
        QTRY_COMPARE_WITH_TIMEOUT(nearCap.pendingUnits(), 0, 5000);
        QVERIFY(nearCap.toPlainText().startsWith(Marker));
        QVERIFY(nearCap.toPlainText().endsWith("replacement record"));
        QVERIFY(bounded(nearCap) && completePairs(nearCap.toPlainText()));
        for (const auto& line : nearCap.toPlainText().split('\n'))
            QVERIFY(line.contains(Fake));
    }

    void roundsAndScroll()
    {
        Harness h;
        auto& view = *h.view;
        QVERIFY(view.toPlainText().isEmpty() && !h.button->isEnabled());
        QVERIFY(!view.placeholderText().isEmpty());
        view.beginRound(1);
        view.appendDiagnostic(1, "first");
        QTRY_VERIFY(view.toPlainText().contains("first") && h.button->isEnabled());
        const auto first = view.toPlainText();
        view.endRound(1);
        view.beginRound(2);
        view.feed(1, Channel::Primary, "STALE\n");
        for (int i = 0; i < 100; ++i)
            view.feed(2, Channel::Primary, QByteArray("row-") + QByteArray::number(i) + '\n');
        QTRY_VERIFY(view.toPlainText().contains("row-99"));
        QVERIFY(view.toPlainText().startsWith(first));
        QVERIFY(view.toPlainText().contains("task_id=1") && view.toPlainText().contains("task_id=2"));
        QVERIFY(!view.toPlainText().contains("STALE"));
        auto* bar = view.verticalScrollBar();
        QCOMPARE(bar->value(), bar->maximum());
        auto cursor = view.document()->find("row-30");
        QVERIFY(!cursor.isNull());
        view.setTextCursor(cursor);
        bar->setValue(25);
        const auto anchor = view.cursorForPosition(QPoint(1, 1)).block().text();
        view.feed(2, Channel::Primary, "later\n");
        QTRY_VERIFY(view.toPlainText().contains("later"));
        QCOMPARE(view.textCursor().selectedText(), QString("row-30"));
        QCOMPARE(view.cursorForPosition(QPoint(1, 1)).block().text(), anchor);
        // Trim the selected anchor, but do not jump to the tail.
        for (int i = 0; i < 5200; ++i)
            view.feed(2, Channel::Primary, "overflow\n");
        QTRY_COMPARE_WITH_TIMEOUT(view.pendingUnits(), 0, 6000);
        QVERIFY(view.toPlainText().startsWith(Marker));
        QVERIFY(!view.toPlainText().contains("row-30"));
        QVERIFY(bar->value() < bar->maximum());
        QVERIFY(!view.textCursor().hasSelection());
        bar->setValue(bar->maximum());
        view.feed(2, Channel::Primary, "last\n");
        QTRY_VERIFY(view.toPlainText().endsWith("last"));
        QCOMPARE(bar->value(), bar->maximum());
        QVERIFY(bounded(view));
        // When the selection and top visible block survive an eviction, their
        // content (not the obsolete numerical scroll offset) must stay put.
        auto surviving = view.document()->find("last");
        view.setTextCursor(surviving);
        bar->setValue(bar->maximum() - 20);
        const auto readingBlock = view.cursorForPosition(QPoint(1, 1)).block().text();
        view.feed(2, Channel::Primary, "after surviving selection\n");
        QTRY_VERIFY(view.toPlainText().endsWith("after surviving selection"));
        QCOMPARE(view.textCursor().selectedText(), QString("last"));
        QCOMPARE(view.cursorForPosition(QPoint(1, 1)).block().text(), readingBlock);
        QVERIFY(bar->value() < bar->maximum());
    }

    void reviewPemWhitespaceAndNesting_data()
    {
        QTest::addColumn<QByteArray>("input");
        QTest::addColumn<bool>("recovers");
        QTest::newRow("tab") << QByteArray("-----BEGIN\tRSA PRIVATE KEY-----\nFAKE-PEM-TAB\n-----END\tRSA PRIVATE KEY-----\n") << true;
        QTest::newRow("spaces") << QByteArray("-----BEGIN   RSA  PRIVATE KEY-----\nFAKE-PEM-SPACES\n-----END RSA PRIVATE KEY-----\n") << true;
        QTest::newRow("nested-same") << QByteArray("-----BEGIN RSA PRIVATE KEY-----\n-----BEGIN RSA PRIVATE KEY-----\nFAKE-PEM-INNER\n-----END RSA PRIVATE KEY-----\nFAKE-PEM-OUTER\n-----END RSA PRIVATE KEY-----\n") << true;
        QTest::newRow("nested-different") << QByteArray("-----BEGIN RSA PRIVATE KEY-----\n-----BEGIN EC PRIVATE KEY-----\nFAKE-PEM-INNER\n-----END RSA PRIVATE KEY-----\nFAKE-PEM-WRONG-END\n-----END EC PRIVATE KEY-----\nFAKE-PEM-OUTER\n-----END RSA PRIVATE KEY-----\n") << true;
        QTest::newRow("damaged-begin") << QByteArray("-----BEGIN RSA PRIVATE KEY-----\n-----BEGIN EC PRIVATE KEY--\n-----END RSA PRIVATE KEY-----\nFAKE-PEM-DAMAGED\n") << false;
        QTest::newRow("damaged-end") << QByteArray("-----BEGIN RSA PRIVATE KEY-----\n-----END RSA PRIVATE KEY----\nFAKE-PEM-DAMAGED\n-----END RSA PRIVATE KEY-----\n") << true;
    }

    void reviewPemWhitespaceAndNesting()
    {
        QFETCH(QByteArray, input);
        QFETCH(bool, recovers);
        Harness h;
        auto& view = *h.view;
        view.beginRound(1);
        for (char c : input)
            view.feed(1, Channel::Primary, QByteArray(1, c));
        view.feed(1, Channel::Primary, "PEM recovered\n");
        view.feed(1, Channel::Auxiliary, "other channel\n");
        view.endRound(1);
        QTRY_VERIFY(view.toPlainText().contains("other channel"));
        QVERIFY(safe(view.toPlainText()));
        QCOMPARE(view.toPlainText().contains("PEM recovered"), recovers);
        copyAll(view);
        QCOMPARE(QApplication::clipboard()->text(), view.toPlainText());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto path = dir.filePath("pem.txt");
        view.setTestPathSelector([&] { return path; });
        QTest::mouseClick(h.button, Qt::LeftButton);
        QCOMPARE(read(path), view.toPlainText().toUtf8());
        QVERIFY(safe(QString::fromUtf8(read(path))));
    }

    void reviewUnicodeSecrets_data()
    {
        QTest::addColumn<QString>("input");
        QTest::newRow("nbsp") << QStringLiteral("private\u00a0key=FAKE-PEM-NBSP");
        QTest::newRow("ideographic") << QStringLiteral("private\u3000key=FAKE-PEM-WIDE");
        QTest::newRow("line-separator") << QStringLiteral("private\u2028key=FAKE-PEM-LINE");
        QTest::newRow("paragraph-separator") << QStringLiteral("private\u2029key=FAKE-PEM-PARA");
        QTest::newRow("supplementary-format") << QStringLiteral("pass\U000e0001word=FAKE-PASS-FORMAT");
    }

    void reviewUnicodeSecrets()
    {
        QFETCH(QString, input);
        Harness h;
        auto& view = *h.view;
        view.beginRound(1);
        const auto bytes = input.toUtf8();
        for (char c : bytes)
            view.feed(1, Channel::Primary, QByteArray(1, c));
        view.finishChannel(1, Channel::Primary);
        view.appendDiagnostic(1, input);
        view.endRound(1);
        QTRY_COMPARE(view.pendingUnits(), 0);
        QVERIFY(safe(view.toPlainText()));
        QCOMPARE(view.toPlainText().count(QStringLiteral("敏感诊断已抑制")), 2);
        copyAll(view);
        QCOMPARE(QApplication::clipboard()->text(), view.toPlainText());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto path = dir.filePath("unicode.txt");
        view.setTestPathSelector([&] { return path; });
        QTest::mouseClick(h.button, Qt::LeftButton);
        QCOMPARE(read(path), view.toPlainText().toUtf8());
        QVERIFY(safe(QString::fromUtf8(read(path))));
    }

    void reviewEscapeAndSurrogatePairs()
    {
        LogView view(Source::Fake);
        view.beginRound(1);
        view.feed(1, Channel::Primary, "before\x1b");
        const auto emoji = QStringLiteral("😀").toUtf8();
        for (char c : emoji)
            view.feed(1, Channel::Primary, QByteArray(1, c));
        view.feed(1, Channel::Primary, "after\n");
        view.endRound(1);
        QVERIFY(completePairs(view.toPlainText()));
        QVERIFY(view.toPlainText().contains(QStringLiteral("before😀after")));
    }

    void reviewExactCharacterLimit_data()
    {
        QTest::addColumn<int>("delta");
        QTest::newRow("524000") << -2;
        QTest::newRow("below") << -1;
        QTest::newRow("exact") << 0;
        QTest::newRow("above") << 1;
    }

    void reviewExactCharacterLimit()
    {
        QFETCH(int, delta);
        LogView view(Source::Fake);
        view.beginRound(1);
        view.appendDiagnostic(1, "probe");
        const int prefix = view.toPlainText().size() - 5;
        const int markerUnits = (Marker + QStringLiteral("（模拟数据／非实测）\n")).size();
        const int maxBody = LogView::CharacterLimit - prefix - markerUnits - 1;
        const int size = delta == -2 ? 524000 : maxBody + delta;
        const QString body = QString(size - 2, 'q') + QStringLiteral("😀");
        chunks(view, 1, body.toUtf8());
        QVERIFY(bounded(view));
        view.endRound(1);
        QTRY_COMPARE_WITH_TIMEOUT(view.pendingUnits(), 0, 5000);
        QVERIFY(bounded(view) && completePairs(view.toPlainText()));
        if (delta <= 0)
        {
            QVERIFY(view.toPlainText().endsWith(body));
            if (delta == 0)
                QCOMPARE(view.document()->characterCount(), LogView::CharacterLimit);
        }
        else
        {
            QVERIFY(!view.toPlainText().contains(QString(100, 'q')));
            QVERIFY(view.toPlainText().contains(Marker));
        }
        qInfo() << "character boundary body=" << size << "max=" << maxBody;
    }

    void reviewImmediateTruncation()
    {
        Harness h;
        auto& view = *h.view;
        view.beginRound(1);
        view.feed(1, Channel::Primary, "password=FAKE-OVERSIZE");
        for (int i = 0; i < 132; ++i)
            view.feed(1, Channel::Primary, QByteArray(4096, 'x'));
        // No LF/EOF, no other record to trigger a queued batch.
        QTRY_VERIFY_WITH_TIMEOUT(view.toPlainText().startsWith(Marker), 500);
        QVERIFY(h.button->isEnabled() && bounded(view));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto path = dir.filePath("unfinished.txt");
        view.setTestPathSelector([&] { return path; });
        QTest::mouseClick(h.button, Qt::LeftButton);
        QCOMPARE(read(path), view.toPlainText().toUtf8());
        QVERIFY(safe(view.toPlainText()) && !view.toPlainText().contains(QString(100, 'x')));
        view.feed(1, Channel::Primary, "\nrecovered\n");
        view.endRound(1);
        QTRY_VERIFY(view.toPlainText().endsWith("recovered"));
        QVERIFY(view.toPlainText().startsWith(Marker));
    }

    void reviewOversizedPem_data()
    {
        QTest::addColumn<bool>("clearType");
        QTest::addColumn<bool>("late");
        QTest::newRow("early-known") << true << false;
        QTest::newRow("late-known") << true << true;
        QTest::newRow("late-unknown") << false << true;
    }

    void reviewOversizedPem()
    {
        QFETCH(bool, clearType);
        QFETCH(bool, late);
        LogView view(Source::Fake);
        view.beginRound(1);
        const QByteArray begin = clearType ? "-----BEGIN RSA PRIVATE KEY-----" : "-----BEGIN RSA PRIVATE KEY--";
        if (!late)
            view.feed(1, Channel::Primary, begin);
        for (int i = 0; i < 132; ++i)
        {
            view.feed(1, Channel::Primary, QByteArray(4096, 'x'));
            QVERIFY(bounded(view));
        }
        if (late)
            for (char c : begin)
                view.feed(1, Channel::Primary, QByteArray(1, c));
        view.feed(1, Channel::Primary, "\nFAKE-PEM-OVERFLOW\n-----END RSA PRIVATE KEY-----\nPEM recovered\n");
        view.endRound(1);
        QTRY_COMPARE(view.pendingUnits(), 0);
        QVERIFY(safe(view.toPlainText()));
        QCOMPARE(view.toPlainText().contains("PEM recovered"), clearType);
        QVERIFY(view.toPlainText().contains(Marker));
    }

    void pressureHeartbeatAndCopy()
    {
        Harness h;
        auto& view = *h.view;
        view.beginRound(1);
        QElapsedTimer clock;
        clock.start();
        QTimer heartbeat, producer;
        heartbeat.setInterval(20);
        producer.setInterval(1);
        int ticks = 0, presses = 0, keyCopies = 0, sent = 0, lines = 0, oversized = 0;
        bool done = false, limits = true, confidentiality = true, anchorHeld = true;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto duringPath = dir.filePath("during.txt");
        QByteArray duringSnapshot;
        bool duringSaved = false;
        bool duringSequence = false;
        QStringList expected;
        qint64 lastTick = 0, maxGap = 0;
        QPushButton action("fixture action", &h);
        h.layout()->addWidget(&action);
        action.show();
        connect(&action, &QPushButton::clicked, &h, [&] { ++presses; });
        connect(&heartbeat, &QTimer::timeout, &h, [&] {
            ++ticks;
            const auto now = clock.elapsed();
            maxGap = qMax(maxGap, now - lastTick);
            lastTick = now;
            if (oversized > 1 && !duringSaved)
            {
                view.setTestPathSelector([&] {
                    duringSnapshot = view.toPlainText().toUtf8();
                    return duringPath;
                });
                QTest::mouseClick(h.button, Qt::LeftButton);
                duringSaved = !duringSnapshot.isEmpty() && read(duringPath) == duringSnapshot;
                duringSequence = retainedSuffix(QString::fromUtf8(duringSnapshot), expected);
                confidentiality &= safe(QString::fromUtf8(duringSnapshot));
            }
            if (ticks % 5 == 1 && !view.toPlainText().isEmpty())
            {
                copyAll(view);
                const auto copied = QApplication::clipboard()->text();
                if (!copied.isEmpty() && copied == view.toPlainText() && safe(copied))
                    ++keyCopies;
                QTest::keyClick(&action, Qt::Key_Space);
                view.verticalScrollBar()->setValue(0);
            }
            limits &= bounded(view);
            confidentiality &= safe(view.toPlainText());
        });
        connect(&producer, &QTimer::timeout, &h, [&] {
            if (lines < 6400)
            {
                QByteArray data;
                for (int n = 0; n < 10; ++n, ++lines)
                {
                    const auto record = QByteArray("fixture-") + QByteArray::number(lines) + ':' + QByteArray(330, 'a');
                    data += record + '\n';
                    expected.append(QString::fromLatin1(record));
                }
                expected.append(QStringLiteral("敏感诊断已抑制"));
                view.feed(1, Channel::Primary, data);
                sent += data.size();
                view.feed(1, Channel::Auxiliary, "to");
                view.feed(1, Channel::Auxiliary, "ken=FAKE-TOKEN\n");
            }
            else if (oversized < 132)
            {
                if (oversized == 0)
                    view.feed(1, Channel::Primary, "password=FAKE-OVERSIZE");
                view.feed(1, Channel::Primary, QByteArray(4096, 'x'));
                ++oversized;
                sent += 4096;
            }
            else
            {
                expected << QStringLiteral("超长诊断已抑制") << QStringLiteral("pressure complete");
                view.feed(1, Channel::Primary, "\npressure complete\n");
                view.endRound(1);
                producer.stop();
                done = true;
            }
            limits &= bounded(view);
            if (ticks > 5 && view.verticalScrollBar()->maximum() > 10)
                anchorHeld &= view.verticalScrollBar()->value() < view.verticalScrollBar()->maximum();
        });
        heartbeat.start();
        producer.start();
        QTRY_VERIFY_WITH_TIMEOUT(done, 27000);
        QTRY_COMPARE_WITH_TIMEOUT(view.pendingUnits(), 0, 2500);
        QVERIFY(clock.elapsed() < 30000);
        QVERIFY(sent >= 2 * 1024 * 1024 && lines >= 6000 && oversized == 132);
        QVERIFY(ticks >= 5 && presses >= 1 && keyCopies >= 1 && maxGap < 1000);
        QVERIFY(duringSaved && duringSequence && !duringSnapshot.contains("pressure complete"));
        QCOMPARE(read(duringPath), duringSnapshot);
        QVERIFY(limits && bounded(view) && confidentiality && anchorHeld);
        const auto final = view.toPlainText();
        QVERIFY(final.startsWith(Marker) && final.endsWith("pressure complete"));
        QVERIFY(final.contains(Fake) && final.contains(QStringLiteral("抑制")));
        QVERIFY(safe(final) && completePairs(final));
        QVERIFY(retainedSuffix(final, expected));
        copyAll(view);
        QCOMPARE(QApplication::clipboard()->text(), final);
        const auto output = dir.filePath("pressure.txt");
        view.setTestPathSelector([&] { return output; });
        QTest::mouseClick(h.button, Qt::LeftButton);
        QCOMPARE(read(output), final.toUtf8());
        QVERIFY(QDir().mkpath("../test/log-fixtures"));
        QVERIFY(QFile::copy(output, samplePath("pressure.txt")));
        QVERIFY(QFile::copy(duringPath, samplePath("pressure-during.txt")));
        // Let the timer observe the entire final drain/copy/export/evidence path.
        const int beforeLastTick = ticks;
        QTRY_VERIFY_WITH_TIMEOUT(ticks > beforeLastTick, 1000);
        heartbeat.stop();
        QVERIFY(clock.elapsed() < 30000 && maxGap < 1000);
        QVERIFY(limits && confidentiality && bounded(view));
        QCOMPARE(read(output), final.toUtf8());
        qInfo() << "synthetic pressure bytes=" << sent << "lines=" << lines << "oversized chunks=" << oversized
                << "elapsed ms=" << clock.elapsed() << "20ms heartbeat=" << ticks << "max gap ms=" << maxGap
                << "button keys=" << presses
                << "copy keys=" << keyCopies << "retained units=" << final.size() << "blocks=" << view.document()->blockCount()
                << "max batch=" << view.largestBatch();
    }

    void exportSnapshotsAndFailures()
    {
        Harness h;
        auto& view = *h.view;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto path = dir.filePath(QStringLiteral("检测 日志.txt"));
        int calls = 0;
        view.setTestPathSelector([&] { ++calls; return path; });
        view.exportLog();
        QCOMPARE(calls, 0);
        QVERIFY(!QFile::exists(path));
        view.beginRound(1);
        for (int i = 0; i < 5200; ++i)
            view.feed(1, Channel::Primary, "fixture row\n");
        view.feed(1, Channel::Primary, "token=FAKE-TOKEN\n");
        view.feed(1, Channel::Primary, QStringLiteral("中文😀\n").toUtf8());
        QTRY_VERIFY(h.button->isEnabled());
        QByteArray snapshot;
        view.setTestPathSelector([&] {
            // Snapshot must already match the retained visible text at picker invocation.
            snapshot = view.toPlainText().toUtf8();
            view.feed(1, Channel::Primary, "after click\n");
            view.feed(1, Channel::Primary, "password=FAKE-PASS");
            return path;
        });
        QTest::mouseClick(h.button, Qt::LeftButton);
        QVERIFY(!snapshot.isEmpty() && snapshot.contains(Marker.toUtf8()) && snapshot.contains(Fake.toUtf8()));
        QVERIFY(snapshot.contains(QStringLiteral("中文😀").toUtf8()));
        QCOMPARE(read(path), snapshot);
        QVERIFY(safe(QString::fromUtf8(snapshot)));
        QTRY_VERIFY(view.toPlainText().contains("after click"));
        QVERIFY(safe(view.toPlainText()));
        view.endRound(1);
        QTRY_COMPARE(view.pendingUnits(), 0);
        QVERIFY(safe(view.toPlainText()));
        QVERIFY(h.feedback->text().contains(QStringLiteral("日志已导出：") + path));
        QVERIFY(QDir().mkpath("../test/log-fixtures"));
        QVERIFY(QFile::copy(path, samplePath("snapshot.txt")));
        // Exercise both negative picker outcomes; offscreen does not certify native dialogs.
        const auto sentinelPath = dir.filePath("old.txt");
        const QByteArray sentinel("old file sentinel");
        QVERIFY(write(sentinelPath, sentinel));
        const auto sentinelHash = QCryptographicHash::hash(sentinel, QCryptographicHash::Sha256);
        const auto cancelledPath = dir.filePath("cancelled.txt");
        view.setTestPathSelector([&] {
            ++calls;
            return QString(); // Cancel before accepting a new file name.
        });
        QTest::mouseClick(h.button, Qt::LeftButton);
        QCOMPARE(calls, 1);
        QVERIFY(!QFile::exists(cancelledPath));
        QVERIFY(!h.feedback->isVisible());
        view.setTestPathSelector([&] {
            ++calls;
            return QString(); // Refuse confirmation for the existing sentinel.
        });
        QTest::mouseClick(h.button, Qt::LeftButton);
        QCOMPARE(calls, 2);
        QCOMPARE(read(sentinelPath), sentinel);
        QCOMPARE(read(path), snapshot);
        QVERIFY(!h.feedback->isVisible());
        view.setTestPathSelector([&] { return dir.filePath("missing/never.txt"); });
        QTest::mouseClick(h.button, Qt::LeftButton);
        QVERIFY(!QFile::exists(dir.filePath("missing/never.txt")));
        QVERIFY(h.feedback->text().contains(QStringLiteral("日志导出失败")));
        view.setTestPathSelector([&] { return sentinelPath; });
        view.failNextCommitForTest();
        QTest::mouseClick(h.button, Qt::LeftButton);
        QCOMPARE(read(sentinelPath), sentinel);
        QCOMPARE(QCryptographicHash::hash(read(sentinelPath), QCryptographicHash::Sha256), sentinelHash);
        QVERIFY(h.feedback->text().contains(QStringLiteral("日志导出失败")));
        QVERIFY(!h.feedback->text().contains(QStringLiteral("日志已导出")));
        QTest::mouseClick(h.button, Qt::LeftButton);
        QCOMPARE(read(sentinelPath), view.toPlainText().toUtf8());
        QVERIFY(h.feedback->text().contains(QStringLiteral("日志已导出：") + sentinelPath));
        QVERIFY(safe(view.toPlainText()));
        QVERIFY(safe(QString::fromUtf8(read(sentinelPath))));
        qInfo() << "synthetic UTF-8 snapshot bytes=" << snapshot.size() << "cancel/refuse/open/commit/overwrite checked"
                << "old SHA256=" << sentinelHash.toHex();
    }
    void reviewFrameSeparators_data()
    {
        QTest::addColumn<int>("character");
        QTest::newRow("begin-frame") << 0xfdd0;
        QTest::newRow("end-frame") << 0xfdd1;
    }

    void reviewFrameSeparators()
    {
        QFETCH(int, character);
        LogView view(Source::Fake);
        view.beginRound(1);
        chunks(view, 1, QString(5001, QChar(character)).toUtf8());
        view.endRound(1);
        QTRY_COMPARE(view.pendingUnits(), 0);
        QCOMPARE(view.document()->blockCount(), 1);
        QVERIFY(bounded(view));
        QVERIFY(view.toPlainText().endsWith(QString(5001, QChar::ReplacementCharacter)));
    }

};
QTEST_MAIN(LogTest)
#include "test_log.moc"
