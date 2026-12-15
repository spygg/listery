#include "Ui/PanelResizeGrip.h"

#include <QMouseEvent>
#include <QPainter>

namespace {
/** 把手本身画出来的那根竖条（命中区比这根条宽，便于点中）。 */
const int kHandleWidth = 3;
const int kHandleHeight = 26;
} // namespace

PanelResizeGrip::PanelResizeGrip(bool leftSide, QWidget *parent)
    : QWidget(parent)
    , m_leftSide(leftSide)
{
    // 左右把手用不同的对象名，自检可以分别找到它们
    setObjectName(leftSide ? QStringLiteral("panelResizeGripLeft")
                           : QStringLiteral("panelResizeGripRight"));
    setAttribute(Qt::WA_Hover, true);
    setFocusPolicy(Qt::NoFocus);
    setCursor(Qt::SizeHorCursor);
    setToolTip(tr("按住左右拖动可调整面板宽度，双击恢复默认"));
}

void PanelResizeGrip::mousePressEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton) {
        m_dragging = true;
        // 拖出把手范围后仍要继续收事件
        if (isVisible())
            grabMouse();
        update();
        emit dragStarted(event->globalPos().x());
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

void PanelResizeGrip::mouseMoveEvent(QMouseEvent *event)
{
    if (m_dragging) {
        emit dragMoved(event->globalPos().x());
        event->accept();
        return;
    }
    QWidget::mouseMoveEvent(event);
}

void PanelResizeGrip::mouseReleaseEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton && m_dragging) {
        m_dragging = false;
        if (isVisible())
            releaseMouse();
        update();
        emit dragEnded();
        event->accept();
        return;
    }
    QWidget::mouseReleaseEvent(event);
}

void PanelResizeGrip::mouseDoubleClickEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton) {
        // 双击恢复默认宽度：用户拖过头时不用去改配置文件
        emit doubleClicked();
        event->accept();
        return;
    }
    QWidget::mouseDoubleClickEvent(event);
}

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
void PanelResizeGrip::enterEvent(QEnterEvent *event)
#else
void PanelResizeGrip::enterEvent(QEvent *event)
#endif
{
    m_hovered = true;
    update();
    QWidget::enterEvent(event);
}

void PanelResizeGrip::leaveEvent(QEvent *event)
{
    m_hovered = false;
    update();
    QWidget::leaveEvent(event);
}

void PanelResizeGrip::paintEvent(QPaintEvent *event)
{
    Q_UNUSED(event)
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    const QColor color = (m_hovered || m_dragging) ? QColor(0x1A, 0x6C, 0xF0)
                                                   : QColor(0xD6, 0xDB, 0xE3);
    painter.setPen(Qt::NoPen);
    painter.setBrush(color);
    const int x = m_leftSide ? 1 : width() - kHandleWidth - 1;
    const int y = (height() - kHandleHeight) / 2;
    painter.drawRoundedRect(QRect(x, y, kHandleWidth, kHandleHeight), 1, 1);
}
