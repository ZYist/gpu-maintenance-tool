#include "platform/SystemInfo.h"

#include <QTemporaryDir>
#include <QtTest>

// 以下全部为规则 fixture（非现场实测），不读写真实系统配置。
class FailingReadFile : public QFile
{
public:
    using QFile::QFile;
protected:
    qint64 readData(char*, qint64) override { return -1; }
};

class SystemTest : public QObject
{
    Q_OBJECT
private slots:
    void osAliasesAndVersions_data()
    {
        QTest::addColumn<QString>("fields");
        QTest::addColumn<QString>("version");
        QTest::addColumn<QString>("family");
        const QStringList kylinAliases = {"kylin", "kylin-desktop"};
        const QStringList uosAliases = {"uos", "uniontech", "uniontechos"};
        for (const auto& alias : kylinAliases + uosAliases)
        {
            const bool kylin = kylinAliases.contains(alias);
            const QString version = kylin ? "V10" : "20";
            const QString family = kylin ? "kylin" : "uos";
            QTest::newRow(qPrintable("fixture-id-" + alias)) << ("ID=" + alias.toUpper()) << version << family;
            QTest::newRow(qPrintable("fixture-like-" + alias))
                << ("ID=debian\nID_LIKE='debian\t" + alias.toUpper() + "  linux'") << version << family;
        }
        QTest::newRow("fixture-pretty-kylin") << QString("PRETTY_NAME='Desktop KYLIN Edition'") << QString("v10") << QString("kylin");
        QTest::newRow("fixture-pretty-chinese") << QStringLiteral("PRETTY_NAME='银河麒麟桌面'") << QString("10") << QString("kylin");
        QTest::newRow("fixture-pretty-uos") << QString("PRETTY_NAME='Desktop UOS Edition'") << QString("20") << QString("uos");
        QTest::newRow("fixture-pretty-uniontech") << QString("PRETTY_NAME='Desktop UNIONTECH Edition'") << QString("20") << QString("uos");
        for (const auto& version : QStringList{"V10", "v10.1", "10", "10.3", "V100", "V10SP1", "", "100"})
        {
            const bool valid = QStringList{"V10", "v10.1", "10", "10.3"}.contains(version);
            QTest::newRow(qPrintable("fixture-kylin-version-" + (version.isEmpty() ? "empty" : version)))
                << QString("ID=kylin") << version << (valid ? QString("kylin") : QString());
        }
        for (const auto& version : QStringList{"20", "20.1", "V20", "200", ""})
        {
            const bool valid = version == "20" || version == "20.1";
            QTest::newRow(qPrintable("fixture-uos-version-" + (version.isEmpty() ? "empty" : version)))
                << QString("ID=uos") << version << (valid ? QString("uos") : QString());
        }
        QTest::newRow("fixture-like-notkylin") << QString("ID_LIKE=notkylin") << QString("10") << QString();
        QTest::newRow("fixture-name-only") << QString("NAME='Kylin UOS'") << QString("10") << QString();
        QTest::newRow("fixture-unknown-id") << QString("ID=debian") << QString("10") << QString();
        QTest::newRow("fixture-conflicting-id-like") << QString("ID=kylin\nID_LIKE=uos") << QString("10") << QString();
        QTest::newRow("fixture-conflicting-pretty") << QString("ID=uos\nPRETTY_NAME=Kylin") << QString("20") << QString();
        QTest::newRow("fixture-conflicting-pretty-alone") << QString("PRETTY_NAME='Kylin UOS'") << QString("10") << QString();
    }

    void osAliasesAndVersions()
    {
        QFETCH(QString, fields);
        QFETCH(QString, version);
        QFETCH(QString, family);
        const auto os = SystemInfo::parseOsRelease((fields + "\nVERSION_ID=" + version).toUtf8());
        QCOMPARE(os.version, version);
        QCOMPARE(os.family, family);
        QCOMPARE(os.errors.isEmpty(), !family.isEmpty());
        QCOMPARE(SystemInfo::firstTarget(os, "x86_64", "amd64"), family == "kylin");
    }

    void architecturePairs_data()
    {
        QTest::addColumn<QByteArray>("cpuOutput");
        QTest::addColumn<QByteArray>("debOutput");
        QTest::addColumn<QString>("rawCpu");
        QTest::addColumn<QString>("normalized");
        QTest::addColumn<QString>("deb");
        QTest::addColumn<bool>("paired");
        QTest::newRow("fixture-x86") << QByteArray("x86_64\n") << QByteArray("amd64\n") << QString("x86_64") << QString("x86_64") << QString("amd64") << true;
        QTest::newRow("fixture-x86-alias-crlf") << QByteArray("amd64\r\n") << QByteArray("amd64\r\n") << QString("amd64") << QString("x86_64") << QString("amd64") << true;
        QTest::newRow("fixture-arm") << QByteArray("aarch64") << QByteArray("arm64") << QString("aarch64") << QString("aarch64") << QString("arm64") << true;
        QTest::newRow("fixture-arm-alias") << QByteArray("arm64\n") << QByteArray("arm64\n") << QString("arm64") << QString("aarch64") << QString("arm64") << true;
        QTest::newRow("fixture-loongarch") << QByteArray("loongarch64\n") << QByteArray("loongarch64\n") << QString("loongarch64") << QString("loongarch64") << QString("loongarch64") << true;
        QTest::newRow("fixture-mismatch-x86-arm") << QByteArray("x86_64") << QByteArray("arm64") << QString("x86_64") << QString("x86_64") << QString("arm64") << false;
        QTest::newRow("fixture-mismatch-arm-loong") << QByteArray("aarch64") << QByteArray("loongarch64") << QString("aarch64") << QString("aarch64") << QString("loongarch64") << false;
        QTest::newRow("fixture-mismatch-loong-x86") << QByteArray("loongarch64") << QByteArray("amd64") << QString("loongarch64") << QString("loongarch64") << QString("amd64") << false;
        QTest::newRow("fixture-unknown-cpu") << QByteArray("riscv64") << QByteArray("amd64") << QString("riscv64") << QString() << QString("amd64") << false;
        QTest::newRow("fixture-unknown-deb") << QByteArray("x86_64") << QByteArray("x86_64") << QString("x86_64") << QString("x86_64") << QString("x86_64") << false;
        QTest::newRow("fixture-empty-cpu") << QByteArray() << QByteArray("amd64") << QString() << QString() << QString("amd64") << false;
        QTest::newRow("fixture-empty-deb") << QByteArray("x86_64") << QByteArray("\n") << QString("x86_64") << QString("x86_64") << QString() << false;
        QTest::newRow("fixture-extra-cpu-line") << QByteArray("x86_64\nextra\n") << QByteArray("amd64") << QString() << QString() << QString("amd64") << false;
        QTest::newRow("fixture-extra-deb-token") << QByteArray("x86_64") << QByteArray("amd64 arm64") << QString("x86_64") << QString("x86_64") << QString() << false;
        QTest::newRow("fixture-nul-cpu") << QByteArray("x86_64\0extra", 12) << QByteArray("amd64") << QString() << QString() << QString("amd64") << false;
        QTest::newRow("fixture-nul-deb") << QByteArray("x86_64") << QByteArray("amd64\0extra", 11) << QString("x86_64") << QString("x86_64") << QString() << false;
        QTest::newRow("fixture-output-limit") << QByteArray(SystemInfo::OutputLimit + 1, 'a') << QByteArray("amd64") << QString() << QString() << QString("amd64") << false;
    }

    void architecturePairs()
    {
        QFETCH(QByteArray, cpuOutput);
        QFETCH(QByteArray, debOutput);
        QFETCH(QString, rawCpu);
        QFETCH(QString, normalized);
        QFETCH(QString, deb);
        QFETCH(bool, paired);
        const auto raw = SystemInfo::architectureToken(cpuOutput);
        const auto cpu = SystemInfo::normalizeCpu(raw);
        const auto actualDeb = SystemInfo::architectureToken(debOutput);
        QCOMPARE(raw, rawCpu);
        QCOMPARE(cpu, normalized);
        QCOMPARE(actualDeb, deb);
        QCOMPARE(SystemInfo::architectureMatches(cpu, actualDeb), paired);
        for (const auto& fields : {QByteArray("ID=kylin\nVERSION_ID=V10"), QByteArray("ID=uos\nVERSION_ID=20")})
        {
            const auto os = SystemInfo::parseOsRelease(fields);
            QVERIFY(os.errors.isEmpty());
            QCOMPARE(SystemInfo::firstTarget(os, cpu, actualDeb), os.family == "kylin" && paired && cpu == "x86_64");
        }
    }

    void literalOsRelease_data()
    {
        QTest::addColumn<QByteArray>("bytes");
        QTest::addColumn<QString>("name");
        QTest::addColumn<QString>("version");
        QTest::addColumn<bool>("valid");
        QTest::newRow("fixture-quotes-crlf-no-final-newline") << QByteArray("# ignore\r\nID='kylin'\r\nPRETTY_NAME=\"Kylin = Desktop\"\r\nVERSION_ID='V10.1'") << QString("Kylin = Desktop") << QString("V10.1") << true;
        QTest::newRow("fixture-duplicate-last-wins") << QByteArray("ID=uos\nID=kylin\nPRETTY_NAME=UOS\nPRETTY_NAME=Kylin\nVERSION_ID=20\nVERSION_ID=V10\nUNKNOWN=\"bad") << QString("Kylin") << QString("V10") << true;
        QTest::newRow("fixture-name-display-fallback") << QByteArray("ID=kylin\nNAME='Desktop Name'\nVERSION_ID=10") << QString("Desktop Name") << QString("10") << true;
        QTest::newRow("fixture-missing-version") << QByteArray("ID=kylin\nPRETTY_NAME=Kylin") << QString("Kylin") << QString() << false;
        QTest::newRow("fixture-unclosed-quote") << QByteArray("ID=kylin\nVERSION_ID=\"V10\nPRETTY_NAME=Kylin") << QString("Kylin") << QString() << false;
        QTest::newRow("fixture-mismatched-quotes") << QByteArray("ID=kylin\nVERSION_ID='V10\"\nPRETTY_NAME=Kylin") << QString("Kylin") << QString() << false;
        QTest::newRow("fixture-embedded-unescaped-quote") << QByteArray("ID=kylin\nVERSION_ID=\"10.\"evil\"\nPRETTY_NAME=Kylin") << QString("Kylin") << QString() << false;
        QTest::newRow("fixture-unquoted-embedded-quote") << QByteArray("ID=kylin\nVERSION_ID=10.a\"b\nPRETTY_NAME=Kylin") << QString("Kylin") << QString() << false;
        QTest::newRow("fixture-escaped-quote-literal") << QByteArray("ID=kylin\nVERSION_ID=10\nPRETTY_NAME=\"Kylin \\\"Desktop\\\"\"") << QString("Kylin \\\"Desktop\\\"") << QString("10") << true;
        QTest::newRow("fixture-escaped-closing-quote") << QByteArray("ID=kylin\nVERSION_ID=\"10.\\\"\nPRETTY_NAME=Kylin") << QString("Kylin") << QString() << false;
        QTest::newRow("fixture-invalid-id-retain-version") << QByteArray("ID=\"kylin\nVERSION_ID=10\nNAME=Desktop") << QString("Desktop") << QString("10") << false;
        QTest::newRow("fixture-invalid-last-duplicate") << QByteArray("ID=kylin\nVERSION_ID=10\nVERSION_ID=\"10\nPRETTY_NAME=Kylin") << QString("Kylin") << QString() << false;
        QTest::newRow("fixture-control-byte") << QByteArray("ID=kylin\nVERSION_ID=10.\x1b\nPRETTY_NAME=Kylin") << QString("Kylin") << QString() << false;
        QTest::newRow("fixture-nul-byte") << (QByteArray("ID=kylin\nVERSION_ID=10") + '\0' + "extra\nPRETTY_NAME=Kylin") << QString("Kylin") << QString() << false;
        QTest::newRow("fixture-invalid-utf8") << QByteArray("ID=kylin\nVERSION_ID=10.\xff\nPRETTY_NAME=Kylin") << QString("Kylin") << QString() << false;
        QTest::newRow("fixture-conflict") << QByteArray("ID=kylin\nPRETTY_NAME=UOS\nVERSION_ID=10") << QString("UOS") << QString("10") << false;
        QTest::newRow("fixture-malicious-literal") << QByteArray() << QString() << QString("10") << true;
    }

    void literalOsRelease()
    {
        QFETCH(QByteArray, bytes);
        QFETCH(QString, name);
        QFETCH(QString, version);
        QFETCH(bool, valid);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString sentinel = dir.filePath("sentinel");
        if (bytes.isEmpty())
        {
            name = "Kylin $(touch " + sentinel + ") `touch " + sentinel + "` <b>literal</b>";
            bytes = ("ID=kylin\nVERSION_ID=10\nPRETTY_NAME=\"" + name + "\"").toUtf8();
        }
        QFile file(dir.filePath("os-release"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(bytes), qint64(bytes.size()));
        file.close();
        const auto os = SystemInfo::readOsRelease(file.fileName());
        QCOMPARE(os.name, name);
        QCOMPARE(os.version, version);
        QCOMPARE(os.errors.isEmpty(), valid);
        QCOMPARE(SystemInfo::firstTarget(os, "x86_64", "amd64"), valid);
        QVERIFY(!QFile::exists(sentinel));
    }

    void readErrorsAndLimits_data()
    {
        QTest::addColumn<QString>("kind");
        QTest::newRow("fixture-missing") << QString("missing");
        QTest::newRow("fixture-directory") << QString("directory");
        QTest::newRow("fixture-unreadable") << QString("unreadable");
        QTest::newRow("fixture-read-failure") << QString("read-failure");
        QTest::newRow("fixture-exact-limit") << QString("exact");
        QTest::newRow("fixture-over-limit") << QString("over");
        QTest::newRow("fixture-empty-file") << QString("empty");
    }

    void readErrorsAndLimits()
    {
        QFETCH(QString, kind);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath("os-release");
        if (kind == "directory")
            QVERIFY(QDir().mkdir(path));
        else if (kind != "missing")
        {
            QByteArray contents = "ID=kylin\nVERSION_ID=10\nPRETTY_NAME=Kylin\n#";
            if (kind == "exact" || kind == "over")
                contents.append(QByteArray(SystemInfo::FileLimit - contents.size() + (kind == "over" ? 1 : 0), 'x'));
            else if (kind == "empty")
                contents.clear();
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write(contents), qint64(contents.size()));
            file.close();
            if (kind == "unreadable")
            {
                QVERIFY(file.setPermissions(QFileDevice::WriteOwner));
                QVERIFY(!file.open(QIODevice::ReadOnly));
            }
        }
        SystemInfo::OsRelease os;
        if (kind == "read-failure")
        {
            FailingReadFile file(path);
            QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Unbuffered));
            os = SystemInfo::readOsRelease(file);
            QVERIFY(os.errors.contains(QStringLiteral("os-release 读取失败")));
        }
        else
            os = SystemInfo::readOsRelease(path);
        const bool valid = kind == "exact";
        QCOMPARE(os.name, valid ? QString("Kylin") : QString());
        QCOMPARE(os.version, valid ? QString("10") : QString());
        QCOMPARE(os.errors.isEmpty(), valid);
        QCOMPARE(SystemInfo::firstTarget(os, "x86_64", "amd64"), valid);
    }
};

QTEST_APPLESS_MAIN(SystemTest)
#include "test_system.moc"
