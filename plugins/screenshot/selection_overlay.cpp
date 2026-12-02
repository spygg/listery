#include "selection_overlay.h"

#include "platform_window.h"

#include <QApplication>
#include <QCursor>
#include <QEvent>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QShowEvent>
#include <QCloseEvent>
#include <QContextMenuEvent>
#include <QKeyEvent>

#include <QtMath> // qMin / qMax / qRound

namespace {

QPoint pointerPos(QMouseEvent *event)
{
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    return event->position().toPoint();
#else
    return event->pos();
#endif
}

} // namespace

SelectionOverlay::SelectionOverlay(const DesktopCapture &capture, QWidget *parent)
    : QDialog(parent),
      m_capture(capture),
      m_mode(ModeRegion),
      m_dragging(false),
      m_hasSelection(false),
      m_hasTarget(false),
      m_hoveredButton(0),
      m_cursor(Qt::CrossCursor)
{
    // 无边框、置顶的工具窗口；覆盖整个虚拟桌面（可能跨越负坐标的多屏）。
    setWindowFlags(Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint | Qt::Tool);
    setWindowTitle(QStringLiteral("Listery 截图"));
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
    setAttribute(Qt::WA_NoSystemBackground, false);
    setGeometry(m_capture.geometry);
    layoutUi();
}

SelectionOverlay::~SelectionOverlay()
{
}

QImage SelectionOverlay::selectedImage() const
{
    return m_result;
}

void SelectionOverlay::showEvent(QShowEvent *event)
{
    QDialog::showEvent(event);
    // QDialog 有时会调整自己的位置，这里强制回到虚拟桌面原点。
    setGeometry(m_capture.geometry);
}

void SelectionOverlay::layoutUi()
{
    m_buttons.clear();
    const int buttonWidth = 78;
    const int buttonHeight = 42;
    const int gap = 8;
    const int padding = 8;
    const int count = 4;
    const int totalWidth = count * buttonWidth + (count - 1) * gap;

    int x = (width() - totalWidth) / 2;
    const int y = 24;
    m_toolbarRect = QRect(x - padding, y - padding,
                          totalWidth + 2 * padding, buttonHeight + 2 * padding);

    const int ids[count] = { ButtonRegion, ButtonWindow, ButtonDesktop, ButtonCancel };
    const QString labels[count] = {
        QStringLiteral("区域"), QStringLiteral("窗口"),
        QStringLiteral("桌面"), QStringLiteral("取消")
    };
    for (int i = 0; i < count; ++i) {
        Button button;
        button.rect = QRect(x, y, buttonWidth, buttonHeight);
        button.id = ids[i];
        button.label = labels[i];
        m_buttons.append(button);
        x += buttonWidth + gap;
    }
}

int SelectionOverlay::buttonAt(const QPoint &pos) const
{
    for (int i = 0; i < m_buttons.size(); ++i) {
        if (m_buttons.at(i).rect.contains(pos))
            return m_buttons.at(i).id;
    }
    return 0;
}

void SelectionOverlay::updateCursor(int button)
{
    Qt::CursorShape shape = Qt::ArrowCursor;
    if (button != 0)
        shape = Qt::ArrowCursor;
    else if (m_mode == ModeWindow)
        shape = Qt::PointingHandCursor;
    else if (m_mode == ModeRegion)
        shape = Qt::CrossCursor;
    if (shape != m_cursor) {
        m_cursor = shape;
        setCursor(shape);
    }
}

void SelectionOverlay::updateWindowTarget()
{
    const QRect rect = listeryWindowRectAtPoint(QCursor::pos());
    const bool found = !rect.isEmpty();
    if (found != m_hasTarget || (found && rect != m_targetRect)) {
        m_hasTarget = found;
        if (found)
            m_targetRect = rect;
        update();
    }
}

void SelectionOverlay::finishWith(const QRect &globalRect)
{
    const QRect clipped = globalRect.intersected(m_capture.geometry);
    if (clipped.isEmpty()) {
        reject();
        return;
    }
    const QRect local = clipped.translated(-m_capture.geometry.topLeft());
    m_result = m_capture.image.copy(local);
    if (m_result.isNull()) {
        reject();
        return;
    }
    accept();
}

void SelectionOverlay::cancel()
{
    reject();
}

void SelectionOverlay::paintEvent(QPaintEvent *)
{
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);

    // 背景：整张虚拟桌面 + 半透明黑色遮罩。
    if (!m_capture.image.isNull())
        painter.drawImage(rect(), m_capture.image);
    painter.fillRect(rect(), QColor(0, 0, 0, 118));

    // 高亮区域：把原图中未变暗的部分再画一遍。
    QRect highlight;
    bool hasHighlight = false;
    if (m_mode == ModeRegion && m_hasSelection) {
        highlight = m_selection;
        hasHighlight = true;
    } else if (m_mode == ModeWindow && m_hasTarget) {
        highlight = m_targetRect.translated(-m_capture.geometry.topLeft());
        hasHighlight = true;
    }

    if (hasHighlight && !highlight.isEmpty()) {
        painter.save();
        painter.setClipRect(highlight);
        if (!m_capture.image.isNull())
            painter.drawImage(rect(), m_capture.image);
        painter.restore();

        painter.setPen(QPen(QColor(0, 174, 255), 2));
        painter.setBrush(Qt::NoBrush);
        painter.drawRect(highlight.adjusted(0, 0, -1, -1));

        const QString sizeText = QString::number(highlight.width())
                                 + QStringLiteral(" × ")
                                 + QString::number(highlight.height());
        QRect label(qMax(0, highlight.left()), highlight.top() - 32, 96, 26);
        if (label.top() < 0)
            label.moveTop(highlight.top() + 6);
        if (label.right() > width())
            label.moveRight(width());
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor(0, 0, 0, 220));
        painter.drawRoundedRect(label, 5, 5);
        painter.setPen(QColor(255, 255, 255));
        painter.setBrush(Qt::NoBrush);
        painter.drawText(label, Qt::AlignCenter, sizeText);
    }

    // 顶部工具栏。
    painter.setPen(QPen(QColor(255, 255, 255, 75), 1));
    painter.setBrush(QColor(30, 32, 38, 238));
    painter.drawRoundedRect(m_toolbarRect, 10, 10);
    for (int i = 0; i < m_buttons.size(); ++i) {
        const Button &button = m_buttons.at(i);
        const bool active = button.id == static_cast<int>(m_mode);
        const bool hover = button.id == m_hoveredButton;
        if (active || hover) {
            painter.setPen(Qt::NoPen);
            painter.setBrush(active ? QColor(42, 130, 218) : QColor(70, 72, 78));
            painter.drawRoundedRect(button.rect, 7, 7);
        }
        painter.setPen(QColor(245, 245, 245));
        painter.setBrush(Qt::NoBrush);
        painter.drawText(button.rect, Qt::AlignCenter, button.label);
    }

    // 底部提示。
    const int hintWidth = qMin(540, qMax(200, width() - 40));
    const QRect hint((width() - hintWidth) / 2, height() - 60, hintWidth, 32);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(0, 0, 0, 190));
    painter.drawRoundedRect(hint, 16, 16);
    painter.setPen(QColor(235, 255, 255));
    painter.setBrush(Qt::NoBrush);
    QString tip = QStringLiteral("拖动选择区域 · 1 桌面 · 2 窗口 · 3 区域 · Esc 取消");
    if (m_mode == ModeWindow) {
        // Wayland / 无 X11 支持时窗口模式无法取到窗口矩形，给出明确提示。
        tip = listeryWindowPickerAvailable()
                ? QStringLiteral("点击要截取的窗口 · 1 桌面 · 2 窗口 · 3 区域 · Esc 取消")
                : QStringLiteral("当前会话不支持窗口选取，请按 3 使用区域模式 · Esc 取消");
    }
    painter.drawText(hint, Qt::AlignCenter, tip);
}

void SelectionOverlay::mousePressEvent(QMouseEvent *event)
{
    const QPoint pos = pointerPos(event);
    if (event->button() == Qt::RightButton) {
        cancel();
        return;
    }
    if (event->button() != Qt::LeftButton)
        return;

    setFocus();
    const int button = buttonAt(pos);
    if (button == ButtonRegion || button == ButtonWindow) {
        m_mode = static_cast<Mode>(button);
        m_dragging = false;
        m_hasSelection = false;
        m_hasTarget = false;
        if (m_mode == ModeWindow)
            updateWindowTarget();
        update();
        return;
    }
    if (button == ButtonDesktop) {
        finishWith(m_capture.geometry);
        return;
    }
    if (button == ButtonCancel) {
        cancel();
        return;
    }

    if (m_mode == ModeRegion) {
        m_dragging = true;
        m_dragStart = pos;
        m_dragCurrent = pos;
        m_hasSelection = false;
        grabMouse();
        update();
    } else if (m_mode == ModeWindow) {
        updateWindowTarget();
        if (m_hasTarget)
            finishWith(m_targetRect);
    }
}

void SelectionOverlay::mouseMoveEvent(QMouseEvent *event)
{
    const QPoint pos = pointerPos(event);
    const int hovered = buttonAt(pos);
    if (hovered != m_hoveredButton) {
        m_hoveredButton = hovered;
        update();
    }
    updateCursor(hovered);

    if (m_dragging) {
        m_dragCurrent = pos;
        m_selection = QRect(m_dragStart, m_dragCurrent).normalized();
        m_hasSelection = true;
        update();
    } else if (m_mode == ModeWindow) {
        updateWindowTarget();
    }
}

void SelectionOverlay::mouseReleaseEvent(QMouseEvent *event)
{
    if (!m_dragging)
        return;
    m_dragging = false;
    releaseMouse();
    if (m_hasSelection && m_selection.width() >= 3 && m_selection.height() >= 3) {
        finishWith(m_selection.translated(m_capture.geometry.topLeft()));
        return;
    }
    m_hasSelection = false;
    update();
}

void SelectionOverlay::keyPressEvent(QKeyEvent *event)
{
    switch (event->key()) {
    case Qt::Key_Escape:
        cancel();
        break;
    case Qt::Key_1:
        finishWith(m_capture.geometry);
        break;
    case Qt::Key_2:
        m_mode = ModeWindow;
        m_dragging = false;
        m_hasSelection = false;
        m_hasTarget = false;
        updateWindowTarget();
        update();
        break;
    case Qt::Key_3:
        m_mode = ModeRegion;
        m_dragging = false;
        m_hasSelection = false;
        m_hasTarget = false;
        update();
        break;
    case Qt::Key_Return:
    case Qt::Key_Enter:
        if (m_mode == ModeRegion && m_hasSelection)
            finishWith(m_selection.translated(m_capture.geometry.topLeft()));
        else if (m_mode == ModeWindow && m_hasTarget)
            finishWith(m_targetRect);
        break;
    default:
        QDialog::keyPressEvent(event);
        break;
    }
}

void SelectionOverlay::contextMenuEvent(QContextMenuEvent *event)
{
    QDialog::contextMenuEvent(event);
    cancel();
}

void SelectionOverlay::closeEvent(QCloseEvent *event)
{
    QDialog::closeEvent(event);
    reject();
}
