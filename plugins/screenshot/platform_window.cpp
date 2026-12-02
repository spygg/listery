#include "platform_window.h"

#include <QtGlobal>

#include <QGuiApplication>
#include <QLibrary>
#include <QList>
#include <QScreen>
#include <QString>

#include <QtMath> // qRound

#if defined(Q_OS_WIN)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#elif defined(Q_OS_MACOS) || defined(Q_OS_MAC)
#  include <CoreFoundation/CoreFoundation.h>
#  include <CoreGraphics/CoreGraphics.h>
#  include <unistd.h> // getpid
#elif defined(LISTERY_HAVE_X11)
#  include <X11/Xatom.h>
#  include <X11/Xlib.h>
#  include <unistd.h> // getpid
#endif

namespace {

// ---------------------------------------------------------------------------
// 公共小工具：Qt 逻辑坐标 <-> 平台原生坐标
// ---------------------------------------------------------------------------

QScreen *screenForPoint(const QPoint &point)
{
    const QList<QScreen *> screens = QGuiApplication::screens();
    for (int i = 0; i < screens.size(); ++i) {
        QScreen *screen = screens.at(i);
        if (screen != nullptr && screen->geometry().contains(point))
            return screen;
    }
    return QGuiApplication::primaryScreen();
}

qreal devicePixelRatioAt(const QPoint &point)
{
    QScreen *screen = screenForPoint(point);
    return screen != nullptr ? screen->devicePixelRatio() : 1.0;
}

#if defined(Q_OS_WIN)
/**
 * Qt 逻辑坐标 -> Win32 物理坐标的比例。
 * Qt6 的 devicePixelRatio() 就是系统缩放比；Qt5 在系统 DPI 缩放下通常返回 1，
 * 此时要从 GetDeviceCaps(LOGPIXELSX) 取系统 DPI，否则 150% 缩放下窗口命中会偏移。
 */
qreal nativeScaleAt(const QPoint &point)
{
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    return devicePixelRatioAt(point);
#else
    const qreal dpr = devicePixelRatioAt(point);
    if (dpr > 1.0)
        return dpr;
    HDC dc = GetDC(nullptr);
    if (dc != nullptr) {
        const int dpi = GetDeviceCaps(dc, LOGPIXELSX);
        ReleaseDC(nullptr, dc);
        if (dpi > 0)
            return static_cast<qreal>(dpi) / 96.0;
    }
    return 1.0;
#endif
}
#endif

#if defined(Q_OS_WIN)

// ---------------------------------------------------------------------------
// Windows：WindowFromPoint + GetWindowRect；扩展到 DWM 扩展边框 / 客户区
// ---------------------------------------------------------------------------

typedef HRESULT(WINAPI *DwmGetWindowAttributeFn)(HWND, DWORD, PVOID, DWORD);

DwmGetWindowAttributeFn dwmGetWindowAttributeFn()
{
    // QLibrary 必须是静态的：函数指针在库卸载后会失效。
    static QLibrary library(QStringLiteral("dwmapi"));
    static DwmGetWindowAttributeFn fn = nullptr;
    static bool resolved = false;
    if (!resolved) {
        resolved = true;
        if (library.load())
            fn = reinterpret_cast<DwmGetWindowAttributeFn>(
                     library.resolve("DwmGetWindowAttribute"));
    }
    return fn;
}

POINT toNativePoint(const QPoint &point)
{
    const qreal ratio = nativeScaleAt(point);
    POINT native;
    native.x = qRound(point.x() * ratio);
    native.y = qRound(point.y() * ratio);
    return native;
}

QRect fromNativeRect(const RECT &rect, const QPoint &logicalAnchor)
{
    const qreal ratio = nativeScaleAt(logicalAnchor);
    if (ratio <= 0.0)
        return QRect();
    return QRect(qRound(rect.left / ratio), qRound(rect.top / ratio),
                 qRound((rect.right - rect.left) / ratio),
                 qRound((rect.bottom - rect.top) / ratio));
}

bool isCloaked(HWND hwnd)
{
    DwmGetWindowAttributeFn fn = dwmGetWindowAttributeFn();
    if (fn == nullptr)
        return false;
    BOOL cloaked = FALSE;
    if (SUCCEEDED(fn(hwnd, 14 /* DWMWA_CLOAKED */, &cloaked, sizeof(cloaked))))
        return cloaked != FALSE;
    return false;
}

// DWM 扩展边框去掉了不可见的阴影区域；Win7 之前退回 GetWindowRect。
bool windowFrame(HWND hwnd, RECT *rect)
{
    DwmGetWindowAttributeFn fn = dwmGetWindowAttributeFn();
    if (fn != nullptr) {
        RECT extended;
        if (SUCCEEDED(fn(hwnd, 9 /* DWMWA_EXTENDED_FRAME_BOUNDS */,
                         &extended, sizeof(extended)))
            && extended.right > extended.left && extended.bottom > extended.top) {
            *rect = extended;
            return true;
        }
    }
    return GetWindowRect(hwnd, rect) != FALSE;
}

bool isCapturable(HWND hwnd, const POINT &point, RECT *frame)
{
    if (hwnd == nullptr || !IsWindowVisible(hwnd) || IsIconic(hwnd))
        return false;
    if (hwnd == GetShellWindow())
        return false;

    DWORD processId = 0;
    GetWindowThreadProcessId(hwnd, &processId);
    if (processId == GetCurrentProcessId())
        return false; // 跳过插件自己的遮罩层 / 编辑器

    const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((exStyle & WS_EX_TRANSPARENT) != 0)
        return false;
    if (isCloaked(hwnd))
        return false;
    if (!windowFrame(hwnd, frame))
        return false;
    if (frame->right <= frame->left || frame->bottom <= frame->top)
        return false;
    return PtInRect(frame, point) != FALSE;
}

struct EnumContext
{
    POINT point;
    HWND found;
};

BOOL CALLBACK enumWindowsProc(HWND hwnd, LPARAM lParam)
{
    EnumContext *context = reinterpret_cast<EnumContext *>(lParam);
    RECT frame;
    if (isCapturable(hwnd, context->point, &frame)) {
        // EnumWindows 按 Z 序从顶到底，第一个命中就是最上层窗口。
        context->found = hwnd;
        return FALSE;
    }
    return TRUE;
}

QRect platformWindowRectAtPoint(const QPoint &globalPos)
{
    const POINT native = toNativePoint(globalPos);
    HWND hwnd = WindowFromPoint(native);
    if (hwnd != nullptr)
        hwnd = GetAncestor(hwnd, GA_ROOT);

    RECT frame;
    if (!isCapturable(hwnd, native, &frame)) {
        // 全屏遮罩置顶时 WindowFromPoint 通常命中插件自己，改为按 Z 序枚举。
        EnumContext context;
        context.point = native;
        context.found = nullptr;
        EnumWindows(enumWindowsProc, reinterpret_cast<LPARAM>(&context));
        hwnd = context.found;
    }

    if (hwnd == nullptr)
        return QRect();

    // 只截客户区：标题栏、边框和最小化/最大化/关闭按钮都不进入截图。
    RECT client;
    if (!GetClientRect(hwnd, &client))
        return QRect();
    POINT origin = { 0, 0 };
    POINT farPoint = { client.right, client.bottom };
    if (!ClientToScreen(hwnd, &origin) || !ClientToScreen(hwnd, &farPoint))
        return QRect();
    RECT clientScreen = { origin.x, origin.y, farPoint.x, farPoint.y };
    if (clientScreen.right <= clientScreen.left
        || clientScreen.bottom <= clientScreen.top) {
        if (!GetWindowRect(hwnd, &clientScreen))
            return QRect();
    }
    return fromNativeRect(clientScreen, globalPos);
}

bool platformWindowPickerAvailable()
{
    return true;
}

#elif defined(Q_OS_MACOS) || defined(Q_OS_MAC)

// ---------------------------------------------------------------------------
// macOS：CGWindowListCopyWindowInfo，按前后顺序找包含该点的窗口
// ---------------------------------------------------------------------------

QRect platformWindowRectAtPoint(const QPoint &globalPos)
{
    CFArrayRef windows = CGWindowListCopyWindowInfo(
                kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
                kCGNullWindowID);
    if (windows == nullptr)
        return QRect(); // 没有屏幕录制权限时可能为空

    const ::pid_t selfPid = getpid();
    QRect result;
    const CFIndex count = CFArrayGetCount(windows);
    for (CFIndex i = 0; i < count; ++i) {
        CFDictionaryRef info =
                static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(windows, i));
        if (info == nullptr)
            continue;

        CFNumberRef pidRef = static_cast<CFNumberRef>(
                    CFDictionaryGetValue(info, kCGWindowOwnerPID));
        if (pidRef != nullptr) {
            int pid = 0;
            if (CFNumberGetValue(pidRef, kCFNumberIntType, &pid) && pid == selfPid)
                continue; // 跳过插件自己的遮罩层 / 编辑器
        }

        // 跳过菜单栏、桌面图层等；普通应用窗口 layer == 0。
        CFNumberRef layerRef = static_cast<CFNumberRef>(
                    CFDictionaryGetValue(info, kCGWindowLayer));
        if (layerRef != nullptr) {
            int layer = 0;
            if (CFNumberGetValue(layerRef, kCFNumberIntType, &layer) && layer != 0)
                continue;
        }

        CFDictionaryRef boundsRef = static_cast<CFDictionaryRef>(
                    CFDictionaryGetValue(info, kCGWindowBounds));
        if (boundsRef == nullptr)
            continue;
        CGRect bounds;
        if (!CGRectMakeWithDictionaryRepresentation(boundsRef, &bounds))
            continue;
        if (bounds.size.width < 2 || bounds.size.height < 2)
            continue;

        // CGWindowList 的 bounds 是全局坐标（左上角为原点，单位为 point），
        // 与 Qt 的逻辑坐标一致。
        const QRect rect(qRound(bounds.origin.x), qRound(bounds.origin.y),
                         qRound(bounds.size.width), qRound(bounds.size.height));
        if (!rect.contains(globalPos))
            continue;
        result = rect;
        break; // 列表前面的窗口更靠前
    }
    CFRelease(windows);
    return result;
}

bool platformWindowPickerAvailable()
{
    return true;
}

#elif defined(LISTERY_HAVE_X11)

// ---------------------------------------------------------------------------
// Linux X11：按 XQueryTree 的堆叠顺序找包含指针的顶层窗口。
// Wayland 会话下直接返回空矩形（优雅降级）。
// ---------------------------------------------------------------------------

bool isOwnWindow(Display *display, Window window)
{
    const Atom pidAtom = XInternAtom(display, "_NET_WM_PID", True);
    if (pidAtom == None)
        return false;
    unsigned char *data = nullptr;
    Atom type = None;
    int format = 0;
    unsigned long items = 0;
    unsigned long bytesAfter = 0;
    if (XGetWindowProperty(display, window, pidAtom, 0, 1, False, XA_CARDINAL,
                           &type, &format, &data, &items, &bytesAfter) != Success)
        return false;
    bool own = false;
    if (data != nullptr && items >= 1) {
        const unsigned long pid = static_cast<const unsigned long *>(
                    static_cast<const void *>(data))[0];
        own = (pid == static_cast<unsigned long>(getpid()));
    }
    if (data != nullptr)
        XFree(data);
    return own;
}

QRect platformWindowRectAtPoint(const QPoint &globalPos)
{
    // Wayland（含 XWayland）下 Qt 的窗口与坐标由 compositor 管理，X11 查询不可靠。
    if (QGuiApplication::platformName() != QLatin1String("xcb"))
        return QRect();

    Display *display = XOpenDisplay(nullptr);
    if (display == nullptr)
        return QRect();

    const qreal ratio = devicePixelRatioAt(globalPos);
    // XQueryPointer 返回的是 root 坐标（设备像素），不需要把 Qt 坐标换算过去。
    Window rootReturn = None;
    Window childReturn = None;
    int rootX = 0;
    int rootY = 0;
    int winX = 0;
    int winY = 0;
    unsigned int mask = 0;
    const Window root = DefaultRootWindow(display);
    XQueryPointer(display, root, &rootReturn, &childReturn,
                  &rootX, &rootY, &winX, &winY, &mask);

    QRect result;
    Window parentReturn = None;
    Window *children = nullptr;
    unsigned int count = 0;
    if (ratio > 0.0
        && XQueryTree(display, root, &rootReturn, &parentReturn, &children, &count)
        && children != nullptr) {
        // XQueryTree 返回自底向上的堆叠顺序，倒序遍历取最上层的窗口。
        for (int i = static_cast<int>(count) - 1; i >= 0; --i) {
            const Window window = children[i];
            XWindowAttributes attributes;
            if (XGetWindowAttributes(display, window, &attributes) != Success)
                continue;
            if (attributes.map_state != IsViewable || attributes.override_redirect)
                continue;
            if (attributes.width < 2 || attributes.height < 2)
                continue;

            Window ancestor = None;
            int absoluteX = 0;
            int absoluteY = 0;
            unsigned int unused = 0;
            if (!XTranslateCoordinates(display, window, root, 0, 0,
                                       &absoluteX, &absoluteY, &ancestor))
                continue;
            if (rootX < absoluteX || rootY < absoluteY
                || rootX >= absoluteX + static_cast<int>(attributes.width)
                || rootY >= absoluteY + static_cast<int>(attributes.height))
                continue;
            if (isOwnWindow(display, window))
                continue;

            result = QRect(qRound(absoluteX / ratio), qRound(absoluteY / ratio),
                           qRound(attributes.width / ratio),
                           qRound(attributes.height / ratio));
            break;
        }
        XFree(children);
    }
    XCloseDisplay(display);
    return result;
}

bool platformWindowPickerAvailable()
{
    return QGuiApplication::platformName() == QLatin1String("xcb");
}

#else // 其它平台（Wayland 专用构建、未知平台等）

QRect platformWindowRectAtPoint(const QPoint &)
{
    return QRect();
}

bool platformWindowPickerAvailable()
{
    return false;
}

#endif

} // namespace

QRect listeryWindowRectAtPoint(const QPoint &globalPos)
{
    return platformWindowRectAtPoint(globalPos);
}

bool listeryWindowPickerAvailable()
{
    return platformWindowPickerAvailable();
}
