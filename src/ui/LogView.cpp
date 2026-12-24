#include "ui/LogView.h"

#include <QAbstractButton>
#include <QApplication>
#include <QDateTime>
#include <QFileDialog>
#include <QFontDatabase>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScrollBar>
#include <QTextBlock>
#include <QTextCursor>
#include <QThread>

namespace
{
const auto FakeMark = QStringLiteral("模拟数据／非实测");
const auto Truncation = QStringLiteral("日志已达到保留上限，较早记录已丢弃。");
const auto Suppressed = QStringLiteral("敏感诊断已抑制");
const auto Oversized = QStringLiteral("超长诊断已抑制");
const auto RegexOptions = QRegularExpression::CaseInsensitiveOption
    | QRegularExpression::UseUnicodePropertiesOption;
const QRegularExpression Secret(QStringLiteral("password|passwd|token|private[\\s_-]*key|密码|私钥|口令"), RegexOptions);
const auto PemHead = QStringLiteral("-----BEGIN");
// Accept normalized PEM labels; anything ambiguous remains suppressed until EOF.
const QRegularExpression PemType(QStringLiteral("^[A-Z0-9]+(?: [A-Z0-9]+)*$"), RegexOptions);
const QRegularExpression PemEnd(QStringLiteral("^-----END ([A-Z0-9]+(?: [A-Z0-9]+)*)-----$"), RegexOptions);
constexpr int PemTypeLimit = 64;
constexpr int PemDepthLimit = 8;

// 仅翻译已有的固定诊断格式，不从退出码或关键词推断业务检查通过。
QString summarizeRecord(const QString& record)
{
    static const QRegularExpression prefix(QStringLiteral(
        R"(^\[\d{4}-\d{2}-\d{2}T(\d{2}:\d{2}:\d{2})\.\d{3}(?:Z|[+-]\d{2}:\d{2})?\] \[(真实|模拟数据／非实测)\] \[task_id=\d+\] (.*)$)"));
    const auto match = prefix.match(record);
    if (!match.hasMatch()) return record; // 保留截断提示等非普通记录。
    const auto head = '[' + match.captured(1) + QStringLiteral("] ")
        + (match.captured(2) == FakeMark ? QStringLiteral("[模拟数据／非实测] ") : QString());
    QString message = match.captured(3);
    // 超长技术记录以明确提示引导至可换行的完整日志，避免在单次批处理中重复排版数十万字符。
    if (message.size() > 8192)
    {
        int length = 8192;
        if (message.at(length - 1).isHighSurrogate()) --length;
        return head + message.left(length) + QStringLiteral("…（本条摘要已省略后续内容，请查看完整日志）");
    }
    static const QRegularExpression query(QStringLiteral(R"(^(uname|dpkg) rc=(-?\d+)：(.*)$)"));
    const auto result = query.match(message);
    QStringList rows;
    if (result.hasMatch())
    {
        const auto label = result.captured(1) == "uname" ? QStringLiteral("系统架构") : QStringLiteral("DEB 架构");
        message = result.captured(3);
        const auto suffix = QStringLiteral("；stderr 已抑制");
        const bool suppressed = message.endsWith(suffix);
        if (suppressed) message.chop(suffix.size());
        const bool known = result.captured(1) == "uname" ? QStringList{"x86_64", "aarch64", "loongarch64"}.contains(message)
            : QStringList{"amd64", "arm64", "loongarch64"}.contains(message);
        const bool failed = result.captured(2) != "0" || (message != QStringLiteral("未知架构") && !known);
        rows << label + (failed ? QStringLiteral("检测失败：")
            : known ? QStringLiteral("检测结果：") : QStringLiteral("未确认：")) + message;
        if (suppressed) rows << label + QStringLiteral("工具的辅助输出已抑制");
    }
    else if (message.startsWith(QStringLiteral("os-release 识别完成：")))
    {
        const auto family = message.mid(QStringLiteral("os-release 识别完成：").size());
        rows << QStringLiteral("操作系统识别结果：") + (family == "kylin" ? QStringLiteral("银河麒麟")
            : family == "uos" ? QStringLiteral("统信 UOS") : family);
    }
    else if (message.startsWith("GPU_TRANSACTION_CHECK_RC="))
    {
        bool ok = false;
        const int rc = message.mid(QStringLiteral("GPU_TRANSACTION_CHECK_RC=").size()).toInt(&ok);
        rows << (!ok ? message : rc == 0 ? QStringLiteral("安装前事务清单复核通过，尚不能确认安装结果")
            : QStringLiteral("安装前事务清单复核未通过，请查看完整日志"));
    }
    else if (message.startsWith(QStringLiteral("原安装脚本预检完成；"))
             || message.startsWith(QStringLiteral("系统检测失败："))
             || message.startsWith(QStringLiteral("os-release ")))
    {
        // 固定诊断中的分号分隔独立结果；保留每项的不确定性及限制文字。
        rows = message.split(QStringLiteral("；"));
        // 固定后端结果只有少量分项；异常长输入仍以原文换行显示，避免摘要膨胀。
        if (rows.size() > 16) rows = QStringList{message};
        for (auto& row : rows)
        {
            if (row == QStringLiteral("原安装脚本预检完成")) row = QStringLiteral("驱动资源预检流程结束");
            if (row == QStringLiteral("部署文件权限及摘要核对通过")) row += QStringLiteral("（不代表资源来源真实性已验证）");
        }
        if (message.startsWith(QStringLiteral("系统检测失败：")))
            for (int i = 1; i < rows.size(); ++i) rows[i].prepend(QStringLiteral("系统检测异常："));
    }
    else
        rows << message;
    // 一个原始 QTextBlock 对应一个摘要块，块内软换行形成独立可读记录。
    return head + rows.join(QString(QChar::LineSeparator) + head);
}

int visualLine(const QTextCursor& cursor)
{
    const auto block = cursor.block();
    const auto line = block.layout()->lineForTextPosition(cursor.positionInBlock());
    return block.firstLineNumber() + (line.isValid() ? line.lineNumber() : 0);
}

void enableWrap(QPlainTextEdit* view)
{
    view->setLineWrapMode(QPlainTextEdit::WidgetWidth);
    view->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    view->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
}
}

LogView::LogView(Source source, QWidget* parent) : QPlainTextEdit(parent), m_source(source)
{
    setObjectName("logView");
    setReadOnly(true);
    setUndoRedoEnabled(false);
    enableWrap(this);
    setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    const auto suffix = source == Source::Fake ? QStringLiteral("（模拟数据／非实测）") : QString();
    setAccessibleName(QStringLiteral("执行日志") + suffix);
    setPlaceholderText(QStringLiteral("暂无检测日志，开始检测后将在此显示。") + suffix);
    setMinimumHeight(64);
    m_timer.setInterval(BatchInterval);
    m_timer.setTimerType(Qt::PreciseTimer);
    connect(&m_timer, &QTimer::timeout, this, &LogView::flushBatch);
}

QString LogView::marker() const
{
    return Truncation + (m_source == Source::Fake ? QStringLiteral("（模拟数据／非实测）") : QString()) + '\n';
}

void LogView::beginRound(quint64 id)
{
    if (id <= m_id)
        return;
    if (m_active)
        endRound(m_id);
    m_id = id;
    m_active = true;
    m_firstDiagnostic = true;
}

QString LogView::prefix() const
{
    return QStringLiteral("[%1] [%2] [task_id=%3] ")
        .arg(QDateTime::currentDateTime().toString(Qt::ISODateWithMs),
             m_source == Source::Real ? QStringLiteral("真实") : FakeMark).arg(m_id);
}

void LogView::appendDiagnostic(quint64 id, const QString& text)
{
    if (!accepts(id))
        return;
    // Structured QString messages use the same record boundary and sanitizer. Avoid
    // allocating a UTF-8 copy of an arbitrarily large message.
    auto& stream = m_streams[static_cast<int>(Channel::Diagnostic)];
    for (int offset = 0; offset < text.size();)
    {
        int size = qMin(ChunkLimit / 4, text.size() - offset);
        if (offset + size < text.size() && text.at(offset + size - 1).isHighSurrogate())
            --size;
        feed(id, Channel::Diagnostic, text.mid(offset, size).toUtf8());
        offset += size;
    }
    // An emitted diagnostic is a complete record, even without a trailing LF.
    if (!stream.record.isEmpty() || stream.oversized || stream.beginSeen)
        finishRecord(stream);
    // Preserve immediate initial state and small terminal messages for consumers.
    if (m_firstDiagnostic)
    {
        m_firstDiagnostic = false;
        flushBatch();
    }
}

void LogView::feed(quint64 id, Channel channel, const QByteArray& bytes)
{
    if (!accepts(id))
        return;
    auto& stream = m_streams[static_cast<int>(channel)];
    if (!stream.decoder)
        stream.decoder = std::make_unique<QTextCodec::ConverterState>();
    auto* utf8 = QTextCodec::codecForName("UTF-8");
    for (int offset = 0; offset < bytes.size(); offset += ChunkLimit)
        consume(stream, utf8->toUnicode(bytes.constData() + offset,
            qMin(ChunkLimit, bytes.size() - offset), stream.decoder.get()));
}

void LogView::finishChannel(quint64 id, Channel channel)
{
    if (!accepts(id))
        return;
    auto& stream = m_streams[static_cast<int>(channel)];
    // Qt 5 retains an incomplete UTF-8 sequence in remainingChars at EOF.
    if (stream.decoder && stream.decoder->remainingChars)
        consume(stream, QString(QChar::ReplacementCharacter));
    if (!stream.record.isEmpty() || stream.oversized || stream.beginSeen)
        finishRecord(stream);
    stream = Stream{};
}

void LogView::endRound(quint64 id)
{
    if (!accepts(id))
        return;
    for (int i = 0; i < static_cast<int>(m_streams.size()); ++i)
        finishChannel(id, static_cast<Channel>(i));
    m_active = false;
    if (m_pendingUnits <= BatchLimit)
        flushBatch();
}

void LogView::consume(Stream& stream, const QString& decoded)
{
    QString part;
    part.reserve(decoded.size());
    for (int i = 0; i < decoded.size(); ++i)
    {
        const QChar ch = decoded.at(i);
        const ushort c = ch.unicode();
        if (stream.progressCr)
        {
            stream.progressCr = false;
            if (c == '\n')
                continue;
        }
        if (c == '\r' && stream.escape == Escape::None)
        {
            recordPart(stream, part);
            part.clear();
            // 仅识别 DPKG 的回车进度记录，其他回车保持原脱敏语义。
            static const QRegularExpression progress(QStringLiteral(
                "^\\((正在读取数据库|Reading database) \\.\\.\\. (?:[0-9]{1,3}%)?$"));
            if (!stream.oversized && progress.match(stream.record).hasMatch())
            {
                finishRecord(stream);
                stream.progressCr = true;
            }
            continue;
        }
        if (ch.isHighSurrogate() && i + 1 < decoded.size() && decoded.at(i + 1).isLowSurrogate())
        {
            // A supplementary code point is indivisible, even after malformed ESC.
            if (stream.escape != Escape::String && stream.escape != Escape::StringEnd)
            {
                stream.escape = Escape::None;
                const QChar low = decoded.at(i + 1);
                if (QChar::category(QChar::surrogateToUcs4(ch, low)) != QChar::Other_Format)
                {
                    part += ch;
                    part += low;
                }
            }
            else
                stream.escape = Escape::String;
            ++i;
            continue;
        }
        // Newlines terminate records even in malformed terminal control strings.
        if (c == '\n')
        {
            recordPart(stream, part);
            part.clear();
            finishRecord(stream);
            continue;
        }
        if (c == 0x1b)
        {
            stream.escape = stream.escape == Escape::String ? Escape::StringEnd : Escape::Start;
            continue;
        }
        if (c == 0x9b)
        {
            stream.escape = Escape::Csi;
            continue;
        }
        if (c == 0x9d || c == 0x90 || c == 0x98 || c == 0x9e || c == 0x9f)
        {
            stream.escape = Escape::String;
            continue;
        }
        switch (stream.escape)
        {
        case Escape::Start:
            if (c == '[')
                stream.escape = Escape::Csi;
            else if (c == ']' || c == 'P' || c == 'X' || c == '^' || c == '_')
                stream.escape = Escape::String;
            else if (c >= 0x20 && c <= 0x2f)
                stream.escape = Escape::Intermediate;
            else
                stream.escape = Escape::None;
            continue;
        case Escape::Intermediate:
            if (c >= 0x30)
                stream.escape = Escape::None;
            continue;
        case Escape::Csi:
            if (c >= 0x40 && c <= 0x7e)
                stream.escape = Escape::None;
            continue;
        case Escape::String:
            if (c == 7 || c == 0x9c)
                stream.escape = Escape::None;
            continue;
        case Escape::StringEnd:
            stream.escape = c == '\\' ? Escape::None : Escape::String;
            continue;
        case Escape::None:
            break;
        }
        const auto category = ch.category();
        if (category == QChar::Other_Control || category == QChar::Other_Format)
        {
            if (c == '\t')
                part += ch;
            continue;
        }
        // QTextDocument reserves FDD0/FDD1 for internal frame boundaries.
        if (c == 0xfdd0 || c == 0xfdd1 || ch.isSurrogate())
            part += QChar::ReplacementCharacter;
        else if (category == QChar::Separator_Line || category == QChar::Separator_Paragraph)
            part += QLatin1Char(' ');
        else
            part += ch;
    }
    recordPart(stream, part);
}

int LogView::recordUnits() const
{
    int units = 0;
    for (const auto& stream : m_streams)
    {
        units += stream.record.size() + stream.beginCandidate.size() + stream.beginType.size();
        for (const auto& type : stream.pemTypes)
            units += type.size();
    }
    return units;
}

void LogView::scanBegin(Stream& stream, const QString& part)
{
    // A finite scan retains only a partial BEGIN label, never the discarded body.
    for (QChar ch : part)
    {
        if (stream.beginCollecting)
        {
            if (!ch.isSpace() || !stream.beginCandidate.endsWith(' '))
                stream.beginCandidate += ch.isSpace() ? QChar(' ') : ch;
            if (stream.beginCandidate.endsWith(QStringLiteral("-----")))
            {
                const auto label = stream.beginCandidate.left(stream.beginCandidate.size() - 5);
                const auto type = label.simplified();
                if (!label.startsWith(' ') || type.size() > PemTypeLimit || !PemType.match(type).hasMatch())
                    stream.beginUncertain = true;
                else
                    stream.beginType = type.toUpper();
                stream.beginCandidate.clear();
                stream.beginCollecting = false;
            }
            else if (stream.beginCandidate.size() > PemTypeLimit + 6)
            {
                stream.beginUncertain = true;
                stream.beginCandidate.clear();
                stream.beginCollecting = false;
            }
        }
        if (ch.toUpper() == PemHead.at(stream.beginMatch))
            ++stream.beginMatch;
        else
            stream.beginMatch = ch == '-' ? (stream.beginMatch == 5 ? 5 : 1) : 0;
        if (stream.beginMatch == PemHead.size())
        {
            if (stream.beginSeen)
                stream.beginUncertain = true;
            stream.beginSeen = true;
            stream.beginCollecting = true;
            stream.beginCandidate.clear();
            stream.beginMatch = 0;
        }
    }
}

void LogView::recordPart(Stream& stream, const QString& part)
{
    if (part.isEmpty())
        return;
    scanBegin(stream, part);
    // A retained record must fit even with the permanent truncation marker and
    // QTextDocument's final paragraph separator. Global raw+metadata is bounded separately.
    const int bodyLimit = CharacterLimit - prefix().size() - marker().size() - 1;
    if (!stream.oversized && (stream.record.size() + part.size() > bodyLimit
        || recordUnits() + part.size() > CharacterLimit))
    {
        stream.record.clear();
        stream.oversized = true;
        m_truncated = true;
        if (!m_timer.isActive())
            m_timer.start();
    }
    if (!stream.oversized)
        stream.record += part;
    // Other channels may already occupy the raw budget. Losing marker metadata
    // must fail closed rather than exposing a PEM body in subsequent records.
    if (recordUnits() > CharacterLimit)
    {
        stream.beginUncertain = true;
        stream.beginCandidate.clear();
        stream.beginType.clear();
        stream.beginCollecting = false;
    }
}

void LogView::finishRecord(Stream& stream)
{
    const bool inPem = stream.pemUncertain || !stream.pemTypes.isEmpty();
    const auto end = stream.oversized ? QRegularExpressionMatch()
                                      : PemEnd.match(stream.record.simplified());
    const bool begins = stream.beginSeen;
    if (stream.oversized)
        enqueue(Oversized);
    else if (inPem || begins || end.hasMatch() || Secret.match(stream.record).hasMatch())
        enqueue(Suppressed);
    else
        enqueue(stream.record);
    stream.record.clear();
    if (begins)
    {
        if (stream.beginUncertain || stream.beginType.isEmpty() || stream.beginCollecting
            || stream.pemTypes.size() >= PemDepthLimit)
            stream.pemUncertain = true;
        else if (!stream.pemUncertain)
            stream.pemTypes.append(stream.beginType);
    }
    else if (!stream.pemUncertain && !stream.pemTypes.isEmpty() && end.hasMatch()
        && end.captured(1).compare(stream.pemTypes.last(), Qt::CaseInsensitive) == 0)
        stream.pemTypes.removeLast();
    stream.beginCandidate.clear();
    stream.beginType.clear();
    stream.beginMatch = 0;
    stream.beginSeen = stream.beginCollecting = stream.beginUncertain = false;
    stream.oversized = false;
    if (stream.pemUncertain || recordUnits() > CharacterLimit)
    {
        stream.pemUncertain = true;
        stream.pemTypes.clear();
    }
}

void LogView::enqueue(const QString& safeRecord)
{
    // Each retained line has its own source, even when older lines are evicted.
    const QString record = '\n' + prefix() + safeRecord;
    while (!m_pending.empty() && m_pendingUnits + record.size() > CharacterLimit)
    {
        m_pendingUnits -= m_pending.front().size();
        m_pending.pop_front();
        if (m_frontOffset)
            m_dropTail = true;
        m_frontOffset = 0;
        m_truncated = true;
    }
    m_pending.push_back(record);
    m_pendingUnits += record.size();
    if (!m_timer.isActive())
        m_timer.start();
}

void LogView::bindSummary(QPlainTextEdit* summary)
{
    Q_ASSERT(document()->isEmpty() && summary->document()->isEmpty());
    m_summary = summary;
    summary->setReadOnly(true);
    summary->setUndoRedoEnabled(false);
    enableWrap(summary);
    summary->setFont(font());
    summary->setPlaceholderText(placeholderText());
    summary->setAccessibleName(accessibleName());
}

void LogView::removeSummaryRange(int start, int end)
{
    if (!m_summary || start == end) return;
    // 原始缓冲仅删除完整块或末尾块；摘要保持相同的块边界。
    const auto map = [this](int pos) {
        const auto raw = document()->findBlock(pos);
        const auto shown = m_summary->document()->findBlockByNumber(raw.blockNumber());
        return shown.position() + (pos == raw.position() ? 0 : shown.length() - 1);
    };
    QTextCursor cursor(m_summary->document());
    cursor.setPosition(map(start));
    cursor.setPosition(map(end), QTextCursor::KeepAnchor);
    cursor.removeSelectedText();
}

void LogView::updateSummaryTail(int firstBlock)
{
    if (!m_summary) return;
    auto* doc = m_summary->document();
    QTextCursor cursor(doc);
    if (firstBlock < doc->blockCount())
    {
        cursor.setPosition(doc->findBlockByNumber(firstBlock).position());
        cursor.movePosition(QTextCursor::End, QTextCursor::KeepAnchor);
        cursor.removeSelectedText();
    }
    else
    {
        cursor.movePosition(QTextCursor::End);
        if (firstBlock < document()->blockCount()) cursor.insertBlock();
    }
    for (auto block = document()->findBlockByNumber(firstBlock); block.isValid(); block = block.next())
    {
        if (block.blockNumber() != firstBlock) cursor.insertBlock();
        // 不把分批写入的半条诊断解释为一个完整结果。
        cursor.insertText(!block.next().isValid() && m_frontOffset
            ? QStringLiteral("正在接收长日志…") + (m_source == Source::Fake ? QStringLiteral("（模拟数据／非实测）") : QString())
            : summarizeRecord(block.text()));
    }
    Q_ASSERT(doc->blockCount() == document()->blockCount());
}

void LogView::flushBatch()
{
    if (m_pending.empty() && (!m_truncated || m_markerShown))
    {
        m_timer.stop();
        return;
    }
    auto* doc = document();
    auto* scroll = verticalScrollBar();
    const bool follow = scroll->value() == scroll->maximum();
    int position = textCursor().position();
    int selectedAnchor = textCursor().anchor();
    int reading = cursorForPosition(QPoint(0, 0)).position();
    const auto adjustDeletion = [&](int start, int end) {
        for (int* value : {&position, &selectedAnchor, &reading})
            *value = *value <= start ? *value : qMax(start, *value - (end - start));
    };
    const bool summaryFollow = m_summary && m_summary->verticalScrollBar()->value() == m_summary->verticalScrollBar()->maximum();
    auto summaryAnchor = m_summary ? m_summary->cursorForPosition(QPoint(0, 0)) : QTextCursor();
    auto summarySelection = m_summary ? m_summary->textCursor() : QTextCursor();
    if (m_summary)
    {
        summaryAnchor.setKeepPositionOnInsert(true);
        summarySelection.setKeepPositionOnInsert(true);
    }
    QTextCursor edit(doc);
    edit.beginEditBlock();
    if (m_dropTail)
    {
        const int start = qMax(0, doc->lastBlock().position() - 1);
        const int end = doc->characterCount() - 1;
        // Never remove the separator after the permanent marker.
        const int from = m_markerShown ? qMax(start, doc->firstBlock().length()) : start;
        adjustDeletion(from, end);
        removeSummaryRange(from, end);
        edit.setPosition(from);
        edit.setPosition(end, QTextCursor::KeepAnchor);
        edit.removeSelectedText();
        m_dropTail = false;
    }
    QString batch;
    batch.reserve(BatchLimit);
    // Reserve marker UTF-16 units in this batch even if trimming discovers overflow.
    const int budget = BatchLimit - marker().size();
    while (!m_pending.empty() && batch.size() < budget)
    {
        const auto& record = m_pending.front();
        const int available = budget - batch.size();
        // Never publish a partial source prefix. A long record starts in a fresh
        // batch; subsequent batches may continue only that already safe record.
        if (m_frontOffset == 0 && !batch.isEmpty() && record.size() > available)
            break;
        int size = qMin(available, record.size() - m_frontOffset);
        if (m_frontOffset + size < record.size() && record.at(m_frontOffset + size - 1).isHighSurrogate())
            --size;
        if (!size)
            break;
        batch += record.midRef(m_frontOffset, size);
        m_frontOffset += size;
        if (m_frontOffset == record.size())
        {
            m_pendingUnits -= record.size();
            m_pending.pop_front();
            m_frontOffset = 0;
        }
    }
    // A marker-only document ends in an empty block, ready for the next record.
    if ((doc->isEmpty() || (m_markerShown && doc->blockCount() == 2 && doc->lastBlock().text().isEmpty()))
        && batch.startsWith('\n'))
        batch.remove(0, 1);
    // Trim complete oldest blocks *before* appending so neither cap is exceeded.
    int chars = doc->characterCount() + batch.size();
    int blocks = doc->blockCount() + batch.count('\n');
    if (chars > CharacterLimit || blocks > BlockLimit || (m_truncated && !m_markerShown))
    {
        m_truncated = true;
        if (!m_markerShown)
        {
            chars += marker().size();
            ++blocks;
        }
        auto first = m_markerShown ? doc->firstBlock().next() : doc->firstBlock();
        const int start = first.position();
        int cut = start;
        while ((chars > CharacterLimit || blocks > BlockLimit) && first.next().isValid())
        {
            chars -= first.length();
            --blocks;
            first = first.next();
            cut = first.position();
        }
        if (chars > CharacterLimit || blocks > BlockLimit)
        {
            // A long record can span batches. Discard its entire remainder, not
            // a source-less tail, when the next record pushes it over the cap.
            const int separator = batch.indexOf('\n');
            Q_ASSERT(separator >= 0);
            if (separator >= 0)
            {
                cut = doc->characterCount() - 1;
                batch.remove(0, separator + 1);
            }
        }
        if (cut > start)
        {
            adjustDeletion(start, cut);
            removeSummaryRange(start, cut);
            edit.setPosition(start);
            edit.setPosition(cut, QTextCursor::KeepAnchor);
            edit.removeSelectedText();
        }
        if (!m_markerShown)
        {
            if (m_summary)
            {
                QTextCursor summaryEdit(m_summary->document());
                summaryEdit.insertText(marker());
            }
            edit.movePosition(QTextCursor::Start);
            edit.insertText(marker());
            // Existing selections and reading anchors belong to the old text.
            position += marker().size();
            selectedAnchor += marker().size();
            reading += marker().size();
            m_markerShown = true;
        }
    }
    // 删除半条记录后依据实际追加边界计算，避免重建仍然有效的上一条摘要。
    const int summaryStart = doc->blockCount() - (batch.startsWith('\n') ? 0 : 1);
    edit.movePosition(QTextCursor::End);
    edit.insertText(batch);
    edit.endEditBlock();
    if (!batch.isEmpty()) updateSummaryTail(summaryStart);
#ifdef GPU_DEVELOPMENT
    m_largestBatch = qMax(m_largestBatch, batch.size() + marker().size());
#endif
    Q_ASSERT(doc->characterCount() <= CharacterLimit && doc->blockCount() <= BlockLimit);
    QTextCursor selection(doc);
    selection.setPosition(qMin(selectedAnchor, doc->characterCount() - 1));
    selection.setPosition(qMin(position, doc->characterCount() - 1), QTextCursor::KeepAnchor);
    setTextCursor(selection);
    QTextCursor readingCursor(doc);
    readingCursor.setPosition(qMin(reading, doc->characterCount() - 1));
    scroll->setValue(follow ? scroll->maximum() : visualLine(readingCursor));
    if (m_summary)
    {
        m_summary->setTextCursor(summarySelection);
        auto* summaryScroll = m_summary->verticalScrollBar();
        summaryScroll->setValue(summaryFollow ? summaryScroll->maximum() : visualLine(summaryAnchor));
    }
    if (m_pending.empty())
        m_timer.stop();
    updateExportButton();
}

void LogView::updateExportButton()
{
    if (m_export)
        m_export->setEnabled(m_exportState == ExportState::Idle && !document()->isEmpty());
}

void LogView::bindExport(QPushButton* button, QLabel* feedback, QWidget* dialogParent)
{
    m_export = button;
    m_feedback = feedback;
    m_dialogParent = dialogParent;
    updateExportButton();
    feedback->setTextFormat(Qt::PlainText);
    connect(button, &QPushButton::clicked, this, &LogView::exportLog);
}

bool LogView::closeExport()
{
    if (m_exportState == ExportState::Closing)
        return !m_exportCloseDeferred;
    const auto previous = m_exportState;
    auto* prompt = qobject_cast<QDialog*>(QApplication::activeModalWidget());
    if (previous == ExportState::Selecting && m_exportDialog)
    {
        // 子框已隐藏、finished 已发出时，其 exec 仍可能尚未返回。
        m_exportCloseDeferred = QThread::currentThread()->loopLevel() > m_exportLoopLevel;
        if (prompt)
            for (auto* parent = prompt->parentWidget(); parent; parent = parent->parentWidget())
                if (parent == m_exportDialog)
                {
                    m_exportCloseDeferred = true;
                    m_exportPrompt = prompt;
                    break;
                }
    }
    m_exportState = ExportState::Closing;
    updateExportButton();
    if (m_exportCloseDeferred)
    {
        // QFileDialog 在栈上创建 QMessageBox；必须先结束子循环，不能拒绝或销毁父窗。
        if (auto* box = qobject_cast<QMessageBox*>(m_exportPrompt.data()))
        {
            // 显式选择 No，避免 Qt 内部的删除确认把普通 Rejected 误当作同意。
            if (auto* no = box->button(QMessageBox::No))
                no->click();
            else
                box->close();
        }
        else if (m_exportPrompt)
            m_exportPrompt->reject();
        QTimer::singleShot(0, this, &LogView::finishDeferredExportClose);
        return false;
    }
    // 不重复拒绝已完成的选择器，也不恢复正在关闭的窗口焦点。
    if (previous == ExportState::Selecting && m_exportDialog)
        m_exportDialog->reject();
    return true;
}

void LogView::finishDeferredExportClose()
{
    if (!m_exportCloseDeferred)
        return;
    // 排队本身不保证嵌套事件循环已经退栈；同时检查子对象及打开选择器时的循环层级。
    if (m_exportPrompt || QThread::currentThread()->loopLevel() > m_exportLoopLevel)
    {
        QTimer::singleShot(10, this, &LogView::finishDeferredExportClose);
        return;
    }
    // 子框若已经给出 Yes，Qt 可能自行完成选择器；Closing 禁写且不重复 finished。
    if (m_exportDialog && m_exportDialog->isVisible())
        m_exportDialog->reject();
}

void LogView::exportLog()
{
    if (m_exportState != ExportState::Idle || !m_feedback || !m_dialogParent)
        return;
    m_exportState = ExportState::Starting;
    while (!m_pending.empty() || (m_truncated && !m_markerShown))
        flushBatch();
    const QByteArray snapshot = toPlainText().toUtf8();
    if (snapshot.isEmpty() || m_exportState == ExportState::Closing || !m_feedback || !m_dialogParent)
    {
        if (m_exportState != ExportState::Closing)
            m_exportState = ExportState::Idle;
        updateExportButton();
        return;
    }
    updateExportButton();
    if (m_exportState == ExportState::Closing || !m_feedback || !m_dialogParent)
        return;
    m_feedback->hide();
    if (m_exportState == ExportState::Closing || !m_dialogParent)
        return;
#ifdef GPU_TESTING
    if (m_selectPath)
    {
        const auto path = m_selectPath();
        if (!path.isEmpty() && m_exportState != ExportState::Closing)
            saveSnapshot(path, snapshot);
        if (m_exportState != ExportState::Closing)
            m_exportState = ExportState::Idle;
        updateExportButton();
        return;
    }
#endif
    auto* dialog = new QFileDialog(m_dialogParent, QStringLiteral("导出检测日志"), "gpu-maintenance-log.txt");
    m_exportDialog = dialog;
    dialog->setObjectName("exportLogDialog");
    dialog->setAccessibleDescription(QStringLiteral("选择日志保存位置"));
    dialog->setAcceptMode(QFileDialog::AcceptSave);
    dialog->setFileMode(QFileDialog::AnyFile);
    dialog->setOption(QFileDialog::DontConfirmOverwrite, false);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    connect(dialog, &QFileDialog::fileSelected, this, [this, dialog, snapshot](const QString& path) {
        if (m_exportDialog == dialog && m_exportState == ExportState::Selecting && !path.isEmpty())
        {
            m_exportState = ExportState::Completing;
            saveSnapshot(path, snapshot);
        }
    });
    connect(dialog, &QDialog::finished, this, [this, dialog] {
        if (m_exportDialog == dialog && m_exportState == ExportState::Selecting)
            m_exportState = ExportState::Completing;
    });
    // Retain the export gate through fileSelected, finished and deferred deletion.
    connect(dialog, &QObject::destroyed, this, [this] {
        const QPointer<LogView> guard(this);
        m_exportDialog.clear();
        if (m_exportCloseDeferred)
        {
            m_exportCloseDeferred = false;
            if (m_dialogParent)
                QTimer::singleShot(0, m_dialogParent.data(), &QWidget::close);
        }
        if (m_exportState != ExportState::Closing)
            m_exportState = ExportState::Idle;
        updateExportButton();
        if (guard && m_exportState == ExportState::Idle && m_export && m_export->isEnabled()
            && m_export->isVisible() && m_dialogParent && !QApplication::activeModalWidget())
        {
            m_dialogParent->activateWindow();
            if (guard && m_exportState == ExportState::Idle && m_export)
                m_export->setFocus(Qt::OtherFocusReason);
        }
    });
    if (m_exportState == ExportState::Closing)
        dialog->deleteLater();
    else
    {
        m_exportState = ExportState::Selecting;
        m_exportLoopLevel = QThread::currentThread()->loopLevel();
        dialog->open();
    }
}

void LogView::saveSnapshot(const QString& path, const QByteArray& snapshot)
{
    QSaveFile file(path);
    file.setDirectWriteFallback(false);
    bool ok = file.open(QIODevice::WriteOnly) && file.write(snapshot) == snapshot.size();
    if (ok)
    {
#ifdef GPU_TESTING
        if (m_failCommit)
        {
            m_failCommit = false;
            file.cancelWriting();
        }
#endif
        ok = file.commit();
    }
    const QPointer<LogView> guard(this);
    if (m_exportState != ExportState::Closing && m_feedback)
        m_feedback->setText(ok ? QStringLiteral("日志已导出：") + path
            : QStringLiteral("日志导出失败：%1。请选择可写入的位置后重试。").arg(file.errorString()));
    if (guard && m_exportState != ExportState::Closing && m_feedback)
        m_feedback->show();
}

#ifdef GPU_DEVELOPMENT
int LogView::unfinishedUnits() const
{
    return recordUnits();
}
#endif
