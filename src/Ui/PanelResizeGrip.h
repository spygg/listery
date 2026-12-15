#pragma once

#include <QWidget>
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
class QEnterEvent; // Qt6 起 enterEvent 的参数从 QEvent* 换成了 QEnterEvent*
#endif

/**
 * 面板边缘的横向拖动把手。
 * 面板是无边框置顶窗口，没有系统边框可拖，这里在卡片左右边缘各放一个窄把手：
 * 按住左右拖动即可改变面板宽度（松手后写入设置，下次启动沿用）。
 */
class PanelResizeGrip : public QWidget
{
    Q_OBJECT

public:
    /** side=true 表示把手贴在卡片左边缘，否则贴在右边缘。 */
    explicit PanelResizeGrip(bool leftSide, QWidget *parent = nullptr);

signals:
    /** 按下把手：给出起点（鼠标的全局横坐标）。 */
    void dragStarted(int globalX);
    /** 拖动中：给出当前鼠标的全局横坐标。 */
    void dragMoved(int globalX);
    /** 松手：本次拖动结束。 */
    void dragEnded();
    /** 双击：把面板宽度恢复成默认值。 */
    void doubleClicked();

protected:
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    void enterEvent(QEnterEvent *event) override;
#else
    void enterEvent(QEvent *event) override;
#endif
    void leaveEvent(QEvent *event) override;
    void paintEvent(QPaintEvent *event) override;

private:
    bool m_leftSide = true;
    bool m_hovered = false;
    bool m_dragging = false;
};
