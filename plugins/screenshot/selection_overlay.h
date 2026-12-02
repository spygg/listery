/*
 * 全屏截图选择遮罩 / Fullscreen capture selection overlay
 *
 * 一张覆盖整个虚拟桌面的半透明 QWidget：背景是抓屏结果，
 * 顶部工具栏（区域 / 窗口 / 桌面 / 取消），区域拖拽高亮、窗口悬停高亮、
 * 底部快捷键提示。用 QDialog::exec() 跑自己的模态事件循环。
 */

#ifndef LISTERY_SELECTION_OVERLAY_H
#define LISTERY_SELECTION_OVERLAY_H

#include "capture.h"

#include <QDialog>
#include <QImage>
#include <QPoint>
#include <QRect>
#include <QString>
#include <QVector>

class QCloseEvent;
class QContextMenuEvent;
class QKeyEvent;
class QMouseEvent;
class QPaintEvent;
class QPainter;
class QShowEvent;

class SelectionOverlay : public QDialog
{
    Q_OBJECT

public:
    explicit SelectionOverlay(const DesktopCapture &capture, QWidget *parent = nullptr);
    ~SelectionOverlay() override;

    /** accept() 后才有意义：裁剪出来的区域图片（逻辑像素）。 */
    QImage selectedImage() const;

protected:
    void paintEvent(QPaintEvent *event) override;
    void showEvent(QShowEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;
    void closeEvent(QCloseEvent *event) override;

private:
    enum Mode { ModeRegion = 1, ModeWindow = 2, ModeDesktop = 3 };
    enum ButtonId { ButtonRegion = 1, ButtonWindow = 2, ButtonDesktop = 3, ButtonCancel = 4 };

    struct Button
    {
        QRect rect;
        int id;
        QString label;
    };

    void layoutUi();
    int buttonAt(const QPoint &pos) const;
    void updateWindowTarget();
    void finishWith(const QRect &globalRect);
    void cancel();
    void updateCursor(int button);

    DesktopCapture m_capture;
    Mode m_mode;
    bool m_dragging;
    QPoint m_dragStart;
    QPoint m_dragCurrent;
    bool m_hasSelection;
    QRect m_selection;       // 控件 / 图片坐标
    bool m_hasTarget;
    QRect m_targetRect;      // 全局坐标
    QVector<Button> m_buttons;
    int m_hoveredButton;
    QRect m_toolbarRect;
    QImage m_result;
    Qt::CursorShape m_cursor;
};

#endif // LISTERY_SELECTION_OVERLAY_H
