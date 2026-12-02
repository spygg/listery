#include "capture.h"

#include <QGuiApplication>
#include <QList>
#include <QPainter>
#include <QPixmap>
#include <QScreen>

DesktopCapture captureVirtualDesktop()
{
    DesktopCapture result;
    const QList<QScreen *> screens = QGuiApplication::screens();
    if (screens.isEmpty())
        return result;

    // QScreen::geometry() 使用逻辑坐标，各屏幕可能存在负坐标（主屏在右侧时）。
    // united() 得到能包住所有屏幕的虚拟桌面矩形。
    QRect virtualRect;
    for (int i = 0; i < screens.size(); ++i) {
        if (screens.at(i) != nullptr)
            virtualRect = virtualRect.united(screens.at(i)->geometry());
    }
    if (virtualRect.isEmpty())
        return result;

    // 统一按逻辑像素构图：高 DPI 屏幕的 grabWindow 结果是设备像素，
    // 缩小到逻辑尺寸后整张图只有一套坐标系，框选 / 标注 / 窗口高亮才不会错位。
    QImage image(virtualRect.size(), QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::black);

    QPainter painter(&image);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    bool anyGrab = false;
    for (int i = 0; i < screens.size(); ++i) {
        QScreen *screen = screens.at(i);
        if (screen == nullptr)
            continue;
        const QRect target = screen->geometry().translated(-virtualRect.topLeft());
        if (target.isEmpty())
            continue;

        const QPixmap pixmap = screen->grabWindow(0);
        if (pixmap.isNull())
            continue;
        anyGrab = true;

        QImage screenImage = pixmap.toImage();
        if (screenImage.isNull())
            continue;
        if (screenImage.size() != target.size()) {
            screenImage = screenImage.scaled(target.size(), Qt::IgnoreAspectRatio,
                                             Qt::SmoothTransformation);
        }
        painter.drawImage(target, screenImage);
    }
    painter.end();

    // Wayland / 无截图权限时 Qt 的 grabWindow 会失败，宁可降级退出也不要给出黑图。
    if (!anyGrab)
        return result;

    result.image = image;
    result.geometry = virtualRect;
    return result;
}
