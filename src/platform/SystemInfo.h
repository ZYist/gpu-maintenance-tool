#pragma once

#include <QFile>
#include <QFileInfo>
#include <QMap>
#include <QRegularExpression>
#include <QStringList>

namespace SystemInfo
{
constexpr int FileLimit = 64 * 1024;
constexpr int OutputLimit = 4096;

struct OsRelease
{
    QString name;
    QString version;
    QString family;
    QStringList errors;
};

inline OsRelease parseOsRelease(const QByteArray& bytes)
{
    OsRelease result;
    if (bytes.size() > FileLimit)
    {
        result.errors << QStringLiteral("os-release 超过 64 KiB");
        return result;
    }
    QMap<QString, QString> fields;
    const QStringList keys = {"ID", "ID_LIKE", "PRETTY_NAME", "NAME", "VERSION_ID"};
    for (QString line : QString::fromUtf8(bytes.constData(), bytes.size()).split('\n'))
    {
        if (line.endsWith('\r'))
            line.chop(1);
        if (line.trimmed().isEmpty() || line.trimmed().startsWith('#'))
            continue;
        const int equals = line.indexOf('=');
        const QString key = equals < 0 ? line : line.left(equals);
        if (!keys.contains(key))
            continue;
        QString value = equals < 0 ? QString() : line.mid(equals + 1);
        bool valid = equals >= 0;
        if (value.startsWith('"') || value.startsWith('\''))
        {
            const QChar quote = value.front();
            int end = 1;
            for (; end < value.size(); ++end)
            {
                if (value.at(end) == quote)
                    break;
                if (quote == '"' && value.at(end) == '\\')
                    ++end;
            }
            valid = end == value.size() - 1 && value.at(end) == quote;
            if (valid)
                value = value.mid(1, value.size() - 2);
        }
        else if (value.contains('"') || value.contains('\''))
            valid = false;
        for (QChar ch : value)
        {
            if ((ch.category() == QChar::Other_Control && ch != '\t') || ch.category() == QChar::Other_Format
                || ch == QChar::ReplacementCharacter || ch.category() == QChar::Separator_Line
                || ch.category() == QChar::Separator_Paragraph)
                valid = false;
        }
        if (!valid)
        {
            fields.remove(key);
            result.errors << QStringLiteral("os-release 字段畸形：") + key;
        }
        else
            fields[key] = value;
    }
    result.name = fields.value("PRETTY_NAME");
    if (result.name.isEmpty())
        result.name = fields.value("NAME");
    if (result.name.isEmpty())
        result.name = fields.value("ID");
    result.version = fields.value("VERSION_ID");
    const QStringList aliases = fields.value("ID_LIKE").toLower().split(
        QRegularExpression(QStringLiteral("\\s+")), QString::SkipEmptyParts);
    const QString pretty = fields.value("PRETTY_NAME").toLower();
    QStringList tokens = aliases;
    tokens << fields.value("ID").toLower();
    const bool kylin = tokens.contains("kylin") || tokens.contains("kylin-desktop")
        || pretty.contains("kylin") || pretty.contains(QStringLiteral("麒麟"));
    const bool uos = tokens.contains("uos") || tokens.contains("uniontech")
        || tokens.contains("uniontechos") || pretty.contains("uos") || pretty.contains("uniontech");
    const QString version = result.version.toLower();
    if (kylin == uos)
        result.errors << QStringLiteral("系统识别未知或冲突");
    else if (kylin && (version == "v10" || version.startsWith("v10.")
                       || version == "10" || version.startsWith("10.")))
        result.family = "kylin";
    else if (uos && (version == "20" || version.startsWith("20.")))
        result.family = "uos";
    else
        result.errors << QStringLiteral("系统版本不支持（仅识别麒麟 V10 或 UOS 20）");
    return result;
}

inline OsRelease readOsRelease(QFile& file)
{
    QByteArray bytes(FileLimit + 1, '\0');
    const qint64 count = file.read(bytes.data(), bytes.size());
    if (count < 0 || file.error() != QFileDevice::NoError)
        return {{}, {}, {}, {QStringLiteral("os-release 读取失败")}};
    bytes.resize(static_cast<int>(count));
    return parseOsRelease(bytes);
}

inline OsRelease readOsRelease(const QString& path = QStringLiteral("/etc/os-release"))
{
    if (!QFileInfo(path).isFile())
        return {{}, {}, {}, {QStringLiteral("os-release 缺失或不是普通文件")}};
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {{}, {}, {}, {QStringLiteral("os-release 无法打开")}};
    return readOsRelease(file);
}

inline QString architectureToken(const QByteArray& bytes)
{
    if (bytes.size() > OutputLimit)
        return {};
    QByteArray value = bytes;
    if (value.endsWith('\n'))
        value.chop(1);
    if (value.endsWith('\r'))
        value.chop(1);
    static const QRegularExpression token(QStringLiteral("\\A[A-Za-z0-9_][A-Za-z0-9_-]*\\z"));
    const QString text = QString::fromLatin1(value.constData(), value.size());
    return token.match(text).hasMatch() ? text : QString();
}

inline QString normalizeCpu(const QString& cpu)
{
    if (cpu == "x86_64" || cpu == "amd64")
        return "x86_64";
    if (cpu == "aarch64" || cpu == "arm64")
        return "aarch64";
    return cpu == "loongarch64" ? cpu : QString();
}

inline bool architectureMatches(const QString& cpu, const QString& deb)
{
    return (cpu == "x86_64" && deb == "amd64") || (cpu == "aarch64" && deb == "arm64")
        || (cpu == "loongarch64" && deb == "loongarch64");
}

inline bool firstTarget(const OsRelease& os, const QString& cpu, const QString& deb)
{
    return os.errors.isEmpty() && os.family == "kylin" && cpu == "x86_64" && deb == "amd64";
}
} // namespace SystemInfo
