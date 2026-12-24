#pragma once

#include "backend/driver/DriverBackend.h"
#include <QPlainTextEdit>
#include <QPointer>
#include <QTextCodec>
#include <array>
#include <deque>
#include <functional>
#include <memory>

class QDialog;
class QFileDialog;
class QLabel;
class QPushButton;

class LogView : public QPlainTextEdit
{
public:
    enum class Channel { Primary, Auxiliary, Diagnostic };
    static constexpr int CharacterLimit = 512 * 1024;
    static constexpr int BlockLimit = 5000;
    static constexpr int BatchLimit = 16 * 1024;
    static constexpr int ChunkLimit = 4096;
    static constexpr int BatchInterval = 25;

    explicit LogView(Source source, QWidget* parent = nullptr);
    void beginRound(quint64 id);
    void appendDiagnostic(quint64 id, const QString& text);
    // 受控安装脚本日志采用流式脱敏；不输入授权凭据或环境变量。
    void feed(quint64 id, Channel channel, const QByteArray& bytes);
    void finishChannel(quint64 id, Channel channel);
    void endRound(quint64 id);
    void bindSummary(QPlainTextEdit* summary);
    void bindExport(QPushButton* button, QLabel* feedback, QWidget* dialogParent);
    void exportLog();
    bool closeExport();
#ifdef GPU_DEVELOPMENT
    int unfinishedUnits() const;
    int pendingUnits() const { return m_pendingUnits; }
    int largestBatch() const { return m_largestBatch; }
    bool drained() const { return !m_active && m_pending.empty() && !m_dropTail && (!m_truncated || m_markerShown); }
#endif
#ifdef GPU_TESTING
    void setTestPathSelector(std::function<QString()> selector) { m_selectPath = std::move(selector); }
    void failNextCommitForTest() { m_failCommit = true; }
#endif
private:
    enum class Escape { None, Start, Intermediate, Csi, String, StringEnd };
    struct Stream
    {
        std::unique_ptr<QTextCodec::ConverterState> decoder;
        QString record;
        QString beginCandidate;
        QString beginType;
        QStringList pemTypes;
        int beginMatch = 0;
        bool beginSeen = false;
        bool beginCollecting = false;
        bool beginUncertain = false;
        bool pemUncertain = false;
        Escape escape = Escape::None;
        bool oversized = false;
        bool progressCr = false;
    };
    bool accepts(quint64 id) const { return m_active && id == m_id; }
    void consume(Stream& stream, const QString& decoded);
    void scanBegin(Stream& stream, const QString& part);
    void recordPart(Stream& stream, const QString& part);
    void finishRecord(Stream& stream);
    void enqueue(const QString& safeRecord);
    void flushBatch();
    void removeSummaryRange(int start, int end);
    void updateSummaryTail(int firstBlock);
    void updateExportButton();
    void finishDeferredExportClose();
    void saveSnapshot(const QString& path, const QByteArray& snapshot);
    QString marker() const;
    QString prefix() const;
    int recordUnits() const;

    const Source m_source;
    quint64 m_id = 0;
    bool m_active = false;
    bool m_firstDiagnostic = true;
    std::array<Stream, 3> m_streams;
    QTimer m_timer;
    std::deque<QString> m_pending;
    int m_pendingUnits = 0;
    int m_frontOffset = 0;
    bool m_dropTail = false;
    bool m_truncated = false;
    bool m_markerShown = false;
    QPointer<QPlainTextEdit> m_summary;
    QPointer<QPushButton> m_export;
    QPointer<QLabel> m_feedback;
    QPointer<QWidget> m_dialogParent;
    QPointer<QFileDialog> m_exportDialog;
    QPointer<QDialog> m_exportPrompt;
    enum class ExportState { Idle, Starting, Selecting, Completing, Closing };
    ExportState m_exportState = ExportState::Idle;
    bool m_exportCloseDeferred = false;
    int m_exportLoopLevel = 0;
#ifdef GPU_DEVELOPMENT
    int m_largestBatch = 0;
#endif
#ifdef GPU_TESTING
    std::function<QString()> m_selectPath;
    bool m_failCommit = false;
#endif
};
