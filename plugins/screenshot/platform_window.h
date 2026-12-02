/*
 * 平台辅助：取得“屏幕某点下的顶层窗口矩形”
 * ------------------------------------------------------------------
 * Qt 没有跨平台的 API 能做这件事，所以这里按平台分别实现，接口只暴露
 * Qt 类型，不把平台头文件泄漏给其它源文件。
 *
 * 返回的矩形使用全局【逻辑】坐标（Qt device-independent pixels），
 * 与 QScreen::geometry() / QWidget 的坐标系一致。
 * 空 QRect 表示当前平台不支持、没有合适窗口或用户正在 Wayland 等受限会话。
 */

#ifndef LISTERY_PLATFORM_WINDOW_H
#define LISTERY_PLATFORM_WINDOW_H

#include <QPoint>
#include <QRect>

/** globalPos（全局逻辑坐标）下顶层窗口的矩形；不可用 / 不支持时返回空矩形。 */
QRect listeryWindowRectAtPoint(const QPoint &globalPos);

/** 当前平台是否可能提供窗口矩形；仅用于界面提示，不调用也不会出错。 */
bool listeryWindowPickerAvailable();

#endif // LISTERY_PLATFORM_WINDOW_H
