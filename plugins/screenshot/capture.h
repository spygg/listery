/*
 * 虚拟桌面抓屏 / Virtual desktop capture（Qt 跨平台实现）
 *
 * 把所有 QScreen 的 grabWindow(0) 结果拼成一张覆盖“虚拟桌面”的图片。
 * 坐标统一使用 Qt 的逻辑像素（device-independent pixels），
 * 这样遮罩层、编辑器和平台辅助返回的窗口矩形都在同一坐标系里。
 */

#ifndef LISTERY_SCREENSHOT_CAPTURE_H
#define LISTERY_SCREENSHOT_CAPTURE_H

#include <QImage>
#include <QRect>

struct DesktopCapture
{
    QImage image;    // 整张虚拟桌面，逻辑像素，ARGB32_Premultiplied
    QRect geometry;  // 虚拟桌面在全局逻辑坐标中的位置

    bool valid() const
    {
        return !image.isNull() && !geometry.isEmpty();
    }
};

DesktopCapture captureVirtualDesktop();

#endif // LISTERY_SCREENSHOT_CAPTURE_H
