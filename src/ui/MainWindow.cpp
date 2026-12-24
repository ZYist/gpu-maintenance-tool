#include "ui/MainWindow.h"
#include "ui/LogView.h"

#include <QApplication>
#include <QColor>
#include <algorithm>
#include <QCloseEvent>
#include <QDialog>
#include <QElapsedTimer>
#include <QGridLayout>
#include <QGroupBox>
#include <QHeaderView>
#include <QJsonArray>
#include <QLabel>
#include <QProgressBar>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSet>
#include <QStyle>
#include <QTextDocument>
#include <QShortcut>
#include <QTableWidget>
#include <QVBoxLayout>
#include <cstdio>

namespace
{
QString unknown(const QString& value)
{
    return value.isEmpty() ? QStringLiteral("未知") : value;
}

QString currentVersion(const PackageRow& row)
{
    return row.currentNotInstalled ? QStringLiteral("未安装") : unknown(row.current);
}

QString versionSummary(const QVector<PackageRow>& packages, bool current)
{
    QSet<QString> known;
    bool missing = false;
    for (const auto& row : packages)
    {
        const QString value = current && row.currentNotInstalled ? QStringLiteral("未安装")
            : (current ? row.current : row.target);
        if (value.isEmpty())
            missing = true;
        else
            known.insert(value);
    }
    if (known.size() > 1)
        return missing ? QStringLiteral("混合版本（部分未知）") : QStringLiteral("混合版本");
    if (missing || known.isEmpty())
        return QStringLiteral("未知");
    return *known.constBegin();
}

QString actionText(const QString& action)
{
    if (action == "install")
        return QStringLiteral("安装");
    if (action == "upgrade")
        return QStringLiteral("升级");
    if (action == "reinstall")
        return QStringLiteral("重装");
    if (action == "repair")
        return QStringLiteral("修复");
    if (action == "downgrade")
        return QStringLiteral("降级（阻止）");
    if (action == "unchanged")
        return QStringLiteral("无动作");
    if (action == "conflict")
        return QStringLiteral("冲突（阻止）");
    return QStringLiteral("未知");
}

QLabel* label(const QString& text, const QString& name = {}, const QString& description = {})
{
    auto* widget = new QLabel(text);
    widget->setObjectName(name);
    // 动态正文保留在 Name，Description 标识字段含义。
    widget->setAccessibleDescription(description);
    widget->setTextFormat(Qt::PlainText);
    widget->setWordWrap(true);
    widget->setTextInteractionFlags(Qt::TextSelectableByMouse);
    widget->setFocusPolicy(Qt::NoFocus);
    widget->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    return widget;
}

// QScrollArea 5.12 may size a wrapped QLabel to its viewport and clip the text.
// Set the content's minimum height from the actual width on resize/layout changes.
class ReasonScrollArea : public QScrollArea
{
public:
    explicit ReasonScrollArea(QLabel* reason) : m_reason(reason)
    {
        auto* content = new QWidget;
        auto* layout = new QVBoxLayout(content);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->addWidget(reason);
        setWidget(content);
    }

protected:
    bool viewportEvent(QEvent* event) override
    {
        const bool handled = QScrollArea::viewportEvent(event);
        if (event->type() == QEvent::Resize || event->type() == QEvent::LayoutRequest)
            updateContentHeight();
        return handled;
    }

    bool eventFilter(QObject* watched, QEvent* event) override
    {
        const bool handled = QScrollArea::eventFilter(watched, event);
        if (watched == widget() && event->type() == QEvent::LayoutRequest)
            updateContentHeight();
        return handled;
    }

private:
    void updateContentHeight()
    {
        const int width = viewport()->width();
        if (widget() && width > 0)
            widget()->setMinimumHeight(qMax(0, m_reason->heightForWidth(width)));
    }
    QLabel* const m_reason;
};

QPushButton* button(const QString& text, const QString& name)
{
    auto* widget = new QPushButton(text);
    widget->setObjectName(name);
    widget->setMinimumHeight(32);
    widget->setAccessibleName(text);
    return widget;
}

void heading(QWidget* widget, qreal scale)
{
    QFont font = widget->font();
    if (font.pointSizeF() > 0)
        font.setPointSizeF(font.pointSizeF() * scale);
    else
        font.setPixelSize(qRound(font.pixelSize() * scale));
    font.setWeight(QFont::DemiBold);
    widget->setFont(font);
}

QString singleLine(QString text)
{
    for (int i = 0; i < text.size(); ++i)
    {
        const auto category = text.at(i).category();
        if (category == QChar::Other_Control || category == QChar::Other_Format
            || category == QChar::Separator_Line || category == QChar::Separator_Paragraph)
            text[i] = QChar::ReplacementCharacter;
    }
    return text;
}
} // namespace

MainWindow::MainWindow(IBackend* backend, bool desktopTest, bool testOpenDetails, bool testLogStress)
    : m_controller(new DriverController(backend, this)), m_desktopTest(desktopTest)
#ifdef GPU_DEVELOPMENT
      , m_testOpenDetails(testOpenDetails), m_testLogStress(testLogStress)
#endif
{
#ifndef GPU_DEVELOPMENT
    Q_UNUSED(testOpenDetails);
    Q_UNUSED(testLogStress);
#endif
    setObjectName("mainWindow");
    setWindowTitle(sourced(QStringLiteral("显卡维护工具 v%1").arg(GPU_VERSION)));
    setAccessibleDescription(QStringLiteral("显卡维护工具主窗口"));
    setMinimumSize(800, 560);
    resize(1000, 680);
    // Some UKUI/KWin sessions do not deliver the WM close binding. Keep the
    // standard keyboard close available through the same safe closeEvent.
    auto* closeShortcut = new QShortcut(QKeySequence(Qt::ALT | Qt::Key_F4), this);
    connect(closeShortcut, &QShortcut::activated, this, &QWidget::close);
    auto* central = new QWidget;
    central->setObjectName("driverRoot");
    setCentralWidget(central);
    central->setStyleSheet(QStringLiteral(R"(
        QWidget#driverRoot { background: #F5F6F8; color: #252930; }
        QWidget#navigationPanel { background: #ECEEF1; }
        QLabel#driverNavigationLabel { background: #246FBC; color: white; border-radius: 5px; }
        QWidget#driverPage, QWidget#driverContent, QScrollArea#driverContentScrollArea { background: #F5F6F8; }
        QGroupBox { background: white; border: 1px solid #E8EBEF; border-radius: 8px; margin-top: 0px; }
        QLabel[role="caption"] { color: #68727E; }
        QPushButton { padding: 5px 12px; border: 1px solid #DDE2E8; border-radius: 5px; background: #E9ECF0; color: #252930; }
        QPushButton:disabled { background: #E0E3E7; color: #737B85; }
        QPushButton:focus { border: 2px solid #236DB8; }
        QPushButton#installButton:enabled, QPushButton#confirmInstallButton:enabled { background: #246FBC; color: white; }
        QPushButton#planDetailsButton:enabled, QPushButton#exportLogButton:enabled { background: white; color: #216BB6; }
        QTableWidget#componentTable { border: 0; background: white; gridline-color: #EEF0F2; }
        QTableWidget#componentTable QHeaderView::section { background: #F2F4F6; color: #47525E; border: 0; padding: 6px; }
    )"));
    auto* outer = new QHBoxLayout(central);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);
    auto* navigation = new QWidget;
    navigation->setObjectName("navigationPanel");
    navigation->setAccessibleName(QStringLiteral("功能导航"));
    navigation->setFixedWidth(144);
    auto* navLayout = new QVBoxLayout(navigation);
    navLayout->setContentsMargins(12, 16, 12, 12);
    auto* nav = label(QStringLiteral("驱动安装"), "driverNavigationLabel", QStringLiteral("当前业务导航"));
    nav->setAlignment(Qt::AlignCenter);
    nav->setMargin(9);
    heading(nav, 1.12);
    navLayout->addWidget(nav);
    navLayout->addStretch();
    outer->addWidget(navigation);

    auto* page = new QWidget;
    page->setObjectName("driverPage");
    page->setAccessibleName(QStringLiteral("驱动安装页面"));
    outer->addWidget(page, 1);
    auto* column = new QVBoxLayout(page);
    column->setContentsMargins(20, 14, 20, 12);
    column->setSpacing(8);
    auto* top = new QHBoxLayout;
    auto* title = label(QStringLiteral("驱动安装"), "driverTitleLabel", QStringLiteral("页面标题"));
    heading(title, 1.5);
    top->addWidget(title, 1);
    m_refresh = button(QStringLiteral("重新检测"), "refreshButton");
    top->addWidget(m_refresh);
    column->addLayout(top);

    auto* scroll = new QScrollArea;
    scroll->setObjectName("driverContentScrollArea");
    scroll->setAccessibleName(QStringLiteral("驱动安装内容"));
    scroll->setFocusPolicy(Qt::NoFocus);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    column->addWidget(scroll, 1);
    auto* content = new QWidget;
    content->setObjectName("driverContent");
    scroll->setWidget(content);
    auto* body = new QVBoxLayout(content);
    body->setContentsMargins(0, 0, 0, 0);
    body->setSpacing(14);

    m_statusCard = new QWidget;
    m_statusCard->setObjectName("statusCard");
    auto* statusLayout = new QHBoxLayout(m_statusCard);
    statusLayout->setContentsMargins(16, 15, 16, 15);
    statusLayout->setSpacing(10);
    m_statusIcon = label(QStringLiteral("·"));
    heading(m_statusIcon, 1.7);
    m_statusIcon->setAlignment(Qt::AlignHCenter | Qt::AlignVCenter);
    m_statusIcon->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
    m_statusIcon->setMinimumWidth(30);
    statusLayout->addWidget(m_statusIcon);
    auto* statusText = new QVBoxLayout;
    statusText->setSpacing(3);
    m_status = label(sourced(QStringLiteral("等待检测")), "taskStatusLabel", QStringLiteral("任务状态"));
    heading(m_status, 1.35);
    m_statusHint = label(sourced(QStringLiteral("正在准备检测")), "statusHintLabel", QStringLiteral("状态说明"));
    statusText->addWidget(m_status);
    statusText->addWidget(m_statusHint);
    m_reason = label(sourced(QStringLiteral("待驱动包预检")), "blockingReasonLabel", QStringLiteral("阻断原因"));
    statusText->addWidget(m_reason);
    m_reason->hide();
    statusLayout->addLayout(statusText, 1);
    m_progress = new QProgressBar;
    m_progress->setObjectName("detectionProgressBar");
    m_progress->setAccessibleName(QStringLiteral("检测进度"));
    m_progress->setAccessibleDescription(QStringLiteral("不确定进度"));
    m_progress->setRange(0, 0);
    m_progress->setTextVisible(false);
    m_progress->setMaximumWidth(64);
    m_progress->hide();
    statusLayout->addWidget(m_progress);
    body->addWidget(m_statusCard);
    setStatusTone("neutral");

    auto* panel = new QGroupBox;
    panel->setObjectName("systemInfoPanel");
    panel->setAccessibleName(QStringLiteral("系统与驱动"));
    auto* fields = new QGridLayout(panel);
    fields->setContentsMargins(16, 12, 16, 14);
    fields->setHorizontalSpacing(24);
    fields->setVerticalSpacing(3);
    fields->setColumnStretch(0, 1);
    fields->setColumnStretch(1, 1);
    auto* systemTitle = label(QStringLiteral("系统信息"));
    heading(systemTitle, 1.2);
    fields->addWidget(systemTitle, 0, 0, 1, 2);
    const auto pending = sourced(QStringLiteral("待检测"));
    const auto preflight = sourced(QStringLiteral("待预检"));
    auto addField = [fields, &pending](int col, const QString& title, const QString& name, const QString& description) {
        auto* caption = label(title);
        caption->setProperty("role", "caption");
        fields->addWidget(caption, 1, col);
        auto* value = label(pending, name, description);
        heading(value, 1.12);
        fields->addWidget(value, 2, col);
        return value;
    };
    m_osName = addField(0, QStringLiteral("操作系统"), "osNameLabel", QStringLiteral("操作系统"));
    m_cpu = addField(1, QStringLiteral("系统架构"), "cpuArchLabel", QStringLiteral("CPU 架构"));
    body->addWidget(panel);

    // 原有诊断字段继续由同一模型更新，详情弹窗按原语义直接展示。
    auto* diagnostic = new QWidget(central);
    diagnostic->setObjectName("diagnosticFields");
    diagnostic->hide();
    auto savedField = [diagnostic](const QString& text, const char* name, const QString& description) {
        auto* value = label(text, name, description);
        value->setParent(diagnostic);
        return value;
    };
    m_osVersion = savedField(pending, "osVersionLabel", QStringLiteral("系统版本"));
    m_deb = savedField(pending, "debArchLabel", QStringLiteral("DEB 架构"));
    m_current = savedField(preflight, "currentVersionLabel", QStringLiteral("当前驱动版本"));
    m_target = savedField(preflight, "targetVersionLabel", QStringLiteral("待安装版本"));
    m_gpu = savedField(sourced(DetectionResult{}.gpu), "gpuStatusLabel", QStringLiteral("GPU 运行验证"));
    m_package = savedField(preflight, "packageStatusLabel", QStringLiteral("安装包状态"));
    m_planSummary = savedField(sourced(QStringLiteral("暂无逐包计划。")), "planSummaryLabel", QStringLiteral("计划摘要"));

    auto* plan = new QGroupBox;
    plan->setObjectName("installPlanPanel");
    plan->setAccessibleName(QStringLiteral("包检测与安装计划"));
    auto* planLayout = new QVBoxLayout(plan);
    planLayout->setContentsMargins(16, 13, 16, 12);
    planLayout->setSpacing(6);
    auto* planHeading = label(QStringLiteral("驱动组件"));
    heading(planHeading, 1.2);
    planLayout->addWidget(planHeading);
    m_components = new QTableWidget(0, 4);
    m_components->setObjectName("componentTable");
    m_components->setAccessibleName(sourced(QStringLiteral("驱动组件表格")));
    m_components->setHorizontalHeaderLabels({QStringLiteral("组件"), QStringLiteral("当前版本"), QStringLiteral("目标版本"), QStringLiteral("状态")});
    m_components->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_components->setSelectionMode(QAbstractItemView::NoSelection);
    m_components->setFocusPolicy(Qt::NoFocus);
    m_components->setWordWrap(false);
    m_components->verticalHeader()->hide();
    m_components->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    m_components->horizontalHeader()->setMinimumSectionSize(24);
    m_components->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    planLayout->addWidget(m_components);
    auto* planFoot = new QHBoxLayout;
    m_sourceHint = label(sourced(QStringLiteral("资源来源尚未核实")), "resourceSourceLabel", QStringLiteral("资源来源"));
    m_sourceHint->setProperty("role", "caption");
    planFoot->addWidget(m_sourceHint, 1);
    m_details = button(QStringLiteral("检测详情"), "planDetailsButton");
    m_details->setEnabled(false);
    planFoot->addWidget(m_details);
    planLayout->addLayout(planFoot);
    body->addWidget(plan);

    auto* logCard = new QGroupBox;
    logCard->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    auto* logLayout = new QVBoxLayout(logCard);
    logLayout->setContentsMargins(12, 8, 12, 8);
    auto* logTitle = new QHBoxLayout;
    m_logToggle = button(QStringLiteral("展开执行日志"), "logToggleButton");
    m_logToggle->setCheckable(true);
    logTitle->addWidget(m_logToggle);
    logTitle->addStretch();
    m_export = button(QStringLiteral("导出日志"), "exportLogButton");
    m_export->setEnabled(false);
    logTitle->addWidget(m_export);
    logLayout->addLayout(logTitle);
    auto* fullLogToggle = button(QStringLiteral("查看完整日志"), "fullLogToggleButton");
    fullLogToggle->setCheckable(true);
    fullLogToggle->hide();
    logLayout->addWidget(fullLogToggle, 0, Qt::AlignRight);
    m_log = new LogView(m_controller->source());
    m_log->setAccessibleName(sourced(QStringLiteral("完整执行日志")));
    m_log->setMinimumHeight(120);
    auto* summary = new QPlainTextEdit;
    summary->setObjectName("logSummaryView");
    summary->setMinimumHeight(120);
    m_log->bindSummary(summary);
    summary->setAccessibleName(sourced(QStringLiteral("执行日志摘要")));
    logLayout->addWidget(summary);
    logLayout->addWidget(m_log);
    summary->hide();
    m_log->hide();
    const auto updateLogVisibility = [this, summary, fullLogToggle] {
        const bool open = m_logToggle->isChecked();
        const bool full = fullLogToggle->isChecked();
        fullLogToggle->setVisible(open);
        fullLogToggle->setText(full ? QStringLiteral("返回简洁日志") : QStringLiteral("查看完整日志"));
        fullLogToggle->setAccessibleName(fullLogToggle->text());
        summary->setVisible(open && !full);
        m_log->setVisible(open && full);
    };
    connect(fullLogToggle, &QPushButton::toggled, this, updateLogVisibility);
    connect(m_logToggle, &QPushButton::toggled, this, [this, updateLogVisibility](bool open) {
        m_logToggle->setText(open ? QStringLiteral("折叠执行日志") : QStringLiteral("展开执行日志"));
        m_logToggle->setAccessibleName(m_logToggle->text());
        updateLogVisibility();
    });
    m_exportFeedback = label({}, "exportFeedbackLabel", QStringLiteral("导出结果"));
    m_exportFeedback->hide();
    logLayout->addWidget(m_exportFeedback);
    body->addWidget(logCard);
    body->addStretch();
    updateComponents(m_controller->current());

    auto* footer = new QHBoxLayout;
    footer->addStretch();
    const auto disabledReason = QStringLiteral("检测完成后可安装");
    m_installReason = savedField(disabledReason, "installDisabledReasonLabel", QStringLiteral("安装状态说明"));
    m_confirmInstall = button(QStringLiteral("查看并确认计划"), "confirmInstallButton");
    m_confirmInstall->hide();
    footer->addWidget(m_confirmInstall);
    m_cancelInstall = button(QStringLiteral("取消安装"), "cancelInstallButton");
    m_cancelInstall->hide();
    footer->addWidget(m_cancelInstall);
    m_install = button(QStringLiteral("开始安装"), "installButton");
    m_install->setMinimumWidth(126);
    m_install->setAccessibleDescription(disabledReason);
    m_install->setEnabled(false);
    footer->addWidget(m_install);
    column->addLayout(footer);
    QWidget::setTabOrder(m_refresh, m_details);
    QWidget::setTabOrder(m_details, m_logToggle);
    QWidget::setTabOrder(m_logToggle, fullLogToggle);
    QWidget::setTabOrder(fullLogToggle, summary);
    QWidget::setTabOrder(summary, m_log);
    QWidget::setTabOrder(m_log, m_export);
    connect(qApp, &QApplication::focusChanged, scroll, [scroll](QWidget*, QWidget* next) {
        if (next && scroll->isAncestorOf(next)) scroll->ensureWidgetVisible(next, 0, 4);
    });

    connect(m_refresh, &QPushButton::clicked, m_controller, &DriverController::refresh);
    connect(m_details, &QPushButton::clicked, this, &MainWindow::showDetails);
    connect(m_install, &QPushButton::clicked, m_controller, &DriverController::prepareInstall);
    connect(m_confirmInstall, &QPushButton::clicked, this, &MainWindow::showInstallConfirmation);
    connect(m_cancelInstall, &QPushButton::clicked, m_controller, &DriverController::cancel);
    connect(m_controller, &DriverController::installLog, m_log, [this](quint64 id, const QByteArray& bytes) {
        m_log->feed(id, LogView::Channel::Primary, bytes);
    });
    m_log->bindExport(m_export, m_exportFeedback, this);
    connect(m_controller, &DriverController::stateChanged, this, &MainWindow::applyState);
    connect(m_controller, &DriverController::resultChanged, this, &MainWindow::applyResult);
    connect(m_controller, &DriverController::log, m_log, &LogView::appendDiagnostic);
    connect(m_controller, &DriverController::cleared, this, [this] {
        if (m_closing)
            QTimer::singleShot(0, this, &QWidget::close);
    });
#ifdef GPU_DEVELOPMENT
    if (m_testOpenDetails)
        connect(qApp, &QApplication::focusChanged, this, [this](QWidget*, QWidget* now) {
            if (!now)
                return;
            if (m_detailsDialog && m_detailsDialog->isVisible() && now->window() == m_detailsDialog)
            {
                if (now->objectName() == "packageTable" || now->objectName() == "closeDetailsButton")
                {
                    std::printf("DETAILS_FOCUS=%s\n", qPrintable(now->objectName()));
                    std::fflush(stdout);
                }
            }
            else if ((!m_detailsDialog || !m_detailsDialog->isVisible()) && now == m_details)
            {
                std::puts("DETAILS_FOCUS_RETURN=planDetailsButton");
                std::fflush(stdout);
            }
        });
#endif
}

void MainWindow::showInstallConfirmation()
{
    if (m_controller->state() != DriverController::State::ConfirmingInstall || m_installDialog)
        return;
    auto* dialog = new QDialog(this);
    m_installDialog = dialog;
    dialog->setObjectName("installConfirmationDialog");
    dialog->setWindowTitle(sourced(QStringLiteral("确认本次驱动安装")));
    dialog->setWindowModality(Qt::WindowModal);
    auto* layout = new QVBoxLayout(dialog);
    auto* hint = label(sourced(QStringLiteral("请核对全部组件、依赖和版本。安装会修改系统软件包，可能需要联网。安装开始后不能取消；完成后请手动重启并验证显卡功能。")), "installRiskLabel");
    hint->setWordWrap(true);
    layout->addWidget(hint);
    auto* plan = new QPlainTextEdit(dialog);
    plan->setObjectName("installConfirmationPlan");
    plan->setAccessibleName(QStringLiteral("本次完整安装计划及风险"));
    plan->setReadOnly(true);
    plan->setPlainText(m_controller->installationPlan());
    plan->moveCursor(QTextCursor::Start);
    layout->addWidget(plan);
    auto* buttons = new QHBoxLayout;
    auto* cancel = button(QStringLiteral("取消"), "cancelPlanButton");
    auto* confirm = button(QStringLiteral("确认并安装"), "approvePlanButton");
    buttons->addStretch();
    buttons->addWidget(cancel);
    buttons->addWidget(confirm);
    layout->addLayout(buttons);
    cancel->setDefault(true);
    confirm->setAutoDefault(false);
    connect(cancel, &QPushButton::clicked, dialog, &QDialog::reject);
    connect(dialog, &QDialog::rejected, m_controller, &DriverController::cancel);
    connect(confirm, &QPushButton::clicked, m_controller, [this] { m_controller->confirmInstall(true); });
    dialog->resize(860, 530);
    dialog->show();
    cancel->setFocus();
}

QString MainWindow::sourced(const QString& text) const
{
    return m_controller->source() == Source::Fake
        ? text + QStringLiteral("（模拟数据／非实测）") : text;
}

void MainWindow::setStatusTone(const QString& tone)
{
    const bool success = tone == "success";
    const bool blocked = tone == "blocked";
    const bool active = tone == "active";
    const QString background = success ? "#E7F5EC" : blocked ? "#FBECEB" : active ? "#E8F1FC" : "#FFF3E1";
    const QString foreground = success ? "#207A43" : blocked ? "#A52D28" : active ? "#245E9B" : "#885718";
    m_statusCard->setStyleSheet(QStringLiteral("QWidget#statusCard { background:%1; border-radius:8px; } QLabel { color:%2; }").arg(background, foreground));
    m_statusIcon->setText(success ? QStringLiteral("✓") : blocked ? QStringLiteral("!") : active ? QStringLiteral("…") : QStringLiteral("i"));
}

void MainWindow::updateComponents(const DetectionResult& result)
{
    m_components->setRowCount(result.packages.size());
    for (int r = 0; r < result.packages.size(); ++r)
    {
        const auto& row = result.packages.at(r);
        const QString status = row.action == "unchanged" ? QStringLiteral("一致") : actionText(row.action);
        const QStringList values{unknown(row.name), currentVersion(row), unknown(row.target), status};
        for (int c = 0; c < values.size(); ++c)
        {
            auto* item = new QTableWidgetItem(values.at(c));
            item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
            item->setToolTip(Qt::mightBeRichText(values.at(c)) ? Qt::convertFromPlainText(values.at(c)) : values.at(c));
            if (c == 3)
            {
                const bool consistent = row.action == "unchanged";
                const bool blocked = row.action == "downgrade" || row.action == "conflict" || status == QStringLiteral("未知");
                item->setForeground(QColor(consistent ? "#207A43" : blocked ? "#A52D28" : "#885718"));
                item->setBackground(QColor(consistent ? "#E7F5EC" : blocked ? "#FBECEB" : "#FFF3E1"));
            }
            m_components->setItem(r, c, item);
        }
    }
    const int rowHeight = qMax(35, m_components->fontMetrics().height() + 10);
    m_components->verticalHeader()->setDefaultSectionSize(rowHeight);
    m_components->setFixedHeight(m_components->horizontalHeader()->sizeHint().height()
        + rowHeight * qBound(1, result.packages.size(), 3) + 2);
    const auto checked = result.preflight.value("zip").toString();
    m_sourceHint->setText(sourced(checked == "checked" ? QStringLiteral("发布包完整性已核对；资源来源尚未验证")
        : checked == "rejected" ? QStringLiteral("发布包校验失败") : QStringLiteral("资源来源尚未验证")));
}

void MainWindow::applyState(quint64 id, DriverController::State state)
{
    using State = DriverController::State;
    if (state >= State::PreparingInstall)
    {
        const bool active = state <= State::Installing;
        const bool confirming = state == State::ConfirmingInstall;
        m_refresh->setEnabled(!active);
        m_details->setEnabled(!active);
        m_install->setEnabled(false);
        m_confirmInstall->setVisible(confirming);
        m_cancelInstall->setVisible(m_controller->canCancelInstall());
        m_progress->setVisible(active && !confirming);
        if (state == State::PreparingInstall && m_installRound != id)
        {
            m_installRound = id;
            m_log->beginRound(id);
        }
        const QString text = state == State::PreparingInstall ? QStringLiteral("等待授权或 APT 预检／取消完成")
            : confirming ? QStringLiteral("请在确认弹窗中核对本次完整 APT 计划及风险")
            : state == State::RecheckingInstall ? QStringLiteral("正在复核安装前条件，请勿关闭程序")
            : state == State::Installing ? QStringLiteral("正在安装及验证，请勿关闭程序")
            : state == State::InstallSucceeded ? QStringLiteral("软件包安装验证成功，请手动重启；GPU 功能尚未验证")
            : state == State::NoChanges ? QStringLiteral("软件包版本一致，无需安装；请重新检测")
            : state == State::InstallCancelled ? QStringLiteral("已取消，未执行安装")
            : state == State::PlanChanged ? QStringLiteral("APT 计划已变化，未执行安装；请重新检测并确认")
            : state == State::InstallSpaceInsufficient ? QStringLiteral("磁盘空间不足，未执行安装；请释放空间后重新检测")
            : state == State::InstallBusy ? QStringLiteral("包管理器繁忙，未执行安装；请稍后重新检测")
            : state == State::InstallConditionsUnknown ? QStringLiteral("无法核实安装前条件，未执行安装；请检查日志后重新检测")
            : state == State::InstallFailed ? QStringLiteral("授权或预检失败，请检查日志后重新检测")
            : QStringLiteral("安装失败或结果未知，可能部分完成；请检查日志及包状态，完成必要恢复后再重试");
        m_status->setText(sourced(state == State::InstallSucceeded ? QStringLiteral("安装成功")
            : state == State::Installing ? QStringLiteral("正在安装及验证")
            : state == State::InstallUnknown || state == State::InstallFailed ? QStringLiteral("安装失败或结果未知") : text));
        updateComponents(m_controller->current());
        const bool beforeSnapshot = state != State::InstallSucceeded && !m_controller->current().packages.isEmpty();
        m_statusHint->setText(sourced(text + (beforeSnapshot ? QStringLiteral("；表格为安装前检测结果，当前状态待重新检测。") : QString())));
        m_reason->hide();
        setStatusTone(active ? "active" : state == State::InstallSucceeded || state == State::NoChanges ? "success" : "blocked");
        if (state == State::PreparingInstall && m_installRound == id) m_logToggle->setChecked(true);
        if (!active && state != State::InstallSucceeded && state != State::NoChanges && state != State::InstallCancelled)
            m_logToggle->setChecked(true);
        m_install->setText(state == State::NoChanges ? QStringLiteral("无需安装") : QStringLiteral("开始安装"));
        m_install->setAccessibleName(m_install->text());
        if (!active)
            m_log->appendDiagnostic(id, text);
        m_installReason->setText(confirming ? sourced(QStringLiteral("请核对本次 APT 计划")) : QString());
        m_confirmInstall->setAccessibleDescription(sourced(text));
        m_install->setAccessibleDescription(sourced(text));
        if (!confirming && m_installDialog)
        {
            m_installDialog->hide();
            m_installDialog->deleteLater();
            m_installDialog = nullptr;
        }
        if (!active)
        {
            m_log->endRound(id);
        }
        return;
    }
    const bool checking = state == State::Checking;
    const bool fake = m_controller->source() == Source::Fake;
    const auto& result = m_controller->current();
    m_refresh->setEnabled(!checking);
    m_progress->setVisible(checking);
    // 检测详情包含阻断诊断，即使没有可用逐包计划也允许查看。
    m_details->setEnabled(!checking && state != State::Idle);
    const bool available = !checking && m_controller->canPrepareInstall();
    m_install->setEnabled(available);
    const bool noChanges = state == State::UpToDate;
    m_installReason->setText(available ? QStringLiteral("先授权并查看 APT 安装计划")
        : noChanges ? QStringLiteral("版本一致，无需安装") : checking ? QStringLiteral("正在检测，暂不可安装") : QStringLiteral("当前无法安装，请查看检测结果"));
    m_install->setText(noChanges ? QStringLiteral("无需安装") : QStringLiteral("开始安装"));
    m_install->setAccessibleName(m_install->text());
    m_install->setAccessibleDescription(m_installReason->text());
    if (checking)
    {
        m_log->beginRound(id);
        if (m_detailsDialog)
            m_detailsDialog->reject();
        for (auto* field : {m_osName, m_osVersion, m_cpu, m_deb})
            field->setText(sourced(QStringLiteral("检测中")));
        for (auto* field : {m_current, m_target, m_package, m_planSummary})
            field->setText(sourced(QStringLiteral("检测中")));
        m_reason->setText(sourced(QStringLiteral("正在检测系统与架构…")));
        m_status->setText(sourced(QStringLiteral("正在检测")));
        m_statusHint->setText(sourced(QStringLiteral("正在检查系统与驱动组件，请稍候。")));
        m_reason->hide();
        updateComponents(result);
        setStatusTone("active");
    }
    else
    {
#ifdef GPU_DEVELOPMENT
        if (!m_desktopTest || !m_testLogStress || id != 1 || !fake || m_closing)
#endif
            m_log->endRound(id);
        const bool upgrade = std::any_of(result.packages.cbegin(), result.packages.cend(), [](const PackageRow& row) { return row.action == "upgrade"; });
        if (noChanges) m_sourceHint->setText(sourced(QStringLiteral("资源来源尚未验证")));
        m_status->setText(sourced(available ? (upgrade ? QStringLiteral("可升级驱动") : QStringLiteral("可安装驱动"))
            : noChanges ? QStringLiteral("驱动版本一致，无需安装")
            : fake && state == State::Ready ? QStringLiteral("模拟计划就绪（不可安装）") : QStringLiteral("无法安装")));
        m_statusHint->setText(sourced(noChanges ? QStringLiteral("%1 个驱动组件均已达到目标版本").arg(result.packages.size())
            : available ? QStringLiteral("需管理员授权并确认完整安装计划；依赖可能联网。")
            : QStringLiteral("请核对检测结果及处理建议。")));
        // 阻断原因必须留在主界面；正常同版诊断转入详情。
        m_reason->setVisible(!noChanges);
        setStatusTone(noChanges ? "success" : available || (fake && state == State::Ready) ? "neutral" : "blocked");
#ifdef GPU_DEVELOPMENT
        if (m_desktopTest && m_testLogStress) m_logToggle->setChecked(true);
#endif
        if (m_desktopTest && !m_closing)
        {
            reportDesktop(id);
#ifdef GPU_DEVELOPMENT
            if (m_testOpenDetails && id == 1 && m_details->isEnabled())
                QTimer::singleShot(0, m_details, &QPushButton::click);
            if (m_testLogStress && id == 1 && fake)
                startLogStress(id);
#endif
        }
    }
}

void MainWindow::applyResult(const DetectionResult& result)
{
    m_osName->setText(sourced(unknown(result.os.name)));
    m_osVersion->setText(sourced(unknown(result.os.version)));
    m_cpu->setText(sourced(unknown(result.cpuRaw) + (result.cpu.isEmpty() || result.cpu == result.cpuRaw
        ? QString() : QStringLiteral("（%1）").arg(result.cpu))));
    m_deb->setText(sourced(unknown(result.deb)));
    m_gpu->setText(sourced(result.gpu));
    m_reason->setText(sourced(result.reason + " " + result.advice));
    updateComponents(result);
    if (m_controller->source() == Source::Real)
    {
        const bool hasRows = !result.packages.isEmpty();
        m_current->setText(hasRows ? versionSummary(result.packages, true) : result.currentVersion);
        m_target->setText(hasRows ? versionSummary(result.packages, false) : result.targetVersion);
        m_package->setText(result.packageStatus);
        m_planSummary->setText(m_controller->state() == DriverController::State::InstallSucceeded
            ? QStringLiteral("共 %1 个包，安装后版本已核验。").arg(result.packages.size())
            : !hasRows ? QStringLiteral("暂无逐包计划。")
            : result.preflight.value("deb") == QJsonValue("checked")
                ? (result.preflight["previewRc"] == QJsonValue(0)
                    ? QStringLiteral("共 %1 个包，可查看原脚本完整 APT 预览；实际执行仍需安全核实及确认。")
                    : result.preflight["previewRc"] == QJsonValue(21)
                        ? QStringLiteral("共 %1 个包，版本一致，无需安装。")
                        : QStringLiteral("共 %1 个包，预检阻断，可查看逐包状态。")).arg(result.packages.size())
                : QStringLiteral("仅已核实 %1 个包，组件检查失败，禁止安装。").arg(result.packages.size()));
        return;
    }
    const bool hasPlan = result.planValid && !result.packages.isEmpty();
    m_current->setText(sourced(hasPlan ? versionSummary(result.packages, true) : QStringLiteral("未知")));
    m_target->setText(sourced(hasPlan ? versionSummary(result.packages, false) : QStringLiteral("未知")));
    m_package->setText(sourced(hasPlan ? QStringLiteral("模拟计划有效") : QStringLiteral("无有效计划")));
    m_planSummary->setText(sourced(hasPlan ? QStringLiteral("共 %1 个包，可查看逐包计划。").arg(result.packages.size())
                                         : QStringLiteral("暂无逐包计划。")));
}

void MainWindow::showDetails()
{
    const auto& result = m_controller->current();
    if (!m_details->isEnabled() || m_controller->state() == DriverController::State::Checking
        || m_detailsDialog)
        return;
    auto* dialog = new QDialog(this);
    m_detailsDialog = dialog;
    dialog->setObjectName("planDetailsDialog");
    dialog->setWindowTitle(sourced(QStringLiteral("逐包计划")));
    dialog->setAccessibleDescription(QStringLiteral("只读逐包计划"));
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->resize(760, 420);
    auto* layout = new QVBoxLayout(dialog);
    auto* reason = label(sourced(result.reason + " " + result.advice), "detailsReasonLabel",
                         QStringLiteral("计划原因"));
    auto* reasonScroll = new ReasonScrollArea(reason);
    reasonScroll->setObjectName("detailsReasonScrollArea");
    reasonScroll->setAccessibleName(QStringLiteral("计划原因滚动区"));
    reasonScroll->setAccessibleDescription(QStringLiteral("只读计划原因；内容超出时可用方向键或翻页键阅读"));
    reasonScroll->setWidgetResizable(true);
    reasonScroll->setFrameShape(QFrame::NoFrame);
    reasonScroll->setFocusPolicy(Qt::StrongFocus);
    reasonScroll->setFixedHeight(qBound(40, reason->heightForWidth(700) + 4, 144));
    layout->addWidget(reasonScroll);
    auto* summary = new QPlainTextEdit(dialog);
    summary->setObjectName("diagnosticDetailsText");
    summary->setAccessibleName(QStringLiteral("完整检测信息"));
    summary->setReadOnly(true);
    QStringList diagnosticLines;
    for (auto* field : {m_osName, m_osVersion, m_cpu, m_deb, m_gpu, m_current, m_target, m_package, m_planSummary})
        diagnosticLines << field->accessibleDescription() + QStringLiteral("：") + field->text();
    const auto resource = result.preflight.value("resource").toObject();
    if (!resource.isEmpty())
        diagnosticLines << QStringLiteral("资源路径：") + resource.value("path").toString()
                        << QStringLiteral("SHA-256：") + resource.value("sha256").toString();
    if (!result.preflight.isEmpty())
    {
        const auto risks = result.preflight.value("risks").toObject();
        const auto zip = result.preflight.value("zip").toString();
        const auto deb = result.preflight.value("deb").toString();
        const auto checkText = [](const QString& value) { return value == "checked" ? QStringLiteral("通过")
            : value == "rejected" ? QStringLiteral("失败") : QStringLiteral("尚未核实"); };
        const auto locks = risks.value("locks").toString();
        const auto space = risks.value("space").toString();
        const auto dependencies = risks.value("dependencies").toString();
        diagnosticLines << QStringLiteral("ZIP 完整性：") + checkText(zip)
                        << QStringLiteral("DEB 检查：") + checkText(deb)
                        << QStringLiteral("来源真实性：") + (result.preflight.value("trust").toString() == "unverified" ? QStringLiteral("未验证（完整性校验不代表来源认证）") : QStringLiteral("尚未核实"))
                        << QStringLiteral("包管理锁：") + (locks == "observedFree" ? QStringLiteral("观察时未占用（非独占）") : locks == "busy" ? QStringLiteral("已占用") : QStringLiteral("未知"))
                        << QStringLiteral("磁盘空间：") + (space == "targetEstimateOnly" ? QStringLiteral("目标包初步估计满足，实际峰值待确认") : space == "insufficient" ? QStringLiteral("不足或不可写") : space == "noTargetChanges" ? QStringLiteral("目标包无计划变更") : QStringLiteral("尚未核实"))
                        << QStringLiteral("依赖：") + (dependencies == "simulated" ? QStringLiteral("APT 模拟通过，可能联网") : dependencies == "blocked" ? QStringLiteral("APT 预检阻断") : dependencies == "noChanges" ? QStringLiteral("无需变更，依赖尚未核实") : QStringLiteral("尚未检查"));
        for (const auto& entry : result.preflight.value("rows").toArray())
        {
            const auto row = entry.toObject();
            diagnosticLines << QStringLiteral("%1：架构 %2，包 SHA-256 %3，大小 %4 字节").arg(row.value("name").toString(), row.value("architecture").toString(), row.value("sha256").toString()).arg(row.value("size").toDouble());
        }
    }
    if (m_controller->state() >= DriverController::State::PreparingInstall
        && m_controller->state() != DriverController::State::InstallSucceeded && !result.packages.isEmpty())
        diagnosticLines.prepend(QStringLiteral("以下为安装前检测结果，当前状态待重新检测。"));
    summary->setPlainText(diagnosticLines.join('\n'));
    summary->setMaximumHeight(115);
    layout->addWidget(summary);
    auto* table = new QTableWidget(result.packages.size(), 5, dialog);
    table->setObjectName("packageTable");
    table->setAccessibleName(sourced(QStringLiteral("逐包计划表格")));
    table->setAccessibleDescription(QStringLiteral("只读包名、版本、架构及动作"));
    table->setHorizontalHeaderLabels({QStringLiteral("包名"), QStringLiteral("当前版本"),
        QStringLiteral("目标版本"), QStringLiteral("DEB 架构"), QStringLiteral("动作")});
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSortingEnabled(false);
    table->setTabKeyNavigation(false);
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    table->verticalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    table->setWordWrap(false);
    table->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    table->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    for (int row = 0; row < result.packages.size(); ++row)
    {
        const auto& package = result.packages.at(row);
        const QStringList values{unknown(package.name), currentVersion(package), unknown(package.target),
            unknown(package.architecture), actionText(package.action)};
        for (int col = 0; col < values.size(); ++col)
        {
            auto* item = new QTableWidgetItem(values.at(col));
            item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
            // QToolTip otherwise interprets markup-like package names as rich text.
            item->setToolTip(Qt::mightBeRichText(values.at(col)) ? Qt::convertFromPlainText(values.at(col)) : values.at(col));
            table->setItem(row, col, item);
        }
    }
    layout->addWidget(table, 1);
    const auto previewText = result.preflight.value("preview").toString();
    QPlainTextEdit* preview = nullptr;
    if (result.source == Source::Real && !previewText.isEmpty())
    {
        preview = new QPlainTextEdit(dialog);
        preview->setObjectName("aptPreviewText");
        preview->setAccessibleName(QStringLiteral("原脚本完整 APT 只读预览"));
        preview->setReadOnly(true);
        preview->setPlainText(previewText);
        preview->moveCursor(QTextCursor::Start);
        layout->addWidget(preview, 2);
        dialog->resize(860, 560);
    }
    auto* close = button(QStringLiteral("关闭详情"), "closeDetailsButton");
    layout->addWidget(close, 0, Qt::AlignRight);
    // Set up the full focus chain before short content disables the reason stop.
    QWidget::setTabOrder(table, reasonScroll);
    if (preview)
    {
        QWidget::setTabOrder(reasonScroll, preview);
        QWidget::setTabOrder(preview, close);
    }
    else QWidget::setTabOrder(reasonScroll, close);
    QWidget::setTabOrder(close, summary);
    const auto updateReasonFocus = [reasonScroll, close] {
        const bool overflow = reasonScroll->verticalScrollBar()->maximum() > 0
            || reasonScroll->horizontalScrollBar()->maximum() > 0;
        if (!overflow && reasonScroll->hasFocus())
            close->setFocus(Qt::TabFocusReason);
        reasonScroll->setFocusPolicy(overflow ? Qt::StrongFocus : Qt::NoFocus);
    };
    connect(reasonScroll->verticalScrollBar(), &QScrollBar::rangeChanged, dialog, updateReasonFocus);
    connect(reasonScroll->horizontalScrollBar(), &QScrollBar::rangeChanged, dialog, updateReasonFocus);
    updateReasonFocus();
    connect(close, &QPushButton::clicked, dialog, &QDialog::reject);
    connect(dialog, &QDialog::finished, this, [this] {
        if (m_details->isEnabled() && isVisible() && !m_closing)
        {
            activateWindow();
            m_details->setFocus(Qt::OtherFocusReason);
        }
    });
    dialog->open();
    table->setFocus();
#ifdef GPU_DEVELOPMENT
    if (m_testOpenDetails)
        reportDetails();
#endif
}

void MainWindow::reportDesktop(quint64 id)
{
    QString report = QStringLiteral("platform=%1\nsize=%2x%3\nos_name=%4\nos_version=%5\ncpu=%6\ndeb=%7\n")
        .arg(QApplication::platformName()).arg(width()).arg(height())
        .arg(singleLine(m_osName->text()), singleLine(m_osVersion->text()),
             singleLine(m_cpu->text()), singleLine(m_deb->text()))
        + QStringLiteral("status=%1\ninstall=%2\nrefresh=%3\ndetails=%4\nmode=%5\ntask_id=%6\n")
              .arg(m_status->text()).arg(m_install->isEnabled()).arg(m_refresh->isEnabled())
              .arg(m_details->isEnabled()).arg(m_controller->current().source == Source::Real ? "real" : "fake").arg(id)
        + QStringLiteral("current=%1\ntarget=%2\npackage=%3\ngpu=%4\nreason=%5\n")
              .arg(m_current->text(), m_target->text(), m_package->text(), m_gpu->text(), singleLine(m_reason->text()));
    if (m_controller->source() == Source::Fake)
        for (const auto& line : m_log->toPlainText().split('\n'))
            report += QStringLiteral("log_line=") + singleLine(line) + '\n';
    report += QStringLiteral("style=%1\nlogical_dpi=%2\ndevice_pixel_ratio=%3\nDESKTOP_STATE\n")
        .arg(singleLine(QApplication::style()->objectName())).arg(logicalDpiX()).arg(devicePixelRatioF());
    const auto bytes = report.toUtf8();
    std::fwrite(bytes.constData(), 1, bytes.size(), stdout);
    std::fflush(stdout);
}

#ifdef GPU_DEVELOPMENT
void MainWindow::startLogStress(quint64 id)
{
    // Keep the first simulated round open until the synthetic stream actually ends.
    const quint64 round = id;
    m_refresh->setEnabled(false);
    auto* producer = new QTimer(this);
    auto* heartbeat = new QTimer(this);
    producer->setInterval(1);
    heartbeat->setInterval(20);
    heartbeat->setTimerType(Qt::PreciseTimer);
    struct Stress
    {
        QElapsedTimer clock;
        qint64 lastTick = 0, maxGap = 0;
        int ticks = 0, bytes = 0, lines = 0, oversized = 0;
        bool finished = false, bounded = true;
    };
    const auto stress = std::make_shared<Stress>();
    const auto checkBounds = [this, stress] {
        stress->bounded &= m_log->unfinishedUnits() <= LogView::CharacterLimit
            && m_log->pendingUnits() <= LogView::CharacterLimit
            && m_log->document()->characterCount() <= LogView::CharacterLimit
            && m_log->document()->blockCount() <= LogView::BlockLimit
            && m_log->largestBatch() <= LogView::BatchLimit;
    };
    connect(heartbeat, &QTimer::timeout, this, [stress, checkBounds] {
        ++stress->ticks;
        const auto now = stress->clock.elapsed();
        stress->maxGap = qMax(stress->maxGap, now - stress->lastTick);
        stress->lastTick = now;
        checkBounds();
    });
    connect(producer, &QTimer::timeout, this, [=] {
        using Channel = LogView::Channel;
        const auto feed = [=](Channel channel, const QByteArray& data) {
            m_log->feed(round, channel, data);
            stress->bytes += data.size();
            checkBounds();
        };
        if (stress->lines < 6400)
        {
            QByteArray data;
            for (int n = 0; n < 10; ++n, ++stress->lines)
                data += QByteArray("fixture-") + QByteArray::number(stress->lines) + ':' + QByteArray(330, 'a') + '\n';
            feed(Channel::Primary, data);
            // Controlled synthetic text exercises the same filter, never print the input.
            feed(Channel::Auxiliary, "to");
            feed(Channel::Auxiliary, "ken=FAKE-TOKEN\n");
        }
        else if (stress->oversized < 132)
        {
            if (stress->oversized == 0)
                feed(Channel::Primary, "password=FAKE-OVERSIZE");
            feed(Channel::Primary, QByteArray(LogView::ChunkLimit, 'x'));
            ++stress->oversized;
        }
        else if (!stress->finished)
        {
            feed(Channel::Primary, "\npressure complete\n");
            m_log->endRound(round);
            stress->finished = true;
            producer->setInterval(LogView::BatchInterval);
        }
        checkBounds();
        if (!stress->finished || !m_log->drained())
            return;
        producer->stop();
        heartbeat->stop();
        // 先检查简洁视图，再切换完整日志验证原始保留和可见性合同。
        auto* summary = findChild<QPlainTextEdit*>("logSummaryView");
        stress->bounded &= summary->document()->blockCount() == m_log->document()->blockCount()
            && summary->toPlainText().startsWith(QStringLiteral("日志已达到保留上限，较早记录已丢弃。"))
            && summary->toPlainText().endsWith("pressure complete")
            && summary->horizontalScrollBar()->maximum() == 0;
        findChild<QPushButton*>("fullLogToggleButton")->setChecked(true);
        m_log->verticalScrollBar()->setValue(0);
        m_log->horizontalScrollBar()->setValue(0);
        findChild<QScrollArea*>("driverContentScrollArea")->ensureWidgetVisible(m_log);
        const auto text = m_log->toPlainText();
        const bool truncated = text.startsWith(QStringLiteral("日志已达到保留上限，较早记录已丢弃。"));
        const bool visible = m_log->isVisible() && !m_log->viewport()->visibleRegion().isEmpty()
            && m_log->verticalScrollBar()->value() == 0;
        bool sourced = true;
        for (const auto& line : text.split('\n'))
            sourced &= line.contains(QStringLiteral("模拟数据／非实测"));
        m_refresh->setEnabled(true);
        const auto elapsed = stress->clock.elapsed();
        const auto gap = qMax(stress->maxGap, elapsed - stress->lastTick);
        if (!(stress->bounded && stress->bytes >= 2 * 1024 * 1024 && stress->lines >= 6000
              && stress->oversized == 132 && stress->ticks >= 5 && gap < 1000 && elapsed < 30000
              && truncated && sourced && visible && m_log->isReadOnly() && m_export->isEnabled()
              && text.endsWith("pressure complete") && text.contains(QStringLiteral("超长诊断已抑制"))
              && text.contains(QStringLiteral("敏感诊断已抑制")) && !text.contains("FAKE-TOKEN")
              && !text.contains("FAKE-OVERSIZE")))
        {
            std::puts("DESKTOP_LOG_CHECK_FAILED");
            std::fflush(stdout);
            return;
        }
        std::printf("stress_source=synthetic (non-measured)\nstress_task_id=%llu\n"
                    "stress_bytes=%d\nstress_lines=%d\nstress_oversized_chunks=%d\n"
                    "stress_heartbeat_interval_ms=%d\nstress_heartbeat_ticks=%d\nstress_heartbeat_max_gap_ms=%lld\n"
                    "stress_elapsed_ms=%lld\nstress_retained_units=%d\nstress_blocks=%d\n"
                    "stress_pending_units=%d\nstress_unfinished_units=%d\nstress_largest_batch=%d\n"
                    "stress_truncated=%d\nstress_visible=%d\nstress_readonly=%d\nstress_export=%d\n"
                    "stress_drained=%d\nstress_bounds=%d\nstress_source_marked=%d\nDESKTOP_LOG_STATE\n",
                    static_cast<unsigned long long>(round), stress->bytes, stress->lines, stress->oversized,
                    heartbeat->interval(), stress->ticks, static_cast<long long>(gap), static_cast<long long>(elapsed),
                    m_log->document()->characterCount(), m_log->document()->blockCount(), m_log->pendingUnits(),
                    m_log->unfinishedUnits(), m_log->largestBatch(), truncated, visible, m_log->isReadOnly(),
                    m_export->isEnabled(), m_log->drained(), stress->bounded, sourced);
        std::fflush(stdout);
    });
    stress->clock.start();
    heartbeat->start();
    producer->start();
}

void MainWindow::reportDetails()
{
    if (!m_detailsDialog || !m_detailsDialog->isVisible())
        return;
    const auto* table = m_detailsDialog->findChild<QTableWidget*>("packageTable");
    if (!table)
        return;
    QString report = QStringLiteral("details_title=%1\ndetails_rows=%2\ndetails_columns=%3\n")
        .arg(singleLine(m_detailsDialog->windowTitle())).arg(table->rowCount()).arg(table->columnCount());
    QStringList headers;
    for (int col = 0; col < table->columnCount(); ++col)
        headers << singleLine(table->horizontalHeaderItem(col)->text());
    report += QStringLiteral("details_headers=") + headers.join('|') + '\n';
    for (int row = 0; row < table->rowCount(); ++row)
    {
        QStringList values;
        for (int col = 0; col < table->columnCount(); ++col)
            values << singleLine(table->item(row, col)->text());
        report += QStringLiteral("details_row=") + values.join('|') + '\n';
    }
    report += QStringLiteral("details_reason=") + singleLine(m_detailsDialog->findChild<QLabel*>("detailsReasonLabel")->text())
        + QStringLiteral("\nDESKTOP_DETAILS\n");
    const auto bytes = report.toUtf8();
    std::fwrite(bytes.constData(), 1, bytes.size(), stdout);
    std::fflush(stdout);
}
#endif

void MainWindow::closeEvent(QCloseEvent* event)
{
    if (m_controller->installing())
    {
        event->ignore();
        m_installReason->setText(QStringLiteral("安装流程尚未结束，请等待；确认前可取消。"));
        m_statusHint->setText(sourced(m_installReason->text()));
        return;
    }
    m_closing = true;
    const bool exportClosed = m_log->closeExport();
    if (m_detailsDialog)
        m_detailsDialog->reject();
    if (!exportClosed || m_controller->busy())
    {
        event->ignore();
        m_controller->cancel();
        return;
    }
    QMainWindow::closeEvent(event);
}

std::unique_ptr<MainWindow> createDefaultWindow(const QStringList& arguments)
{
    bool observe = false;
    bool openDetails = false;
    bool logStress = false;
    QSize size(1000, 680);
    std::unique_ptr<IBackend> backend;
#ifdef GPU_DEVELOPMENT
    if (arguments.size() >= 3 && arguments.at(1) == "--fake-scenario")
    {
        const auto scenario = arguments.at(2);
        if (arguments.size() >= 4 && arguments.at(3) == "--desktop-test")
        {
            observe = true;
            if (arguments.size() == 5 && scenario == "mixed" && arguments.at(4) == "--test-open-details")
                openDetails = true;
            else if (arguments.size() == 5 && scenario == "mixed" && arguments.at(4) == "--test-log-stress")
                logStress = true;
            else if (arguments.size() != 4)
                return {};
        }
        else if (arguments.size() != 3)
            return {};
        if (scenario == "ready")
            backend = std::make_unique<FakeBackend>(FakeBackend::Scenario::Ready);
        else if (scenario == "blocked")
            backend = std::make_unique<FakeBackend>(FakeBackend::Scenario::Blocked);
        else if (scenario == "mixed")
            backend = std::make_unique<FakeBackend>(FakeBackend::Scenario::Mixed);
        else
            return {};
    }
    else if (arguments.size() == 5 && arguments.mid(1) == QStringList{"--desktop-test", "--fake-scenario", "mixed", "--test-log-stress"})
    {
        observe = logStress = true;
        backend = std::make_unique<FakeBackend>(FakeBackend::Scenario::Mixed);
    }
    else if (arguments.size() == 2 && arguments.at(1) == "--desktop-test")
        observe = true;
    else if (arguments.size() == 4 && arguments.at(1) == "--desktop-test"
             && arguments.at(2) == "--test-size"
             && (arguments.at(3) == "800x560" || arguments.at(3) == "1000x680"))
    {
        observe = true;
        if (arguments.at(3) == "800x560")
            size = QSize(800, 560);
    }
    else
#endif
    if (arguments.size() != 1)
        return {};
    if (!backend)
        backend = std::make_unique<DriverBackend>();
    auto window = std::make_unique<MainWindow>(backend.release(), observe, openDetails, logStress);
    window->resize(size);
    window->show();
    QTimer::singleShot(0, window->controller(), &DriverController::refresh);
    return window;
}
