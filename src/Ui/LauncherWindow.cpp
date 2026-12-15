#include "Ui/LauncherWindow.h"

#include "Core/AppSettings.h"
#include "Core/LaunchService.h"
#include "Core/PluginHost.h"
#include "Core/QtCompat.h"
#include "Core/SearchService.h"
#include "Platform/WindowUtils.h"
#include "Ui/ElidedLabel.h"
#include "Ui/PanelResizeGrip.h"
#include "Ui/ResultColumns.h"
#include "Ui/ResultDelegate.h"
#include "Ui/ResultModel.h"

#include <QAbstractItemView>
#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QCursor>
#include <QEventLoop>
#include <QFontMetrics>
#include <QGuiApplication>
#include <QGraphicsDropShadowEffect>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QMenu>
#include <QScreen>
#include <QSignalBlocker>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

namespace {
/** 面板默认宽度（窗口宽度，含左右阴影留白）。 */
const int kDefaultPanelWidth = 760;
const int kEditHeight = 62;
const int kRowHeight = 54;
const int kShadowMarginX = 26;
const int kShadowMarginTop = 22;
const int kShadowMarginBottom = 26;
const int kFooterHeight = 36;
/** 卡片自身的上下边框（QFrame 1px × 2）：布局的最小高度会把它算进去，手算时也要计入。 */
const int kCardBorder = 2;
/**
 * 面板宽度的下限：底栏的快捷键提示是一整行中文，再窄就换行/截断了。
 * 底栏两个标签换成了 ElidedLabel（minimumSizeHint 宽度为 0），
 * 否则布局的最小宽度会把窗口撑到这个下限之外，用户就再也拖不窄了。
 */
const int kMinPanelWidth = 520;
/** 边缘拖拽把手的命中宽度（画出来的竖条比它细）。 */
const int kGripHitWidth = 10;
/**
 * 插件一次最多返回多少条结果。
 * 程序检索仍按“最大候选数”显示前几条；插件（尤其是文件搜索）要求把命中都列出来，
 * 面板按屏幕剩余高度展开，装不下的部分用滚动条浏览。
 */
const int kPluginResultLimit = 10000;
/** 面板底边与屏幕可用区底边之间保留的缝隙。 */
const int kScreenBottomGap = 8;

/**
 * 插件模式下列表能展开成多少行。
 * 插件（文件搜索尤甚）一次可能命中上千条，面板高度不再按“最大候选数”封顶，
 * 而是尽量铺满所在屏幕的剩余高度，超出部分交给列表滚动条。
 */
int pluginRowsFittingScreen(const QRect &panelGeometry, int minRows, int rowHeight,
                             int headerHeight)
{
    // 以面板自己所在的屏幕为准：多显示器时按鼠标所在屏幕算会算错（placeCenterTop 也按同一屏幕摆放）
    QScreen *screen = nullptr;
    const QList<QScreen *> screens = QGuiApplication::screens();
    for (QScreen *candidate : screens) {
        if (candidate->geometry().contains(panelGeometry.topLeft())) {
            screen = candidate;
            break;
        }
    }
    if (screen == nullptr)
        screen = listeryScreenAtCursor();
    if (screen == nullptr)
        screen = QGuiApplication::primaryScreen();
    if (screen == nullptr)
        return minRows;

    const int chromeHeight = kEditHeight + kCardBorder + kFooterHeight + 1
                             + kShadowMarginTop + kShadowMarginBottom + headerHeight;
    const int room = screen->availableGeometry().bottom() - panelGeometry.top()
                     - kScreenBottomGap - chromeHeight;
    return qMax(minRows, room / qMax(1, rowHeight));
}

/** 插件行 action 里的文件路径：run:（打开）/ open:（定位）才有路径。 */
QString pluginActionPath(const QString &action)
{
    if (action.startsWith(QStringLiteral("run:")))
        return action.mid(4);
    if (action.startsWith(QStringLiteral("open:")))
        return action.mid(5);
    return QString();
}
} // namespace

LauncherWindow::LauncherWindow(SearchService *service, int maxResults, QWidget *parent)
    : QWidget(parent)
    , m_service(service)
    , m_maxResults(maxResults)
{
    setWindowFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint
                   | Qt::NoDropShadowWindowHint);
    setAttribute(Qt::WA_TranslucentBackground, true);
    setWindowTitle(QStringLiteral("Listery"));
    // 面板宽度不再写死：用户可以拖动卡片左右边缘自由调整，这里只给出下限。
    setMinimumWidth(minimumPanelWidth());
    m_panelWidth = kDefaultPanelWidth;

    m_debounce = new QTimer(this);
    m_debounce->setSingleShot(true);
    m_debounce->setInterval(35);
    connect(m_debounce, &QTimer::timeout, this, &LauncherWindow::performSearch);

    if (m_service)
        connect(m_service, &SearchService::resultsReady, this, &LauncherWindow::applyResults);

    buildUi();
    qApp->installEventFilter(this);
}

LauncherWindow::~LauncherWindow()
{
    if (qApp)
        qApp->removeEventFilter(this);
}

void LauncherWindow::buildUi()
{
    auto *outerLayout = new QVBoxLayout(this);
    outerLayout->setContentsMargins(kShadowMarginX, kShadowMarginTop,
                                    kShadowMarginX, kShadowMarginBottom);
    outerLayout->setSpacing(0);
    // 默认的 SetDefaultConstraint 会把窗口 minimumHeight 抬到布局当前的最小高度，
    // 而这个值只会随展开状态上抬、不会随列表隐藏回落，之后 resize() 会被它钳住，
    // 表现就是“Enter 启动后再唤起面板缩不回输入框高度”。改由我们自己算高度。
    outerLayout->setSizeConstraint(QLayout::SetNoConstraint);

    m_card = new QFrame(this);
    m_card->setObjectName(QStringLiteral("launcherCard"));
    m_card->setFrameShape(QFrame::NoFrame);

    auto *shadow = new QGraphicsDropShadowEffect(m_card);
    shadow->setBlurRadius(38);
    shadow->setOffset(0, 10);
    shadow->setColor(QColor(15, 23, 42, 90));
    m_card->setGraphicsEffect(shadow);

    outerLayout->addWidget(m_card);

    auto *cardLayout = new QVBoxLayout(m_card);
    cardLayout->setContentsMargins(0, 0, 0, 0);
    cardLayout->setSpacing(0);

    m_inputRow = new QWidget(m_card);
    m_inputRow->setObjectName(QStringLiteral("inputRow"));
    m_inputRow->setFixedHeight(kEditHeight);
    auto *inputLayout = new QHBoxLayout(m_inputRow);
    inputLayout->setContentsMargins(0, 0, 12, 0);
    inputLayout->setSpacing(0);

    m_edit = new QLineEdit(m_inputRow);
    m_edit->setObjectName(QStringLiteral("searchEdit"));
    m_edit->setPlaceholderText(tr("输入程序名，例如 chrome、excel、git"));
    m_edit->setClearButtonEnabled(false);
    m_edit->setFixedHeight(kEditHeight);
    m_edit->installEventFilter(this);
    connect(m_edit, &QLineEdit::textChanged, this, &LauncherWindow::scheduleSearch);
    inputLayout->addWidget(m_edit, 1);

    // 固定按钮：和输入框同高，不抢焦点；勾选后单击结果不再隐藏面板。
    m_pinButton = new QToolButton(m_inputRow);
    m_pinButton->setObjectName(QStringLiteral("pinButton"));
    m_pinButton->setText(tr("固定"));
    m_pinButton->setCheckable(true);
    m_pinButton->setFocusPolicy(Qt::NoFocus);
    m_pinButton->setCursor(Qt::PointingHandCursor);
    m_pinButton->setToolTip(tr("固定结果面板：选择结果后不隐藏；Esc 仍可关闭"));
    m_pinButton->setFixedSize(54, 28);
    connect(m_pinButton, &QToolButton::toggled, this, [this](bool on) {
        m_pinned = on;
        m_pinButton->setText(on ? tr("已固定") : tr("固定"));
        m_pinButton->setToolTip(on
            ? tr("结果面板已固定：选择后不隐藏，再点一次取消；Esc 仍可关闭")
            : tr("固定结果面板：选择结果后不隐藏；Esc 仍可关闭"));
        m_pinButton->setFixedWidth(on ? 62 : 54);
        emit pinChanged(on);
    });
    inputLayout->addWidget(m_pinButton, 0, Qt::AlignVCenter);
    cardLayout->addWidget(m_inputRow);

    m_separator = new QFrame(m_card);
    m_separator->setObjectName(QStringLiteral("separator"));
    m_separator->setFixedHeight(1);
    cardLayout->addWidget(m_separator);

    m_list = new QListView(m_card);
    m_list->setObjectName(QStringLiteral("resultList"));
    m_list->setFrameShape(QFrame::NoFrame);
    m_list->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_list->setSelectionMode(QAbstractItemView::SingleSelection);
    m_list->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_list->setMouseTracking(true);
    m_list->setUniformItemSizes(true);
    m_list->setFocusPolicy(Qt::NoFocus);
    m_list->setModel(m_model = new ResultModel(this));
    m_list->setItemDelegate(new ResultDelegate(this));
    m_list->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_list, &QListView::clicked, this, [this](const QModelIndex &index) {
        if (!index.isValid())
            return;
        m_list->setCurrentIndex(index);
        activateCurrent(false, false);
    });
    connect(m_list, &QWidget::customContextMenuRequested,
            this, &LauncherWindow::showContextMenu);

    m_columnHeader = new ResultColumnHeader(m_card);
    m_columnHeader->hide();
    connect(m_columnHeader, &ResultColumnHeader::columnClicked,
            this, &LauncherWindow::requestColumnSort);
    connect(m_columnHeader, &ResultColumnHeader::columnsResized,
            this, &LauncherWindow::columnsResized);
    cardLayout->addWidget(m_columnHeader);
    cardLayout->addWidget(m_list);

    m_footer = new QWidget(m_card);
    m_footer->setObjectName(QStringLiteral("footer"));
    m_footer->setFixedHeight(kFooterHeight);
    auto *footerLayout = new QHBoxLayout(m_footer);
    footerLayout->setContentsMargins(20, 0, 18, 0);
    footerLayout->setSpacing(12);

    // 底栏两个标签都用 ElidedLabel：面板宽度可以拖动后，它们随时可能被挤窄，
    // 省略号比生硬截断好看，而且不会把窗口的最小宽度顶起来。
    m_status = new ElidedLabel(tr("索引尚未建立"), m_footer);
    m_status->setObjectName(QStringLiteral("statusLabel"));
    m_status->setMaximumWidth(420);
    footerLayout->addWidget(m_status);
    footerLayout->addStretch(1);

    m_hints = new ElidedLabel(
        tr("↑↓ 选择 · 单击/Enter 运行 · Ctrl+Enter 定位 · Shift+Enter 管理员 · Esc 隐藏"),
        m_footer);
    m_hints->setObjectName(QStringLiteral("hintLabel"));
    m_hints->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    footerLayout->addWidget(m_hints);
    cardLayout->addWidget(m_footer);

    // 卡片左右边缘各放一个拖拽把手：面板是无边框窗口，没有系统边框可以拖，
    // 自己画把手才能让用户自由调整面板宽度（文件搜索的路径列太宽时需要）。
    // 把手不是布局里的成员，位置由 layoutResizeGrips() 跟随卡片尺寸摆。
    m_leftGrip = new PanelResizeGrip(true, m_card);
    m_rightGrip = new PanelResizeGrip(false, m_card);
    connect(m_leftGrip, &PanelResizeGrip::dragStarted, this, [this](int globalX) {
        beginPanelResize(true, globalX);
    });
    connect(m_leftGrip, &PanelResizeGrip::dragMoved, this, [this](int globalX) {
        updatePanelResize(true, globalX);
    });
    connect(m_leftGrip, &PanelResizeGrip::dragEnded, this, [this]() {
        finishPanelResize();
    });
    connect(m_leftGrip, &PanelResizeGrip::doubleClicked, this, [this]() {
        resetPanelWidth();
    });
    connect(m_rightGrip, &PanelResizeGrip::dragStarted, this, [this](int globalX) {
        beginPanelResize(false, globalX);
    });
    connect(m_rightGrip, &PanelResizeGrip::dragMoved, this, [this](int globalX) {
        updatePanelResize(false, globalX);
    });
    connect(m_rightGrip, &PanelResizeGrip::dragEnded, this, [this]() {
        finishPanelResize();
    });
    connect(m_rightGrip, &PanelResizeGrip::doubleClicked, this, [this]() {
        resetPanelWidth();
    });
    layoutResizeGrips();

    setStyleSheet(QStringLiteral(R"(
        #launcherCard {
            background: #FFFFFF;
            border: 1px solid #E4E8EF;
            border-radius: 14px;
        }
        #searchEdit {
            background: transparent;
            border: none;
            padding: 0 22px;
            font-size: 21px;
            color: #1F2329;
            selection-background-color: #CFE1FF;
            selection-color: #1F2329;
        }
        #pinButton {
            background: transparent;
            border: 1px solid #E4E8EF;
            border-radius: 10px;
            color: #8A919B;
            font-size: 11px;
            padding: 0 8px;
        }
        #pinButton:hover {
            background: #F4F6F9;
            border-color: #D6DBE3;
            color: #1F2329;
        }
        #pinButton:checked {
            background: #E7F0FE;
            border-color: #BFD7FF;
            color: #1A6CF0;
            font-weight: 600;
        }
        #separator {
            background: #EDEFF3;
        }
        #resultList {
            background: transparent;
            border: none;
            outline: none;
        }
        #footer {
            background: transparent;
        }
        #statusLabel {
            color: #8A919B;
            font-size: 11px;
        }
        #hintLabel {
            color: #A2A8B0;
            font-size: 11px;
        }
        QScrollBar:vertical {
            width: 8px;
            background: transparent;
            margin: 4px 2px 4px 0;
        }
        QScrollBar::handle:vertical {
            background: #D6DBE3;
            border-radius: 4px;
            min-height: 28px;
        }
        QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical {
            height: 0;
        }
        QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical {
            background: transparent;
        }
    )"));
}

void LauncherWindow::popup()
{
    {
        QSignalBlocker blocker(m_edit);
        m_edit->clear();
    }
    performSearch();
    WindowUtils::placeCenterTop(this);
    show();
    raise();
    WindowUtils::forceActivate(this);
    m_edit->setFocus(Qt::ShortcutFocusReason);
}

void LauncherWindow::setPluginHost(PluginHost *host)
{
    m_pluginHost = host;
    if (m_pluginHost) {
        connect(m_pluginHost, &PluginHost::queryFinished,
                this, &LauncherWindow::applyPluginResults);
    }
}

void LauncherWindow::setSettings(AppSettings *settings)
{
    m_settings = settings;
    if (m_settings)
        setPanelWidth(m_settings->panelWidth());
}

int LauncherWindow::minimumPanelWidth()
{
    return kMinPanelWidth;
}

int LauncherWindow::maximumPanelWidth() const
{
    // 与 placeCenterTop 用同一块屏幕（鼠标所在屏）判断上限，
    // 否则面板可能被拖到屏幕外面还拉不回来。
    QScreen *screen = listeryScreenAtCursor();
    if (!screen)
        screen = QGuiApplication::primaryScreen();
    if (!screen)
        return 1600;
    return qMax(minimumPanelWidth(), screen->availableGeometry().width());
}

void LauncherWindow::setPanelWidth(int width)
{
    applyPanelWidth(width, false);
}

void LauncherWindow::applyPanelWidth(int width, bool keepRightEdge)
{
    const int clamped = qBound(minimumPanelWidth(), width, maximumPanelWidth());
    if (clamped == m_panelWidth)
        return;

    const int previousWidth = m_panelWidth;
    m_panelWidth = clamped;

    // 高度与结果条数无关，拖动时保持不变；只改宽度。
    const int currentHeight = height();
    if (keepRightEdge) {
        // 拖左边时锚住右边缘：窗口整体向左让出新增的宽度，右边缘纹丝不动。
        move(x() + (previousWidth - clamped), y());
    }
    resize(clamped, currentHeight);
    layoutResizeGrips();
    // 列视图里的弹性列（路径等）按可用宽度分配，宽度变了要重画一次。
    if (m_list)
        m_list->viewport()->update();
    if (m_columnHeader)
        m_columnHeader->update();
}

void LauncherWindow::resetPanelWidth()
{
    setPanelWidth(kDefaultPanelWidth);
    if (m_settings)
        m_settings->setPanelWidth(m_panelWidth);
}

void LauncherWindow::beginPanelResize(bool leftEdge, int globalX)
{
    m_resizeLeftEdge = leftEdge;
    m_resizeAnchorX = globalX;
    m_resizeStartWidth = m_panelWidth;
    m_resizing = true;
}

void LauncherWindow::updatePanelResize(bool leftEdge, int globalX)
{
    if (!m_resizing)
        return;
    const int delta = globalX - m_resizeAnchorX;
    // 左边往外拖 → 变宽；右边往外拖 → 变宽。
    const int width = leftEdge ? m_resizeStartWidth - delta : m_resizeStartWidth + delta;
    applyPanelWidth(width, leftEdge);
}

void LauncherWindow::finishPanelResize()
{
    if (!m_resizing)
        return;
    m_resizing = false;
    // 宽度没变就不写盘：用户可能只是点了一下把手
    if (m_settings && m_panelWidth != m_resizeStartWidth)
        m_settings->setPanelWidth(m_panelWidth);
}

void LauncherWindow::layoutResizeGrips()
{
    if (!m_card || !m_leftGrip || !m_rightGrip)
        return;
    const int cardWidth = m_card->width();
    const int cardHeight = m_card->height();
    m_leftGrip->setGeometry(0, 0, kGripHitWidth, cardHeight);
    m_rightGrip->setGeometry(qMax(0, cardWidth - kGripHitWidth), 0, kGripHitWidth, cardHeight);
    // 把手要压在输入框/列表上面，否则点不到。
    m_leftGrip->raise();
    m_rightGrip->raise();
}

QString LauncherWindow::columnKey(const ResultColumn &column) const
{
    return column.sortKey.isEmpty() ? column.label : column.sortKey;
}

void LauncherWindow::applyColumnWidths(QVector<ResultColumn> &columns) const
{
    if (!m_settings || m_pluginId.isEmpty())
        return;
    for (ResultColumn &column : columns) {
        // 伸缩列的宽度由剩余空间决定，不能被固定值覆盖，
        // 否则面板再拉宽它也不会变长。
        if (column.stretch)
            continue;
        const int width = m_settings->pluginColumnWidth(m_pluginId, columnKey(column));
        if (width >= ResultLayout::kMinColumnWidth)
            column.width = width;
    }
}

void LauncherWindow::saveColumnWidths(const QVector<ResultColumn> &columns) const
{
    if (!m_settings || m_pluginId.isEmpty())
        return;
    for (const ResultColumn &column : columns) {
        if (column.stretch)
            continue;
        if (column.width >= ResultLayout::kMinColumnWidth)
            m_settings->setPluginColumnWidth(m_pluginId, columnKey(column), column.width);
    }
}

void LauncherWindow::columnsResized(const QVector<ResultColumn> &columns, bool committed)
{
    if (!committed) {
        // 拖动过程中只换绘制用的几何；几千条结果时 beginResetModel 会明显卡顿。
        m_model->setColumnGeometry(columns);
        m_list->viewport()->update();
        return;
    }
    m_model->setColumns(columns);
    saveColumnWidths(columns);
}

void LauncherWindow::enterPluginMode(const QString &pluginId, const QString &displayName,
                                     const QString &placeholder)
{
    m_mode = LauncherMode::Plugin;
    m_pluginId = pluginId;
    m_pluginName = displayName;
    m_statusBeforePlugin = m_status->text();
    m_edit->setPlaceholderText(placeholder.isEmpty()
                                   ? tr("输入内容，交给 %1").arg(displayName)
                                   : placeholder);
    m_hints->setText(tr("单击/Enter 执行 · Esc 隐藏"));
}

void LauncherWindow::beginPluginSession(const QString &pluginId, const QString &displayName,
                                        const QString &placeholder)
{
    if (m_mode == LauncherMode::Plugin && m_pluginId != pluginId)
        endPluginSession();
    enterPluginMode(pluginId, displayName, placeholder);
    popup();
}

void LauncherWindow::endPluginSession()
{
    if (m_mode != LauncherMode::Plugin)
        return;

    const QString pluginId = m_pluginId;
    m_mode = LauncherMode::Programs;
    m_pluginId.clear();
    m_pluginName.clear();
    m_pendingSequence = 0;
    m_appliedSequence = 0;
    clearColumnView();
    m_edit->setPlaceholderText(tr("输入程序名，例如 chrome、excel、git"));
    m_hints->setText(tr("↑↓ 选择 · 单击/Enter 运行 · Ctrl+Enter 定位 · Shift+Enter 管理员 · Esc 隐藏"));
    if (m_pluginHost && !pluginId.isEmpty())
        m_pluginHost->cancel(pluginId);
    m_status->setText(m_statusBeforePlugin);
    emit pluginSessionClosed();
}

void LauncherWindow::dismiss()
{
    // 固定模式：启动程序 / 定位 / 执行插件动作后不收起面板，用户可以继续挑下一条。
    if (m_pinned)
        return;
    hideNow();
}

void LauncherWindow::hideNow()
{
    if (!isVisible())
        return;
    hide();
    if (m_mode == LauncherMode::Plugin)
        endPluginSession();
    clearColumnView();
    m_model->clearResults();
    {
        QSignalBlocker blocker(m_edit);
        m_edit->clear();
    }
    // 隐藏前把面板收回输入框高度：否则下次唤起会带着上一次展开的尺寸出现
    updateGeometryForResults(0);
}

void LauncherWindow::refreshResults()
{
    if (isVisible())
        performSearch();
}

void LauncherWindow::setMaxResults(int maxResults)
{
    m_maxResults = qBound(5, maxResults, 30);
    if (isVisible())
        performSearch();
}

void LauncherWindow::setHideOnFocusLost(bool on)
{
    m_hideOnFocusLost = on;
}

void LauncherWindow::setPinned(bool on)
{
    if (m_pinned == on)
        return;
    m_pinned = on;
    if (m_pinButton) {
        QSignalBlocker blocker(m_pinButton);
        m_pinButton->setChecked(on);
        m_pinButton->setText(on ? tr("已固定") : tr("固定"));
        m_pinButton->setFixedWidth(on ? 62 : 54);
        m_pinButton->setToolTip(on
            ? tr("结果面板已固定：选择后不隐藏，再点一次取消；Esc 仍可关闭")
            : tr("固定结果面板：选择结果后不隐藏；Esc 仍可关闭"));
    }
}

void LauncherWindow::setStatusText(const QString &text)
{
    m_status->setText(text);
    m_status->setToolTip(text);
}

void LauncherWindow::retranslateUi()
{
    if (m_pinButton) {
        m_pinButton->setText(m_pinned ? tr("已固定") : tr("固定"));
        m_pinButton->setToolTip(m_pinned
            ? tr("结果面板已固定：选择后不隐藏，再点一次取消；Esc 仍可关闭")
            : tr("固定结果面板：选择结果后不隐藏；Esc 仍可关闭"));
    }
    if (m_mode == LauncherMode::Plugin) {
        // 插件模式的占位文字由宿主给出（含插件名），切换语言时不动它
        m_hints->setText(tr("单击/Enter 执行 · Esc 隐藏"));
        return;
    }
    m_edit->setPlaceholderText(tr("输入程序名，例如 chrome、excel、git"));
    m_hints->setText(tr("↑↓ 选择 · 单击/Enter 运行 · Ctrl+Enter 定位 · Shift+Enter 管理员 · Esc 隐藏"));
}

void LauncherWindow::setQueryForPreview(const QString &query)
{
    {
        QSignalBlocker blocker(m_edit);
        m_edit->setText(query);
    }
    performSearch();
}

void LauncherWindow::scheduleSearch()
{
    // 文件搜索走本地索引，保持灵敏；需要联网的插件给输入一点节奏，
    // 否则快速输入会为每个字符各开一个网络线程。
    const bool localPlugin =
        m_mode == LauncherMode::Plugin && m_pluginId == QStringLiteral("com.listery.filesearch");
    m_debounce->start(localPlugin ? 35 : (m_mode == LauncherMode::Plugin ? 140 : 35));
}

void LauncherWindow::performSearch()
{
    const QString query = m_edit->text().trimmed();

    // 没有输入时不展示任何候选：面板只保留输入框
    if (query.isEmpty()) {
        m_pendingSequence = 0;
        m_appliedSequence = 0;
        clearColumnView();
        m_model->clearResults();
        m_list->setCurrentIndex(QModelIndex());
        if (m_mode == LauncherMode::Plugin)
            m_status->setText(m_pluginName.isEmpty() ? QString() : m_pluginName);
        updateGeometryForResults(0);
        return;
    }

    if (m_mode == LauncherMode::Plugin) {
        if (!m_pluginHost)
            return;
        m_status->setText(tr("%1 · 处理中…").arg(m_pluginName));
        const quint64 sequence = m_pluginHost->beginQuery(m_pluginId, query, kPluginResultLimit);
        if (sequence == 0) {
            m_status->setText(tr("插件不可用"));
            return;
        }
        m_pendingSequence = sequence;
        return;
    }

    if (!m_service)
        return;
    m_pendingSequence = m_service->search(query, m_maxResults);
}

void LauncherWindow::applyPluginResults(quint64 sequence, QString pluginId, QString query,
                                        QVector<PluginRow> rows, QString errorMessage,
                                        QString columnSpec)
{
    if (m_mode != LauncherMode::Plugin || pluginId != m_pluginId)
        return;
    // 输入已经变了：只认最新一次请求的结果
    if (sequence != m_pendingSequence || query != m_edit->text().trimmed())
        return;

    // 列定义只在本次查询有效：命令类结果 / 旧插件没有列定义时回到经典两行样式。
    // 插件每次查询都会重发默认列宽，这里把用户拖动过的列宽盖回去。
    QVector<ResultColumn> columns = parseColumnSpec(columnSpec);
    applyColumnWidths(columns);
    m_model->setColumns(columns);
    m_columnHeader->setColumns(columns);

    // 插件回报当前生效的排序（spec 第 5 段）：启动后恢复箭头，命令 !sort 改过方向时同步过来；
    // 没有活动排序列（如 !sort off）时清掉旧箭头，不能让上一次的方向残留。
    QString activeSortKey;
    bool activeAscending = true;
    for (const ResultColumn &column : columns) {
        if (column.sortOrder != 0) {
            activeSortKey = column.sortKey;
            activeAscending = column.sortOrder == 1;
        }
    }
    m_sortKey = activeSortKey;
    m_sortAscending = activeAscending;
    m_columnHeader->setSortIndicator(activeSortKey, activeAscending);

    QVector<SearchResult> results;
    results.reserve(rows.size());
    for (const PluginRow &row : rows) {
        SearchResult result;
        result.pluginTitle = row.title;
        result.pluginSubtitle = row.subtitle;
        result.pluginBadge = row.badge;
        result.pluginAction = row.action;
        result.pluginCells = row.cells;
        result.score = 1.0;
        results.append(result);
    }

    const int previousRow = m_list->currentIndex().row();
    m_model->setResults(results);
    if (!results.isEmpty()) {
        const int target = qBound(0, previousRow < 0 ? 0 : previousRow, results.size() - 1);
        m_list->setCurrentIndex(m_model->index(target));
        m_list->scrollTo(m_model->index(target), QAbstractItemView::EnsureVisible);
    } else {
        m_list->setCurrentIndex(QModelIndex());
    }

    if (!errorMessage.isEmpty())
        m_status->setText(errorMessage);
    else if (results.isEmpty())
        m_status->setText(tr("没有结果"));
    else
        m_status->setText(tr("%1 · %2 条").arg(m_pluginName).arg(results.size()));

    updateGeometryForResults(results.size());
    m_appliedSequence = sequence;
    emit searchApplied();
}

void LauncherWindow::applyResults(quint64 sequence, const QString &query,
                                  const QVector<SearchResult> &results, qint64 elapsedMs)
{
    Q_UNUSED(elapsedMs)
    // 程序检索与插件检索的序号各自从 1 开始：切到插件模式后，仍在路上的程序结果
    // 可能恰好“序号相同 + 查询相同”，不能让它覆盖插件面板
    if (m_mode != LauncherMode::Programs)
        return;
    // 输入已经变了：只认最新一次请求的结果，过期结果直接丢弃
    if (sequence != m_pendingSequence || query != m_edit->text().trimmed())
        return;

    clearColumnView();
    const int previousRow = m_list->currentIndex().row();
    m_model->setResults(results);

    if (!results.isEmpty()) {
        const int target = qBound(0, previousRow < 0 ? 0 : previousRow, results.size() - 1);
        m_list->setCurrentIndex(m_model->index(target));
        m_list->scrollTo(m_model->index(target), QAbstractItemView::EnsureVisible);
    } else {
        m_list->setCurrentIndex(QModelIndex());
    }

    updateGeometryForResults(results.size());
    m_appliedSequence = sequence;
    emit searchApplied();
}

bool LauncherWindow::waitForSearch(int timeoutMs)
{
    if (m_pendingSequence == 0 || m_appliedSequence == m_pendingSequence)
        return true;

    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    connect(this, &LauncherWindow::searchApplied, &loop, &QEventLoop::quit);
    timer.start(timeoutMs);
    loop.exec();

    return m_appliedSequence == m_pendingSequence;
}

QMenu *LauncherWindow::createResultMenu(const SearchResult &result,
                                        QAction **runAction,
                                        QAction **adminAction,
                                        QAction **revealAction,
                                        QAction **copyAction) const
{
    Q_UNUSED(result)
    QMenu *menu = new QMenu(const_cast<LauncherWindow *>(this));
    QAction *run = menu->addAction(tr("执行"));
    QAction *admin = menu->addAction(tr("管理员权限执行"));
    QAction *reveal = menu->addAction(tr("打开路径"));
    QAction *copy = menu->addAction(tr("复制路径到剪贴板"));
    if (runAction)
        *runAction = run;
    if (adminAction)
        *adminAction = admin;
    if (revealAction)
        *revealAction = reveal;
    if (copyAction)
        *copyAction = copy;
    return menu;
}

void LauncherWindow::showContextMenu(const QPoint &position)
{
    const QModelIndex index = m_list->indexAt(position);
    if (!index.isValid() || index.row() < 0 || index.row() >= m_model->count())
        return;

    m_list->setCurrentIndex(index);
    // exec() 会跑嵌套事件循环，期间扫描结束刷新或窗口失焦隐藏都可能清空模型，必须持有副本
    const SearchResult result = m_model->resultAt(index.row());

    if (result.isPluginResult()) {
        const QString path = pluginActionPath(result.pluginAction);
        QMenu *menu = new QMenu(this);
        QAction *run = nullptr;
        QAction *reveal = nullptr;
        QAction *copyFile = nullptr;
        QAction *copyPath = nullptr;
        if (!result.pluginAction.isEmpty())
            run = menu->addAction(tr("打开"));
        if (!path.isEmpty()) {
            menu->addSeparator();
            reveal = menu->addAction(tr("打开所在目录"));
            copyFile = menu->addAction(tr("复制"));
            copyPath = menu->addAction(tr("复制路径到剪贴板"));
        }
        if (menu->actions().isEmpty()) {
            delete menu;
            return;
        }

        m_contextMenuOpen = true;
        QAction *chosen = menu->exec(m_list->viewport()->mapToGlobal(position));
        m_contextMenuOpen = false;
        delete menu;

        if (chosen == nullptr)
            return;
        if (chosen == run)
            emit pluginActionRequested(result.pluginAction);
        else if (chosen == reveal)
            emit pluginActionRequested(QStringLiteral("open:") + path);
        else if (chosen == copyFile)
            emit pluginActionRequested(QStringLiteral("copyfile:") + path);
        else if (chosen == copyPath)
            emit pluginActionRequested(QStringLiteral("copy:") + path);
        dismiss();
        return;
    }

    if (result.record.path.isEmpty())
        return;

    QAction *runAction = nullptr;
    QAction *adminAction = nullptr;
    QAction *revealAction = nullptr;
    QAction *copyAction = nullptr;
    QMenu *menu = createResultMenu(result, &runAction, &adminAction, &revealAction, &copyAction);
    m_contextMenuOpen = true;
    QAction *chosen = menu->exec(m_list->viewport()->mapToGlobal(position));
    m_contextMenuOpen = false;
    delete menu;

    if (chosen == runAction) {
        emit launchRequested(result.record, false);
    } else if (chosen == adminAction) {
        emit launchRequested(result.record, true);
    } else if (chosen == revealAction) {
        emit revealRequested(result.record);
    } else if (chosen == copyAction) {
        QGuiApplication::clipboard()->setText(result.record.path);
        dismiss();
    }
}

void LauncherWindow::moveSelection(int delta)
{
    const int count = m_model->count();
    if (count <= 0)
        return;

    int row = m_list->currentIndex().row();
    if (row < 0)
        row = delta > 0 ? -1 : count;
    const int target = qBound(0, row + delta, count - 1);
    const QModelIndex index = m_model->index(target);
    m_list->setCurrentIndex(index);
    m_list->scrollTo(index, QAbstractItemView::EnsureVisible);
}

void LauncherWindow::activateCurrent(bool reveal, bool asAdmin)
{
    int row = m_list->currentIndex().row();
    if (row < 0)
        row = 0;
    if (row < 0 || row >= m_model->count())
        return;

    const SearchResult &result = m_model->resultAt(row);

    if (result.isPluginResult()) {
        if (!result.pluginAction.isEmpty())
            emit pluginActionRequested(result.pluginAction);
        dismiss();
        return;
    }

    if (result.record.path.isEmpty())
        return;

    if (reveal)
        emit revealRequested(result.record);
    else
        emit launchRequested(result.record, asAdmin);
}

void LauncherWindow::requestColumnSort(int column)
{
    if (m_mode != LauncherMode::Plugin || !m_pluginHost || column < 0)
        return;
    const QVector<ResultColumn> columns = m_model->columns();
    if (column >= columns.size())
        return;
    const ResultColumn &target = columns.at(column);
    if (target.sortKey.isEmpty())
        return;

    // 同一列再点一次翻转方向；换列时从升序开始（Everything 的习惯）。
    const bool ascending = (m_sortKey == target.sortKey) ? !m_sortAscending : true;
    if (!m_pluginHost->setSort(m_pluginId, target.sortKey, ascending))
        return;

    m_sortKey = target.sortKey;
    m_sortAscending = ascending;
    m_columnHeader->setSortIndicator(m_sortKey, m_sortAscending);
    // 只在当前 10 几行里重排没有意义：让插件按新顺序重新跑一次完整查询。
    performSearch();
}

void LauncherWindow::clearColumnView()
{
    m_sortKey.clear();
    m_sortAscending = true;
    m_model->setColumns(QVector<ResultColumn>());
    if (m_columnHeader) {
        m_columnHeader->setColumns(QVector<ResultColumn>());
        m_columnHeader->setSortIndicator(QString(), true);
        m_columnHeader->hide();
    }
}

void LauncherWindow::updateGeometryForResults(int rowCount)
{
    const bool noRows = rowCount <= 0;
    // 列视图用紧凑行高，一屏能多放近一倍结果；表头是独立小部件，单独计入高度。
    const bool columns = m_model->hasColumns();
    const int rowHeight = columns ? ResultLayout::kColumnRowHeight : kRowHeight;
    const int headerHeight = columns ? ResultLayout::kColumnHeaderHeight : 0;

    // 状态栏常驻：空输入和有输入无候选时面板高度一致，输入区不会随输入状态忽高忽低。
    // 只有出现候选时才向下展开列表。
    m_list->setVisible(!noRows);
    m_separator->setVisible(!noRows);
    m_columnHeader->setVisible(!noRows && columns);
    m_footer->setVisible(true);

    int contentHeight = kEditHeight + kCardBorder + kFooterHeight;
    if (noRows) {
        m_list->setFixedHeight(0);
    } else {
        const int rowLimit = m_mode == LauncherMode::Plugin
            ? pluginRowsFittingScreen(geometry(), m_maxResults, rowHeight, headerHeight)
            : m_maxResults;
        const int visibleRows = qMin(rowCount, rowLimit);
        m_list->setFixedHeight(visibleRows * rowHeight);
        contentHeight += 1 + headerHeight + m_list->height();
    }

    // 先清掉最小高度再 resize：布局一旦把 minimumHeight 抬起来，resize() 会被钳住
    setMinimumHeight(0);
    resize(m_panelWidth, contentHeight + kShadowMarginTop + kShadowMarginBottom);
}

bool LauncherWindow::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_card && event->type() == QEvent::Resize) {
        // 卡片尺寸随面板宽度变化，把手要跟着挪到新的左右边缘。
        layoutResizeGrips();
    }

    if (watched == m_edit && event->type() == QEvent::KeyPress) {
        QKeyEvent *keyEvent = static_cast<QKeyEvent *>(event);
        switch (keyEvent->key()) {
        case Qt::Key_Escape:
            hideNow();
            return true;
        case Qt::Key_Down:
            moveSelection(1);
            return true;
        case Qt::Key_Up:
            moveSelection(-1);
            return true;
        case Qt::Key_PageDown:
            moveSelection(6);
            return true;
        case Qt::Key_PageUp:
            moveSelection(-6);
            return true;
        case Qt::Key_Return:
        case Qt::Key_Enter:
            activateCurrent(keyEvent->modifiers().testFlag(Qt::ControlModifier),
                            keyEvent->modifiers().testFlag(Qt::ShiftModifier));
            return true;
        default:
            break;
        }
    }

    if (event->type() == QEvent::WindowDeactivate && m_hideOnFocusLost) {
        if (m_contextMenuOpen)
            return QWidget::eventFilter(watched, event);
        QWidget *widget = qobject_cast<QWidget *>(watched);
        if (widget == this) {
            QTimer::singleShot(90, this, [this]() {
                if (!isVisible() || isActiveWindow())
                    return;
                if (rect().contains(mapFromGlobal(QCursor::pos())))
                    return;
                dismiss();
            });
        }
    }

    return QWidget::eventFilter(watched, event);
}

void LauncherWindow::keyPressEvent(QKeyEvent *event)
{
    if (event->key() == Qt::Key_Escape) {
        hideNow();
        return;
    }
    QWidget::keyPressEvent(event);
}
