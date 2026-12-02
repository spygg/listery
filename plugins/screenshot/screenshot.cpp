/*
 * Listery 截图插件 / Screenshot plugin（跨平台：Windows / Linux / macOS）
 *
 *  - Alt+C 直接拉起，不经过搜索面板；
 *  - 全屏遮罩选择桌面 / 窗口 / 区域；
 *  - 编辑器支持矩形、椭圆、箭头、画笔、文字标注与撤销；
 *  - 一键复制到剪贴板，或保存为 PNG / JPEG / BMP；
 *  - UI 与绘图全部使用 Qt Widgets / Qt Gui，宿主本身已链接 Qt。
 *  - 插件 ABI 保持 LISTERY_PLUGIN_API_VERSION = 3 不变。
 */

#include "capture.h"
#include "selection_overlay.h"
#include "annotation_editor.h"

#include "listery_plugin_api.h"

#include <QCoreApplication>
#include <QDialog>
#include <QImage>

namespace {

const ListeryHostV1 *g_host = nullptr;
bool g_active = false;

void logMessage(int level, const char *message)
{
    if (g_host != nullptr && g_host->log != nullptr)
        g_host->log(g_host->context, level, message);
}

// ---------------------------------------------------------------------------
// 插件 ABI
// ---------------------------------------------------------------------------

int pluginInit(const ListeryHostV1 *host)
{
    if (host == nullptr || host->apiVersion < LISTERY_PLUGIN_API_VERSION)
        return 1;
    g_host = host;
    return 0;
}

void pluginShutdown()
{
    g_host = nullptr;
}

int pluginBeginQuery(unsigned long long requestId, const char *, int)
{
    if (g_host == nullptr)
        return 1;
    g_host->addResult(g_host->context, requestId,
                      "开始截图",
                      "桌面 / 窗口 / 区域截图；截图后可标注、复制或保存",
                      "截",
                      "plugin:com.listery.screenshot");
    g_host->finish(g_host->context, requestId, nullptr);
    return 0;
}

void pluginCancelQuery(unsigned long long)
{
}

int pluginActivate()
{
    if (g_host == nullptr)
        return 1;
    if (g_active)
        return 0; // 已经有一个截图界面在运行

    // activate() 由宿主在 GUI 线程调用；没有 QApplication 时不能建 QWidget。
    if (QCoreApplication::instance() == nullptr) {
        logMessage(LISTERY_LOG_WARNING, "截图插件需要 Qt GUI 应用程序实例");
        return 1;
    }

    g_active = true;
    int result = 0;
    do {
        const DesktopCapture capture = captureVirtualDesktop();
        if (!capture.valid()) {
            logMessage(LISTERY_LOG_WARNING,
                       "无法截取屏幕：检查屏幕捕获权限或当前显示会话");
            result = 1;
            break;
        }

        SelectionOverlay overlay(capture);
        if (overlay.exec() != QDialog::Accepted)
            break; // 用户取消

        const QImage selected = overlay.selectedImage();
        if (selected.isNull()) {
            result = 1;
            break;
        }

        AnnotationEditor editor(selected);
        editor.exec();
    } while (false);
    g_active = false;
    return result;
}

const ListeryPluginV1 kPlugin = {
    LISTERY_PLUGIN_API_VERSION,
    "com.listery.screenshot",
    "截图",
    "1.0.0",
    "桌面 / 窗口 / 区域截图；截图后可标注、复制到剪贴板或保存为图片",
    "Alt+C",
    pluginInit,
    pluginShutdown,
    pluginBeginQuery,
    pluginCancelQuery,
    nullptr, // configure
    nullptr, // setResultSort
    pluginActivate
};

} // namespace

extern "C" LISTERY_PLUGIN_EXPORT const ListeryPluginV1 *LISTERY_PLUGIN_CALL
listery_plugin_v1(void)
{
    return &kPlugin;
}
