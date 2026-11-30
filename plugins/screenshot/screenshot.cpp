/*
 * Listery 截图插件 / Screenshot plugin（仅 Windows）
 *
 *  - Alt+C 直接拉起，不经过搜索面板；
 *  - 支持桌面、窗口、区域三种截图方式（窗口只截客户区，不含标题栏和边框）；
 *  - 截图后可矩形 / 椭圆 / 箭头 / 画笔 / 文字标注，支持撤销；
 *  - 编辑器为无系统标题栏的窗口，拖动工具栏空白处移动，双击最大化/还原；
 *  - 一键复制到系统剪贴板（CF_DIB + PNG），或保存为 PNG / JPEG / BMP；
 *  - 纯 Win32 + GDI+，不依赖 Qt，符合 Listery 插件 ABI。
 */

#include "listery_plugin_api.h"

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#ifndef UNICODE
#  define UNICODE
#endif
#ifndef _UNICODE
#  define _UNICODE
#endif

#include <windows.h>
#include <windowsx.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <imm.h>
#include <gdiplus.h>
#include <objidl.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <memory>
#include <string>
#include <vector>

namespace {

using Gdiplus::Bitmap;
using Gdiplus::BitmapData;
using Gdiplus::Color;
using Gdiplus::Font;
using Gdiplus::FontFamily;
using Gdiplus::Graphics;
using Gdiplus::GraphicsPath;
using Gdiplus::GraphicsState;
using Gdiplus::Pen;
using Gdiplus::PointF;
using Gdiplus::RectF;
using Gdiplus::SolidBrush;
using Gdiplus::StringAlignment;
using Gdiplus::StringFormat;

// ===========================================================================
// 全局状态
// ===========================================================================

HINSTANCE g_instance = nullptr;
const ListeryHostV1 *g_host = nullptr;
ULONG_PTR g_gdiplusToken = 0;
bool g_active = false;
FontFamily *g_fontFamily = nullptr;

const wchar_t *kOverlayClass = L"ListeryScreenshotOverlay";
const wchar_t *kEditorClass = L"ListeryScreenshotEditor";

const int kIdRegion = 1;
const int kIdWindow = 2;
const int kIdDesktop = 3;
const int kIdCancel = 4;

// ===========================================================================
// 通用小工具
// ===========================================================================

float clampFloat(float value, float low, float high)
{
    if (value < low)
        return low;
    if (value > high)
        return high;
    return value;
}

float dpiScale(HWND hwnd)
{
    typedef UINT(WINAPI *GetDpiForWindowFn)(HWND);
    static GetDpiForWindowFn fn = nullptr;
    static bool resolved = false;
    if (!resolved) {
        HMODULE user32 = GetModuleHandleW(L"user32.dll");
        if (user32 != nullptr) {
            fn = reinterpret_cast<GetDpiForWindowFn>(
                reinterpret_cast<void *>(GetProcAddress(user32, "GetDpiForWindow")));
        }
        resolved = true;
    }

    UINT dpi = 96;
    if (fn != nullptr && hwnd != nullptr) {
        dpi = fn(hwnd);
    } else {
        HDC dc = GetDC(hwnd);
        if (dc != nullptr) {
            dpi = static_cast<UINT>(GetDeviceCaps(dc, LOGPIXELSX));
            ReleaseDC(hwnd, dc);
        }
    }
    if (dpi == 0)
        dpi = 96;
    return static_cast<float>(dpi) / 96.0f;
}

void activateWindow(HWND hwnd)
{
    if (hwnd == nullptr)
        return;

    // 全局热键触发时宿主通常不是前台进程，SetForegroundWindow 会被系统拒绝；
    // 临时附加到前台线程即可把自己的窗口提到最前并拿到键盘焦点。
    HWND foreground = GetForegroundWindow();
    DWORD foregroundThread = 0;
    if (foreground != nullptr)
        foregroundThread = GetWindowThreadProcessId(foreground, nullptr);
    const DWORD currentThread = GetCurrentThreadId();
    const bool attached = foregroundThread != 0 && foregroundThread != currentThread;
    if (attached)
        AttachThreadInput(currentThread, foregroundThread, TRUE);

    ShowWindow(hwnd, SW_SHOWNORMAL);
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetForegroundWindow(hwnd);
    SetActiveWindow(hwnd);
    SetFocus(hwnd);

    if (attached)
        AttachThreadInput(currentThread, foregroundThread, FALSE);
}

FontFamily *uiFontFamily()
{
    if (g_fontFamily != nullptr)
        return g_fontFamily;

    const wchar_t *names[] = {
        L"Microsoft YaHei UI", L"Microsoft YaHei", L"Segoe UI",
        L"Tahoma", L"SimSun", L"Arial"
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        FontFamily *family = new FontFamily(names[i]);
        if (family->IsAvailable()) {
            g_fontFamily = family;
            return g_fontFamily;
        }
        delete family;
    }
    g_fontFamily = new FontFamily(L"Arial");
    return g_fontFamily;
}

void releaseFontFamily()
{
    delete g_fontFamily;
    g_fontFamily = nullptr;
}

void drawText(Graphics &g, const std::wstring &text, const RectF &rect, float size,
              Color color, StringAlignment align = Gdiplus::StringAlignmentCenter,
              bool bold = false)
{
    if (text.empty())
        return;
    Font font(uiFontFamily(), size,
              bold ? Gdiplus::FontStyleBold : Gdiplus::FontStyleRegular,
              Gdiplus::UnitPixel);
    SolidBrush brush(color);
    StringFormat format;
    format.SetAlignment(align);
    format.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    format.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    format.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    g.DrawString(text.c_str(), static_cast<INT>(text.size()), &font, rect, &format, &brush);
}

void addRoundRect(GraphicsPath &path, const RectF &rect, float radius)
{
    float diameter = radius * 2.0f;
    diameter = std::min(diameter, rect.Width);
    diameter = std::min(diameter, rect.Height);
    if (diameter <= 0.0f) {
        path.AddRectangle(rect);
        return;
    }
    path.AddArc(rect.X, rect.Y, diameter, diameter, 180.0f, 90.0f);
    path.AddArc(rect.GetRight() - diameter, rect.Y, diameter, diameter, 270.0f, 90.0f);
    path.AddArc(rect.GetRight() - diameter, rect.GetBottom() - diameter,
                diameter, diameter, 0.0f, 90.0f);
    path.AddArc(rect.X, rect.GetBottom() - diameter, diameter, diameter, 90.0f, 90.0f);
    path.CloseFigure();
}

RectF rectToRectF(const RECT &r)
{
    return RectF(static_cast<Gdiplus::REAL>(r.left),
                 static_cast<Gdiplus::REAL>(r.top),
                 static_cast<Gdiplus::REAL>(r.right - r.left),
                 static_cast<Gdiplus::REAL>(r.bottom - r.top));
}

RECT normalizedRect(POINT a, POINT b)
{
    RECT r;
    r.left = std::min(a.x, b.x);
    r.top = std::min(a.y, b.y);
    r.right = std::max(a.x, b.x);
    r.bottom = std::max(a.y, b.y);
    return r;
}

// ===========================================================================
// 截图数据
// ===========================================================================

struct CapturedImage
{
    int width = 0;
    int height = 0;
    std::vector<unsigned char> pixels; // BGRA, top-down

    bool valid() const
    {
        return width > 0 && height > 0
               && pixels.size() >= static_cast<size_t>(width) * height * 4;
    }
};

struct Capture
{
    CapturedImage image;
    RECT bounds = {0, 0, 0, 0};
};

Capture captureDesktop()
{
    Capture capture;
    capture.bounds.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    capture.bounds.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    capture.bounds.right = capture.bounds.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
    capture.bounds.bottom = capture.bounds.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);

    const int width = capture.bounds.right - capture.bounds.left;
    const int height = capture.bounds.bottom - capture.bounds.top;
    if (width <= 0 || height <= 0)
        return capture;

    HDC screen = GetDC(nullptr);
    if (screen == nullptr)
        return capture;
    HDC memory = CreateCompatibleDC(screen);

    BITMAPINFO info;
    ZeroMemory(&info, sizeof(info));
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height; // top-down
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    void *bits = nullptr;
    HBITMAP dib = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (dib != nullptr && memory != nullptr && bits != nullptr) {
        HGDIOBJ old = SelectObject(memory, dib);
        if (BitBlt(memory, 0, 0, width, height, screen,
                   capture.bounds.left, capture.bounds.top, SRCCOPY | CAPTUREBLT)) {
            GdiFlush();
            capture.image.width = width;
            capture.image.height = height;
            const unsigned char *begin = static_cast<const unsigned char *>(bits);
            capture.image.pixels.assign(begin, begin + static_cast<size_t>(width) * height * 4);
            // BitBlt 出来的 alpha 通常是 0；GDI+ 会把它当全透明，统一改成不透明。
            for (size_t i = 3; i < capture.image.pixels.size(); i += 4)
                capture.image.pixels[i] = 255;
        }
        SelectObject(memory, old);
    }

    if (dib != nullptr)
        DeleteObject(dib);
    if (memory != nullptr)
        DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    return capture;
}

CapturedImage cropCapture(const Capture &capture, RECT rect)
{
    CapturedImage result;
    if (!capture.image.valid())
        return result;

    rect.left = std::max(rect.left, capture.bounds.left);
    rect.top = std::max(rect.top, capture.bounds.top);
    rect.right = std::min(rect.right, capture.bounds.right);
    rect.bottom = std::min(rect.bottom, capture.bounds.bottom);

    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0)
        return result;

    result.width = width;
    result.height = height;
    result.pixels.resize(static_cast<size_t>(width) * height * 4);

    const int sourceX = rect.left - capture.bounds.left;
    const int sourceY = rect.top - capture.bounds.top;
    for (int y = 0; y < height; ++y) {
        const unsigned char *source =
            capture.image.pixels.data()
            + (static_cast<size_t>(sourceY + y) * capture.image.width + sourceX) * 4;
        unsigned char *target = result.pixels.data() + static_cast<size_t>(y) * width * 4;
        memcpy(target, source, static_cast<size_t>(width) * 4);
    }
    return result;
}

std::unique_ptr<Bitmap> bitmapFromImage(const CapturedImage &image)
{
    if (!image.valid())
        return std::unique_ptr<Bitmap>();

    std::unique_ptr<Bitmap> bitmap(
        new Bitmap(image.width, image.height, PixelFormat32bppARGB));
    if (bitmap->GetLastStatus() != Gdiplus::Ok)
        return std::unique_ptr<Bitmap>();

    Gdiplus::Rect rect(0, 0, image.width, image.height);
    BitmapData data;
    if (bitmap->LockBits(&rect, Gdiplus::ImageLockModeWrite,
                         PixelFormat32bppARGB, &data) != Gdiplus::Ok) {
        return std::unique_ptr<Bitmap>();
    }

    const int sourceStride = image.width * 4;
    unsigned char *destinationBase = static_cast<unsigned char *>(data.Scan0);
    for (int y = 0; y < image.height; ++y) {
        unsigned char *destination =
            data.Stride >= 0
                ? destinationBase + static_cast<size_t>(y) * data.Stride
                : destinationBase + static_cast<size_t>(image.height - 1 - y) * (-data.Stride);
        memcpy(destination, image.pixels.data() + static_cast<size_t>(y) * sourceStride,
               sourceStride);
    }
    bitmap->UnlockBits(&data);
    return bitmap;
}

void drawImage(Graphics &g, const CapturedImage &image, const RectF &destination)
{
    if (!image.valid())
        return;
    Bitmap bitmap(image.width, image.height, image.width * 4, PixelFormat32bppARGB,
                  const_cast<BYTE *>(image.pixels.data()));
    g.DrawImage(&bitmap, destination);
}

// ===========================================================================
// 窗口识别（窗口模式）
// ===========================================================================

typedef HRESULT(WINAPI *DwmGetWindowAttributeFn)(HWND, DWORD, PVOID, DWORD);

DwmGetWindowAttributeFn dwmGetWindowAttributeFn()
{
    static DwmGetWindowAttributeFn fn = nullptr;
    static bool tried = false;
    if (!tried) {
        HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
        if (dwm != nullptr) {
            fn = reinterpret_cast<DwmGetWindowAttributeFn>(
                reinterpret_cast<void *>(GetProcAddress(dwm, "DwmGetWindowAttribute")));
        }
        tried = true;
    }
    return fn;
}

bool windowBounds(HWND hwnd, RECT *rect)
{
    if (!GetWindowRect(hwnd, rect))
        return false;

    // Win7+ 用 DWM 扩展边框，去掉不可见的阴影区域；失败时退回 GetWindowRect。
    DwmGetWindowAttributeFn fn = dwmGetWindowAttributeFn();
    if (fn != nullptr) {
        RECT extended;
        if (SUCCEEDED(fn(hwnd, 9 /* DWMWA_EXTENDED_FRAME_BOUNDS */,
                         &extended, sizeof(extended)))
            && extended.right > extended.left && extended.bottom > extended.top) {
            *rect = extended;
        }
    }
    return true;
}

// 窗口模式下只截客户区：把 GetClientRect(0,0) 映射到屏幕坐标，
// 这样标题栏、边框以及最小化/最大化/关闭按钮都不会进入截图。
bool windowClientBounds(HWND hwnd, RECT *rect)
{
    RECT client;
    if (!GetClientRect(hwnd, &client))
        return false;
    POINT origin = {0, 0};
    POINT farPt = {client.right, client.bottom};
    if (!ClientToScreen(hwnd, &origin) || !ClientToScreen(hwnd, &farPt))
        return false;
    rect->left = origin.x;
    rect->top = origin.y;
    rect->right = farPt.x;
    rect->bottom = farPt.y;
    return rect->right > rect->left && rect->bottom > rect->top;
}

bool isCapturableWindow(HWND hwnd, POINT point)
{
    if (hwnd == nullptr || !IsWindowVisible(hwnd) || IsIconic(hwnd))
        return false;
    if (hwnd == GetShellWindow())
        return false;

    DWORD processId = 0;
    GetWindowThreadProcessId(hwnd, &processId);
    if (processId == GetCurrentProcessId())
        return false; // 跳过自己的遮罩层/编辑器

    LONG exStyle = GetWindowLongW(hwnd, GWL_EXSTYLE);
    if ((exStyle & WS_EX_TRANSPARENT) != 0)
        return false;

    DwmGetWindowAttributeFn fn = dwmGetWindowAttributeFn();
    if (fn != nullptr) {
        BOOL cloaked = FALSE;
        if (SUCCEEDED(fn(hwnd, 14 /* DWMWA_CLOAKED */, &cloaked, sizeof(cloaked)))
            && cloaked) {
            return false; // 不可见的 UWP 幽灵窗口
        }
    }

    RECT rect;
    if (!windowBounds(hwnd, &rect))
        return false;
    if (rect.right <= rect.left || rect.bottom <= rect.top)
        return false;
    return PtInRect(&rect, point) != FALSE;
}

bool windowAtPoint(POINT point, RECT *rect)
{
    for (HWND hwnd = GetTopWindow(nullptr); hwnd != nullptr;
         hwnd = GetWindow(hwnd, GW_HWNDNEXT)) {
        if (isCapturableWindow(hwnd, point))
            return windowClientBounds(hwnd, rect) || windowBounds(hwnd, rect);
    }
    return false;
}

// ===========================================================================
// 编码 / 剪贴板
// ===========================================================================

bool getEncoderClsid(const wchar_t *mime, CLSID *clsid)
{
    UINT count = 0;
    UINT size = 0;
    if (Gdiplus::GetImageEncodersSize(&count, &size) != Gdiplus::Ok || size == 0)
        return false;
    std::vector<unsigned char> buffer(size);
    Gdiplus::ImageCodecInfo *codecs =
        reinterpret_cast<Gdiplus::ImageCodecInfo *>(buffer.data());
    if (Gdiplus::GetImageEncoders(count, size, codecs) != Gdiplus::Ok)
        return false;
    for (UINT i = 0; i < count; ++i) {
        if (wcscmp(codecs[i].MimeType, mime) == 0) {
            *clsid = codecs[i].Clsid;
            return true;
        }
    }
    return false;
}

std::wstring lowerExtension(const std::wstring &path)
{
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos)
        return std::wstring();
    std::wstring extension = path.substr(dot + 1);
    for (size_t i = 0; i < extension.size(); ++i)
        extension[i] = static_cast<wchar_t>(towlower(extension[i]));
    return extension;
}

bool saveBitmapToFile(Bitmap *bitmap, const std::wstring &path)
{
    const std::wstring extension = lowerExtension(path);
    const wchar_t *mime = L"image/png";
    if (extension == L"jpg" || extension == L"jpeg")
        mime = L"image/jpeg";
    else if (extension == L"bmp")
        mime = L"image/bmp";

    CLSID clsid;
    if (!getEncoderClsid(mime, &clsid))
        return false;

    if (wcscmp(mime, L"image/jpeg") == 0) {
        Gdiplus::EncoderParameters parameters;
        parameters.Count = 1;
        parameters.Parameter[0].Guid = Gdiplus::EncoderQuality;
        parameters.Parameter[0].Type = Gdiplus::EncoderParameterValueTypeLong;
        parameters.Parameter[0].NumberOfValues = 1;
        ULONG quality = 92;
        parameters.Parameter[0].Value = &quality;
        return bitmap->Save(path.c_str(), &clsid, &parameters) == Gdiplus::Ok;
    }
    return bitmap->Save(path.c_str(), &clsid, nullptr) == Gdiplus::Ok;
}

bool copyBitmapToClipboard(Bitmap *bitmap)
{
    const int width = static_cast<int>(bitmap->GetWidth());
    const int height = static_cast<int>(bitmap->GetHeight());
    if (width <= 0 || height <= 0)
        return false;

    Gdiplus::Rect rect(0, 0, width, height);
    BitmapData data;
    if (bitmap->LockBits(&rect, Gdiplus::ImageLockModeRead,
                         PixelFormat32bppARGB, &data) != Gdiplus::Ok) {
        return false;
    }

    const int stride = width * 4;
    const SIZE_T dibSize = sizeof(BITMAPINFOHEADER) + static_cast<SIZE_T>(stride) * height;
    HGLOBAL dibHandle = GlobalAlloc(GMEM_MOVEABLE, dibSize);
    if (dibHandle == nullptr) {
        bitmap->UnlockBits(&data);
        return false;
    }

    BITMAPINFOHEADER *header =
        static_cast<BITMAPINFOHEADER *>(GlobalLock(dibHandle));
    ZeroMemory(header, sizeof(BITMAPINFOHEADER));
    header->biSize = sizeof(BITMAPINFOHEADER);
    header->biWidth = width;
    header->biHeight = height; // bottom-up，兼容性最好
    header->biPlanes = 1;
    header->biBitCount = 32;
    header->biCompression = BI_RGB;
    header->biSizeImage = stride * height;

    unsigned char *destination = reinterpret_cast<unsigned char *>(header + 1);
    const unsigned char *source = static_cast<const unsigned char *>(data.Scan0);
    for (int y = 0; y < height; ++y) {
        const unsigned char *row =
            source + static_cast<size_t>(height - 1 - y) * data.Stride;
        memcpy(destination + static_cast<size_t>(y) * stride, row, stride);
        // 有些程序把 alpha=0 当成透明，强制写满。
        for (int x = 0; x < width; ++x)
            destination[static_cast<size_t>(y) * stride + x * 4 + 3] = 255;
    }
    GlobalUnlock(dibHandle);
    bitmap->UnlockBits(&data);

    // 现代应用（浏览器、聊天工具）优先认 PNG 格式，额外放一份。
    HGLOBAL pngHandle = nullptr;
    IStream *stream = nullptr;
    if (SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &stream))) {
        CLSID pngClsid;
        if (getEncoderClsid(L"image/png", &pngClsid)
            && bitmap->Save(stream, &pngClsid, nullptr) == Gdiplus::Ok) {
            STATSTG stat;
            ZeroMemory(&stat, sizeof(stat));
            if (SUCCEEDED(stream->Stat(&stat, STATFLAG_NONAME))) {
                const ULONG size = static_cast<ULONG>(stat.cbSize.QuadPart);
                pngHandle = GlobalAlloc(GMEM_MOVEABLE, size);
                if (pngHandle != nullptr) {
                    void *memory = GlobalLock(pngHandle);
                    LARGE_INTEGER zero;
                    zero.QuadPart = 0;
                    stream->Seek(zero, STREAM_SEEK_SET, nullptr);
                    ULONG read = 0;
                    stream->Read(memory, size, &read);
                    GlobalUnlock(pngHandle);
                }
            }
        }
        stream->Release();
    }

    bool copied = false;
    for (int attempt = 0; attempt < 6; ++attempt) {
        if (OpenClipboard(nullptr)) {
            EmptyClipboard();
            if (SetClipboardData(CF_DIB, dibHandle) != nullptr)
                dibHandle = nullptr;
            if (pngHandle != nullptr) {
                UINT format = RegisterClipboardFormatW(L"PNG");
                if (format != 0 && SetClipboardData(format, pngHandle) != nullptr)
                    pngHandle = nullptr;
            }
            CloseClipboard();
            copied = true;
            break;
        }
        Sleep(15);
    }

    if (dibHandle != nullptr)
        GlobalFree(dibHandle);
    if (pngHandle != nullptr)
        GlobalFree(pngHandle);
    return copied;
}

std::wstring defaultSavePath()
{
    wchar_t directory[MAX_PATH];
    ZeroMemory(directory, sizeof(directory));
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_MYPICTURES, nullptr,
                                SHGFP_TYPE_CURRENT, directory))) {
        if (FAILED(SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY, nullptr,
                                    SHGFP_TYPE_CURRENT, directory))) {
            directory[0] = L'\0';
        }
    }

    SYSTEMTIME time;
    GetLocalTime(&time);
    wchar_t name[128];
    swprintf(name, 128, L"截图_%04d%02d%02d_%02d%02d%02d.png",
             time.wYear, time.wMonth, time.wDay,
             time.wHour, time.wMinute, time.wSecond);

    std::wstring path = directory;
    if (!path.empty() && path[path.size() - 1] != L'\\')
        path += L'\\';
    path += name;
    return path;
}

// ===========================================================================
// 截图选择遮罩
// ===========================================================================

struct OverlayButton
{
    RECT rect = {0, 0, 0, 0};
    int id = 0;
    std::wstring label;
};

struct OverlayState
{
    Capture capture;
    RECT virtualRect = {0, 0, 0, 0};
    HWND hwnd = nullptr;
    bool closed = false;

    int mode = kIdRegion;
    float scale = 1.0f;

    bool dragging = false;
    POINT start = {0, 0};
    POINT current = {0, 0};
    bool hasSelection = false;
    RECT selection = {0, 0, 0, 0};

    bool hasTarget = false;
    RECT targetRect = {0, 0, 0, 0};

    std::vector<OverlayButton> buttons;
    int hoveredButton = 0;
    RECT toolbarRect = {0, 0, 0, 0};

    bool hasResult = false;
    CapturedImage result;
};

bool ensureWindowClass(const wchar_t *name, WNDPROC procedure)
{
    WNDCLASSEXW windowClass;
    ZeroMemory(&windowClass, sizeof(windowClass));
    windowClass.cbSize = sizeof(windowClass);
    windowClass.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    windowClass.lpfnWndProc = procedure;
    windowClass.hInstance = g_instance;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hbrBackground = nullptr;
    windowClass.lpszClassName = name;
    if (RegisterClassExW(&windowClass) == 0
        && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }
    return true;
}

int hitOverlayButton(const OverlayState *state, POINT point)
{
    for (size_t i = 0; i < state->buttons.size(); ++i) {
        if (PtInRect(&state->buttons[i].rect, point))
            return state->buttons[i].id;
    }
    return 0;
}

void layoutOverlay(OverlayState *state, int clientWidth)
{
    const float scale = state->scale;
    const int buttonWidth = static_cast<int>(78 * scale);
    const int buttonHeight = static_cast<int>(42 * scale);
    const int gap = static_cast<int>(8 * scale);
    const int padding = static_cast<int>(8 * scale);
    const int count = 4;
    const int totalWidth = count * buttonWidth + (count - 1) * gap;

    int x = (clientWidth - totalWidth) / 2;
    int y = static_cast<int>(24 * scale);
    state->toolbarRect.left = x - padding;
    state->toolbarRect.top = y - padding;
    state->toolbarRect.right = x + totalWidth + padding;
    state->toolbarRect.bottom = y + buttonHeight + padding;

    state->buttons.clear();
    const wchar_t *labels[count] = {L"区域", L"窗口", L"桌面", L"取消"};
    const int ids[count] = {kIdRegion, kIdWindow, kIdDesktop, kIdCancel};
    for (int i = 0; i < count; ++i) {
        OverlayButton button;
        button.id = ids[i];
        button.label = labels[i];
        button.rect.left = x;
        button.rect.top = y;
        button.rect.right = x + buttonWidth;
        button.rect.bottom = y + buttonHeight;
        state->buttons.push_back(button);
        x += buttonWidth + gap;
    }
}

void finishOverlay(OverlayState *state, RECT screenRect)
{
    state->result = cropCapture(state->capture, screenRect);
    state->hasResult = state->result.valid();
    if (IsWindow(state->hwnd))
        DestroyWindow(state->hwnd);
}

void cancelOverlay(OverlayState *state)
{
    if (IsWindow(state->hwnd))
        DestroyWindow(state->hwnd);
}

void updateWindowTarget(OverlayState *state)
{
    POINT cursor;
    GetCursorPos(&cursor);
    RECT rect;
    const bool found = windowAtPoint(cursor, &rect);
    if (found != state->hasTarget || (found && !EqualRect(&rect, &state->targetRect))) {
        state->hasTarget = found;
        if (found)
            state->targetRect = rect;
        InvalidateRect(state->hwnd, nullptr, FALSE);
    }
}

void paintOverlay(OverlayState *state)
{
    PAINTSTRUCT paint;
    HDC hdc = BeginPaint(state->hwnd, &paint);
    RECT client;
    GetClientRect(state->hwnd, &client);
    const int width = client.right;
    const int height = client.bottom;

    HDC memory = CreateCompatibleDC(hdc);
    HBITMAP buffer = CreateCompatibleBitmap(hdc, width, height);
    HGDIOBJ old = SelectObject(memory, buffer);

    {
        Graphics g(memory);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

        drawImage(g, state->capture.image, RectF(0, 0, static_cast<Gdiplus::REAL>(width),
                                                 static_cast<Gdiplus::REAL>(height)));

        SolidBrush dim(Color(118, 0, 0, 0));
        g.FillRectangle(&dim, 0, 0, width, height);

        RECT highlight = {0, 0, 0, 0};
        bool hasHighlight = false;
        if (state->mode == kIdRegion && state->hasSelection) {
            highlight = state->selection;
            hasHighlight = true;
        } else if (state->mode == kIdWindow && state->hasTarget) {
            highlight = state->targetRect;
            OffsetRect(&highlight, -state->virtualRect.left, -state->virtualRect.top);
            hasHighlight = true;
        }

        if (hasHighlight && highlight.right > highlight.left
            && highlight.bottom > highlight.top) {
            GraphicsState saved = g.Save();
            g.SetClip(Gdiplus::Rect(highlight.left, highlight.top,
                                    highlight.right - highlight.left,
                                    highlight.bottom - highlight.top));
            drawImage(g, state->capture.image,
                      RectF(0, 0, static_cast<Gdiplus::REAL>(width),
                            static_cast<Gdiplus::REAL>(height)));
            g.Restore(saved);

            Pen border(Color(255, 0, 174, 255), std::max(2.0f, 2.0f * state->scale));
            g.DrawRectangle(&border,
                            static_cast<Gdiplus::REAL>(highlight.left),
                            static_cast<Gdiplus::REAL>(highlight.top),
                            static_cast<Gdiplus::REAL>(highlight.right - highlight.left - 1),
                            static_cast<Gdiplus::REAL>(highlight.bottom - highlight.top - 1));

            std::wstring sizeText = std::to_wstring(highlight.right - highlight.left)
                                    + L" × "
                                    + std::to_wstring(highlight.bottom - highlight.top);
            const float labelWidth = 96.0f * state->scale;
            const float labelHeight = 26.0f * state->scale;
            float labelX = static_cast<float>(highlight.left);
            float labelY = static_cast<float>(highlight.top) - labelHeight - 6.0f * state->scale;
            if (labelY < 0)
                labelY = static_cast<float>(highlight.top) + 6.0f * state->scale;
            if (labelX + labelWidth > width)
                labelX = width - labelWidth;
            RectF labelRect(labelX, labelY, labelWidth, labelHeight);
            GraphicsPath path;
            addRoundRect(path, labelRect, 5.0f * state->scale);
            SolidBrush labelBackground(Color(220, 0, 0, 0));
            g.FillPath(&labelBackground, &path);
            drawText(g, sizeText, labelRect, 13.0f * state->scale,
                     Color(255, 255, 255, 255));
        }

        // 顶部工具栏
        RectF toolbarRect = rectToRectF(state->toolbarRect);
        GraphicsPath toolbarPath;
        addRoundRect(toolbarPath, toolbarRect, 10.0f * state->scale);
        SolidBrush toolbarBackground(Color(238, 30, 32, 38));
        g.FillPath(&toolbarBackground, &toolbarPath);
        Pen toolbarBorder(Color(75, 255, 255, 255), 1.0f);
        g.DrawPath(&toolbarBorder, &toolbarPath);

        for (size_t i = 0; i < state->buttons.size(); ++i) {
            const OverlayButton &button = state->buttons[i];
            const bool active = button.id == state->mode;
            const bool hover = button.id == state->hoveredButton;
            RectF buttonRect = rectToRectF(button.rect);
            if (active || hover) {
                GraphicsPath buttonPath;
                addRoundRect(buttonPath, buttonRect, 7.0f * state->scale);
                SolidBrush buttonBackground(
                    active ? Color(255, 42, 130, 218) : Color(255, 70, 72, 78));
                g.FillPath(&buttonBackground, &buttonPath);
            }
            drawText(g, button.label, buttonRect, 15.0f * state->scale,
                     Color(255, 245, 245, 245));
        }

        const std::wstring hint =
            state->mode == kIdWindow
                ? L"点击要截取的窗口 · 1 桌面 · 2 窗口 · 3 区域 · Esc 取消"
                : L"拖动选择区域 · 1 桌面 · 2 窗口 · 3 区域 · Esc 取消";
        const float hintWidth = 540.0f * state->scale;
        const float hintHeight = 32.0f * state->scale;
        RectF hintRect((width - hintWidth) / 2.0f,
                       height - hintHeight - 28.0f * state->scale,
                       hintWidth, hintHeight);
        GraphicsPath hintPath;
        addRoundRect(hintPath, hintRect, 16.0f * state->scale);
        SolidBrush hintBackground(Color(190, 0, 0, 0));
        g.FillPath(&hintBackground, &hintPath);
        drawText(g, hint, hintRect, 14.0f * state->scale, Color(235, 255, 255, 255));
    }

    BitBlt(hdc, 0, 0, width, height, memory, 0, 0, SRCCOPY);
    SelectObject(memory, old);
    DeleteObject(buffer);
    DeleteDC(memory);
    EndPaint(state->hwnd, &paint);
}

LRESULT CALLBACK overlayProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    OverlayState *state = reinterpret_cast<OverlayState *>(
        GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (message) {
    case WM_NCCREATE: {
        CREATESTRUCTW *create = reinterpret_cast<CREATESTRUCTW *>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                          reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        return TRUE;
    }
    case WM_CREATE:
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        if (state != nullptr)
            paintOverlay(state);
        return 0;
    case WM_MOUSEMOVE: {
        if (state == nullptr)
            break;
        POINT point = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        const int hovered = hitOverlayButton(state, point);
        if (hovered != state->hoveredButton) {
            state->hoveredButton = hovered;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        if (state->dragging) {
            state->current = point;
            state->selection = normalizedRect(state->start, state->current);
            state->hasSelection = true;
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (state->mode == kIdWindow) {
            updateWindowTarget(state);
        }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        if (state == nullptr)
            break;
        SetFocus(hwnd);
        POINT point = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        const int button = hitOverlayButton(state, point);
        if (button == kIdRegion || button == kIdWindow) {
            state->mode = button;
            state->dragging = false;
            state->hasSelection = false;
            state->hasTarget = false;
            if (button == kIdWindow)
                updateWindowTarget(state);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (button == kIdDesktop) {
            finishOverlay(state, state->virtualRect);
            return 0;
        }
        if (button == kIdCancel) {
            cancelOverlay(state);
            return 0;
        }

        if (state->mode == kIdRegion) {
            state->dragging = true;
            state->start = point;
            state->current = point;
            state->hasSelection = false;
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (state->mode == kIdWindow) {
            if (state->hasTarget)
                finishOverlay(state, state->targetRect);
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        if (state == nullptr)
            break;
        if (!state->dragging)
            return 0;
        state->dragging = false;
        ReleaseCapture();
        if (state->hasSelection) {
            RECT selection = state->selection;
            OffsetRect(&selection, state->virtualRect.left, state->virtualRect.top);
            if (selection.right - selection.left >= 3
                && selection.bottom - selection.top >= 3) {
                finishOverlay(state, selection);
                return 0;
            }
        }
        state->hasSelection = false;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_RBUTTONDOWN:
        if (state != nullptr)
            cancelOverlay(state);
        return 0;
    case WM_KEYDOWN: {
        if (state == nullptr)
            break;
        switch (wParam) {
        case VK_ESCAPE:
            cancelOverlay(state);
            return 0;
        case '1':
            finishOverlay(state, state->virtualRect);
            return 0;
        case '2':
            state->mode = kIdWindow;
            state->hasSelection = false;
            state->dragging = false;
            updateWindowTarget(state);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case '3':
            state->mode = kIdRegion;
            state->hasTarget = false;
            state->hasSelection = false;
            state->dragging = false;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case VK_RETURN:
            if (state->mode == kIdRegion && state->hasSelection) {
                RECT selection = state->selection;
                OffsetRect(&selection, state->virtualRect.left, state->virtualRect.top);
                finishOverlay(state, selection);
            } else if (state->mode == kIdWindow && state->hasTarget) {
                finishOverlay(state, state->targetRect);
            }
            return 0;
        default:
            break;
        }
        return 0;
    }
    case WM_SETCURSOR: {
        if (LOWORD(lParam) == HTCLIENT && state != nullptr) {
            POINT point;
            GetCursorPos(&point);
            ScreenToClient(hwnd, &point);
            if (hitOverlayButton(state, point) != 0) {
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            } else if (state->mode == kIdWindow) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
            } else {
                SetCursor(LoadCursorW(nullptr, IDC_CROSS));
            }
            return TRUE;
        }
        break;
    }
    case WM_DESTROY:
        if (state != nullptr)
            state->closed = true;
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

bool showOverlay(Capture &&capture, CapturedImage *result)
{
    OverlayState state;
    state.capture = std::move(capture);
    state.virtualRect = state.capture.bounds;
    state.scale = dpiScale(nullptr);

    if (!ensureWindowClass(kOverlayClass, overlayProc))
        return false;

    const int width = state.virtualRect.right - state.virtualRect.left;
    const int height = state.virtualRect.bottom - state.virtualRect.top;
    if (width <= 0 || height <= 0)
        return false;

    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kOverlayClass, L"", WS_POPUP,
        state.virtualRect.left, state.virtualRect.top, width, height,
        nullptr, nullptr, g_instance, &state);
    if (hwnd == nullptr)
        return false;

    state.hwnd = hwnd;
    layoutOverlay(&state, width);
    activateWindow(hwnd);
    UpdateWindow(hwnd);

    while (!state.closed) {
        MSG message;
        if (!GetMessageW(&message, nullptr, 0, 0))
            break;
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    if (IsWindow(hwnd))
        DestroyWindow(hwnd);
    if (state.hasResult) {
        *result = std::move(state.result);
        return true;
    }
    return false;
}

// ===========================================================================
// 截图编辑器
// ===========================================================================

enum Tool
{
    ToolRect = 0,
    ToolEllipse,
    ToolArrow,
    ToolPen,
    ToolText
};

enum
{
    IdToolRect = 100,
    IdToolEllipse,
    IdToolArrow,
    IdToolPen,
    IdToolText,
    IdUndo = 200,
    IdSave,
    IdCopy,
    IdClose,
    IdColorBase = 300,
    IdWidthBase = 400
};

enum ButtonKind
{
    ButtonTool,
    ButtonColor,
    ButtonWidth,
    ButtonAction
};

struct Annotation
{
    Tool tool = ToolRect;
    Color color = Color(255, 230, 60, 60);
    float width = 3.0f;
    RectF rect = RectF(0, 0, 0, 0);
    std::vector<PointF> points;
    std::wstring text;
    PointF textPos = PointF(0, 0);
    float fontSize = 28.0f;
};

struct EditorButton
{
    RECT rect = {0, 0, 0, 0};
    int id = 0;
    ButtonKind kind = ButtonAction;
    std::wstring label;
    Color color = Color(255, 255, 255, 255);
};

struct EditorState
{
    CapturedImage image;
    std::unique_ptr<Bitmap> base;
    HWND hwnd = nullptr;
    bool closed = false;

    Tool tool = ToolRect;
    Color color = Color(255, 230, 60, 60);
    float lineWidth = 3.0f;

    std::vector<Annotation> annotations;
    Annotation current;
    bool drawing = false;
    POINT dragStart = {0, 0};

    // 文字工具直接画布输入：editingText 为 true 时，键盘输入写入
    // annotations[editingIndex].text。composing / composition 保存输入法的
    // 组字过程，在画布上预览；提交的文字仍由 WM_CHAR 落入 text。
    bool editingText = false;
    size_t editingIndex = 0;
    bool composing = false;
    std::wstring composition;

    std::wstring status;
    DWORD statusUntil = 0;

    float uiScale = 1.0f;
    float imageScale = 1.0f;
    int imageX = 0;
    int imageY = 0;
    int imageW = 0;
    int imageH = 0;
    int toolbarHeight = 0;
    RECT canvasRect = {0, 0, 0, 0};

    std::vector<EditorButton> buttons;
    int hoveredId = 0;
};

float distanceBetween(const PointF &a, const PointF &b)
{
    const float dx = a.X - b.X;
    const float dy = a.Y - b.Y;
    return std::sqrt(dx * dx + dy * dy);
}

RectF normalizedRectF(const PointF &a, const PointF &b)
{
    const float left = std::min(a.X, b.X);
    const float top = std::min(a.Y, b.Y);
    return RectF(left, top, std::fabs(a.X - b.X), std::fabs(a.Y - b.Y));
}

PointF clientToImage(const EditorState *state, POINT point)
{
    float x = 0.0f;
    float y = 0.0f;
    if (state->imageScale > 0.0f) {
        x = (point.x - state->imageX) / state->imageScale;
        y = (point.y - state->imageY) / state->imageScale;
    }
    x = clampFloat(x, 0.0f, static_cast<float>(state->image.width));
    y = clampFloat(y, 0.0f, static_cast<float>(state->image.height));
    return PointF(x, y);
}

/** 文字光标位置（图像坐标，含输入法正在组的字），用于画布预览与候选窗定位。 */
PointF textCaretImagePos(Graphics &g, const EditorState *state)
{
    if (!state->editingText || state->editingIndex >= state->annotations.size())
        return PointF(0.0f, 0.0f);

    const Annotation &editing = state->annotations[state->editingIndex];
    Font font(uiFontFamily(), editing.fontSize,
              Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    std::wstring measure = editing.text;
    measure += state->composition;
    Gdiplus::REAL width = 0.0f;
    if (!measure.empty()) {
        RectF bounds;
        g.MeasureString(measure.c_str(), static_cast<INT>(measure.size()),
                        &font, PointF(0.0f, 0.0f), &bounds);
        width = bounds.Width;
    }
    return PointF(editing.textPos.X + width, editing.textPos.Y);
}

void drawAnnotation(Graphics &g, const Annotation &annotation)
{
    Pen pen(annotation.color, annotation.width);
    pen.SetLineJoin(Gdiplus::LineJoinRound);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);

    switch (annotation.tool) {
    case ToolRect:
        if (annotation.rect.Width > 0.0f && annotation.rect.Height > 0.0f)
            g.DrawRectangle(&pen, annotation.rect);
        break;
    case ToolEllipse:
        if (annotation.rect.Width > 0.0f && annotation.rect.Height > 0.0f)
            g.DrawEllipse(&pen, annotation.rect);
        break;
    case ToolArrow:
        if (annotation.points.size() >= 2) {
            const PointF from = annotation.points[0];
            const PointF to = annotation.points[1];
            g.DrawLine(&pen, from, to);
            const float dx = to.X - from.X;
            const float dy = to.Y - from.Y;
            const float length = std::sqrt(dx * dx + dy * dy);
            if (length > 1.0f) {
                const float ux = dx / length;
                const float uy = dy / length;
                const float head = std::max(12.0f, annotation.width * 4.0f);
                const PointF base(to.X - ux * head, to.Y - uy * head);
                const PointF left(base.X - uy * head * 0.5f,
                                  base.Y + ux * head * 0.5f);
                const PointF right(base.X + uy * head * 0.5f,
                                   base.Y - ux * head * 0.5f);
                PointF triangle[3] = {to, left, right};
                SolidBrush brush(annotation.color);
                g.FillPolygon(&brush, triangle, 3);
            }
        }
        break;
    case ToolPen:
        if (annotation.points.size() >= 2) {
            g.DrawLines(&pen, annotation.points.data(),
                        static_cast<INT>(annotation.points.size()));
        } else if (annotation.points.size() == 1) {
            g.DrawLine(&pen, annotation.points[0], annotation.points[0]);
        }
        break;
    case ToolText:
        if (!annotation.text.empty()) {
            Font font(uiFontFamily(), annotation.fontSize,
                      Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
            SolidBrush brush(annotation.color);
            g.DrawString(annotation.text.c_str(),
                         static_cast<INT>(annotation.text.size()),
                         &font, annotation.textPos, &brush);
        }
        break;
    }
}

bool annotationValid(const Annotation &annotation)
{
    switch (annotation.tool) {
    case ToolRect:
    case ToolEllipse:
        return annotation.rect.Width >= 2.0f && annotation.rect.Height >= 2.0f;
    case ToolArrow:
        return annotation.points.size() >= 2
               && distanceBetween(annotation.points[0], annotation.points[1]) >= 3.0f;
    case ToolPen:
        return annotation.points.size() >= 2;
    case ToolText:
        return !annotation.text.empty();
    }
    return false;
}

void layoutEditor(EditorState *state)
{
    RECT client;
    GetClientRect(state->hwnd, &client);
    const float ui = state->uiScale;
    state->toolbarHeight = static_cast<int>(56 * ui);
    const int margin = static_cast<int>(16 * ui);
    const int availableWidth = client.right - margin * 2;
    const int availableHeight = client.bottom - state->toolbarHeight - margin * 2;

    float fit = 1.0f;
    if (state->image.width > 0 && state->image.height > 0) {
        fit = std::min(1.0f,
                       std::min(static_cast<float>(availableWidth) / state->image.width,
                                static_cast<float>(availableHeight) / state->image.height));
        if (fit <= 0.0f)
            fit = 1.0f;
    }
    state->imageScale = fit;
    state->imageW = std::max(1, static_cast<int>(state->image.width * fit));
    state->imageH = std::max(1, static_cast<int>(state->image.height * fit));
    state->imageX = (client.right - state->imageW) / 2;
    state->imageY = state->toolbarHeight + margin
                    + std::max(0, (availableHeight - state->imageH) / 2);
    state->canvasRect.left = state->imageX;
    state->canvasRect.top = state->imageY;
    state->canvasRect.right = state->imageX + state->imageW;
    state->canvasRect.bottom = state->imageY + state->imageH;

    state->buttons.clear();
    int x = static_cast<int>(12 * ui);
    const int y = static_cast<int>(11 * ui);
    const int height = static_cast<int>(34 * ui);

    auto addButton = [&](int id, ButtonKind kind, const std::wstring &label, int width) {
        EditorButton button;
        button.id = id;
        button.kind = kind;
        button.label = label;
        button.rect.left = x;
        button.rect.top = y;
        button.rect.right = x + width;
        button.rect.bottom = y + height;
        state->buttons.push_back(button);
        x += width + static_cast<int>(6 * ui);
    };

    addButton(IdToolRect, ButtonTool, L"矩形", static_cast<int>(54 * ui));
    addButton(IdToolEllipse, ButtonTool, L"椭圆", static_cast<int>(54 * ui));
    addButton(IdToolArrow, ButtonTool, L"箭头", static_cast<int>(54 * ui));
    addButton(IdToolPen, ButtonTool, L"画笔", static_cast<int>(54 * ui));
    addButton(IdToolText, ButtonTool, L"文字", static_cast<int>(54 * ui));

    x += static_cast<int>(6 * ui);
    const Color colors[] = {
        Color(255, 230, 60, 60),
        Color(255, 255, 190, 0),
        Color(255, 60, 190, 90),
        Color(255, 60, 130, 240),
        Color(255, 255, 255, 255),
        Color(255, 30, 30, 30)
    };
    for (int i = 0; i < 6; ++i) {
        const int size = static_cast<int>(26 * ui);
        EditorButton button;
        button.id = IdColorBase + i;
        button.kind = ButtonColor;
        button.color = colors[i];
        button.rect.left = x;
        button.rect.top = y + (height - size) / 2;
        button.rect.right = x + size;
        button.rect.bottom = y + (height - size) / 2 + size;
        state->buttons.push_back(button);
        x += size + static_cast<int>(5 * ui);
    }

    x += static_cast<int>(8 * ui);
    for (int i = 0; i < 3; ++i) {
        const int size = static_cast<int>(30 * ui);
        EditorButton button;
        button.id = IdWidthBase + i;
        button.kind = ButtonWidth;
        button.rect.left = x;
        button.rect.top = y;
        button.rect.right = x + size;
        button.rect.bottom = y + height;
        state->buttons.push_back(button);
        x += size + static_cast<int>(5 * ui);
    }

    x += static_cast<int>(8 * ui);
    addButton(IdUndo, ButtonAction, L"撤销", static_cast<int>(54 * ui));
    addButton(IdSave, ButtonAction, L"保存", static_cast<int>(54 * ui));
    addButton(IdCopy, ButtonAction, L"复制", static_cast<int>(54 * ui));
    addButton(IdClose, ButtonAction, L"关闭", static_cast<int>(54 * ui));
}

EditorButton *hitEditorButton(EditorState *state, POINT point)
{
    for (size_t i = 0; i < state->buttons.size(); ++i) {
        if (PtInRect(&state->buttons[i].rect, point))
            return &state->buttons[i];
    }
    return nullptr;
}

float widthForButton(int id)
{
    if (id == IdWidthBase)
        return 2.0f;
    if (id == IdWidthBase + 1)
        return 4.0f;
    return 7.0f;
}

void paintEditorToolbar(Graphics &g, EditorState *state, int clientWidth)
{
    const float ui = state->uiScale;
    SolidBrush background(Color(255, 38, 39, 43));
    g.FillRectangle(&background, 0, 0, clientWidth, state->toolbarHeight);
    Pen line(Color(255, 58, 60, 66), 1.0f);
    const Gdiplus::REAL toolbarBottom =
        static_cast<Gdiplus::REAL>(state->toolbarHeight - 1);
    g.DrawLine(&line, 0.0f, toolbarBottom,
               static_cast<Gdiplus::REAL>(clientWidth), toolbarBottom);

    for (size_t i = 0; i < state->buttons.size(); ++i) {
        const EditorButton &button = state->buttons[i];
        const RectF rect = rectToRectF(button.rect);
        bool active = false;
        if (button.kind == ButtonTool)
            active = (button.id - IdToolRect == static_cast<int>(state->tool));
        else if (button.kind == ButtonColor)
            active = (state->color.GetValue() == button.color.GetValue());
        else if (button.kind == ButtonWidth)
            active = std::fabs(state->lineWidth - widthForButton(button.id)) < 0.01f;
        const bool hover = button.id == state->hoveredId;

        if (button.kind == ButtonColor) {
            SolidBrush brush(button.color);
            g.FillEllipse(&brush, rect);
            Pen ring(active ? Color(255, 42, 130, 218) : Color(255, 92, 94, 100),
                     active ? 3.0f * ui : 1.0f);
            g.DrawEllipse(&ring, rect);
        } else if (button.kind == ButtonWidth) {
            if (active || hover) {
                GraphicsPath path;
                addRoundRect(path, rect, 6.0f * ui);
                SolidBrush highlight(active ? Color(255, 42, 130, 218)
                                            : Color(255, 60, 62, 68));
                g.FillPath(&highlight, &path);
            }
            Pen pen(Color(255, 240, 240, 240), widthForButton(button.id));
            g.DrawLine(&pen, rect.X + 6 * ui, rect.Y + rect.Height / 2,
                       rect.GetRight() - 6 * ui, rect.Y + rect.Height / 2);
        } else {
            if (active || hover) {
                GraphicsPath path;
                addRoundRect(path, rect, 6.0f * ui);
                SolidBrush highlight(active ? Color(255, 42, 130, 218)
                                            : Color(255, 60, 62, 68));
                g.FillPath(&highlight, &path);
            }
            drawText(g, button.label, rect, 14.0f * ui, Color(255, 240, 240, 240));
        }
    }
}

void paintEditor(EditorState *state)
{
    PAINTSTRUCT paint;
    HDC hdc = BeginPaint(state->hwnd, &paint);
    RECT client;
    GetClientRect(state->hwnd, &client);
    const int width = client.right;
    const int height = client.bottom;

    HDC memory = CreateCompatibleDC(hdc);
    HBITMAP buffer = CreateCompatibleBitmap(hdc, width, height);
    HGDIOBJ old = SelectObject(memory, buffer);

    {
        Graphics g(memory);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

        SolidBrush background(Color(255, 32, 33, 36));
        g.FillRectangle(&background, 0, 0, width, height);

        if (state->base) {
            g.DrawImage(state->base.get(),
                        RectF(static_cast<Gdiplus::REAL>(state->imageX),
                              static_cast<Gdiplus::REAL>(state->imageY),
                              static_cast<Gdiplus::REAL>(state->imageW),
                              static_cast<Gdiplus::REAL>(state->imageH)));
            Pen border(Color(255, 70, 72, 78), 1.0f);
            g.DrawRectangle(&border, state->imageX, state->imageY,
                            state->imageW - 1, state->imageH - 1);

            GraphicsState saved = g.Save();
            g.TranslateTransform(static_cast<Gdiplus::REAL>(state->imageX),
                                 static_cast<Gdiplus::REAL>(state->imageY));
            g.ScaleTransform(state->imageScale, state->imageScale);
            for (size_t i = 0; i < state->annotations.size(); ++i)
                drawAnnotation(g, state->annotations[i]);
            if (state->drawing)
                drawAnnotation(g, state->current);

            if (state->editingText
                && state->editingIndex < state->annotations.size()) {
                const Annotation &editing = state->annotations[state->editingIndex];
                Font caretFont(uiFontFamily(), editing.fontSize,
                               Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);

                // 输入法组字过程：画在已提交文字之后并加下划线。
                if (!state->composition.empty()) {
                    Gdiplus::REAL compositionX = editing.textPos.X;
                    if (!editing.text.empty()) {
                        RectF bounds;
                        g.MeasureString(editing.text.c_str(),
                                        static_cast<INT>(editing.text.size()),
                                        &caretFont, PointF(0.0f, 0.0f), &bounds);
                        compositionX += bounds.Width;
                    }
                    SolidBrush compositionBrush(editing.color);
                    g.DrawString(state->composition.c_str(),
                                 static_cast<INT>(state->composition.size()),
                                 &caretFont, PointF(compositionX, editing.textPos.Y),
                                 &compositionBrush);
                    Gdiplus::REAL compositionWidth = 0.0f;
                    RectF compositionBounds;
                    g.MeasureString(state->composition.c_str(),
                                    static_cast<INT>(state->composition.size()),
                                    &caretFont, PointF(0.0f, 0.0f),
                                    &compositionBounds);
                    compositionWidth = compositionBounds.Width;
                    Gdiplus::REAL underlineY =
                        editing.textPos.Y + editing.fontSize * 1.1f;
                    Pen underline(editing.color,
                                  std::max(1.0f, editing.fontSize * 0.03f));
                    g.DrawLine(&underline, compositionX, underlineY,
                               compositionX + compositionWidth, underlineY);
                }

                const PointF caret = textCaretImagePos(g, state);
                if ((GetTickCount() / 500) % 2 == 0) {
                    Pen caretPen(editing.color,
                                 std::max(1.0f, editing.fontSize * 0.06f));
                    g.DrawLine(&caretPen, caret.X + 1.0f, caret.Y,
                               caret.X + 1.0f,
                               caret.Y + editing.fontSize * 1.15f);
                }
            }
            g.Restore(saved);
        }

        paintEditorToolbar(g, state, width);

        const DWORD now = GetTickCount();
        if (!state->status.empty()
            && static_cast<long>(state->statusUntil - now) > 0) {
            RectF toast(width / 2.0f - 170 * state->uiScale,
                        height - 62 * state->uiScale,
                        340 * state->uiScale, 38 * state->uiScale);
            GraphicsPath path;
            addRoundRect(path, toast, 8.0f * state->uiScale);
            SolidBrush toastBackground(Color(235, 20, 22, 26));
            g.FillPath(&toastBackground, &path);
            Pen toastBorder(Color(80, 255, 255, 255), 1.0f);
            g.DrawPath(&toastBorder, &path);
            drawText(g, state->status, toast, 14.0f * state->uiScale,
                     Color(255, 245, 245, 245));
        }
    }

    BitBlt(hdc, 0, 0, width, height, memory, 0, 0, SRCCOPY);
    SelectObject(memory, old);
    DeleteObject(buffer);
    DeleteDC(memory);
    EndPaint(state->hwnd, &paint);
}

std::unique_ptr<Bitmap> renderFinal(EditorState *state)
{
    std::unique_ptr<Bitmap> bitmap = bitmapFromImage(state->image);
    if (!bitmap)
        return std::unique_ptr<Bitmap>();

    Graphics g(bitmap.get());
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
    for (size_t i = 0; i < state->annotations.size(); ++i)
        drawAnnotation(g, state->annotations[i]);
    return bitmap;
}

void showStatus(EditorState *state, const std::wstring &text)
{
    state->status = text;
    state->statusUntil = GetTickCount() + 2500;
    InvalidateRect(state->hwnd, nullptr, FALSE);
}

void saveEditor(EditorState *state)
{
    std::unique_ptr<Bitmap> bitmap = renderFinal(state);
    if (!bitmap) {
        showStatus(state, L"保存失败：无法生成图片");
        return;
    }

    const std::wstring defaultPath = defaultSavePath();
    wchar_t file[MAX_PATH];
    ZeroMemory(file, sizeof(file));
    const size_t copyLength = std::min(defaultPath.size(), static_cast<size_t>(MAX_PATH - 1));
    std::copy(defaultPath.begin(), defaultPath.begin() + copyLength, file);

    OPENFILENAMEW dialog;
    ZeroMemory(&dialog, sizeof(dialog));
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = state->hwnd;
    dialog.lpstrFilter =
        L"PNG 图片 (*.png)\0*.png\0"
        L"JPEG 图片 (*.jpg;*.jpeg)\0*.jpg;*.jpeg\0"
        L"BMP 图片 (*.bmp)\0*.bmp\0"
        L"所有文件 (*.*)\0*.*\0\0";
    dialog.lpstrFile = file;
    dialog.nMaxFile = MAX_PATH;
    dialog.lpstrDefExt = L"png";
    dialog.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST
                   | OFN_EXPLORER | OFN_NOCHANGEDIR;

    if (!GetSaveFileNameW(&dialog))
        return;

    const std::wstring path = file;
    if (!saveBitmapToFile(bitmap.get(), path)) {
        MessageBoxW(state->hwnd, L"无法保存图片，请检查路径和写入权限。",
                    L"Listery 截图", MB_OK | MB_ICONWARNING);
        showStatus(state, L"保存失败");
        return;
    }

    const size_t slash = path.find_last_of(L"\\/");
    const std::wstring name = slash == std::wstring::npos ? path : path.substr(slash + 1);
    showStatus(state, L"已保存：" + name);
}

void copyEditor(EditorState *state)
{
    std::unique_ptr<Bitmap> bitmap = renderFinal(state);
    if (!bitmap || !copyBitmapToClipboard(bitmap.get())) {
        showStatus(state, L"复制失败：剪贴板被占用");
        return;
    }
    showStatus(state, L"已复制到剪贴板");
}

// 结束画布上的文字输入。keep 为 false 或内容为空时丢弃该条标注。
void finishTextEdit(EditorState *state, bool keep)
{
    if (!state->editingText)
        return;
    state->editingText = false;
    if (state->composing) {
        // 组字中途结束输入：取消输入法里的组合状态，避免下次输入接着上一次的拼音。
        HIMC imc = ImmGetContext(state->hwnd);
        if (imc != nullptr) {
            ImmNotifyIME(imc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
            ImmReleaseContext(state->hwnd, imc);
        }
    }
    state->composing = false;
    state->composition.clear();
    if (state->editingIndex < state->annotations.size()) {
        const bool drop = !keep
                          || state->annotations[state->editingIndex].text.empty();
        if (drop) {
            state->annotations.erase(
                state->annotations.begin()
                + static_cast<std::vector<Annotation>::difference_type>(
                    state->editingIndex));
        }
    }
    state->editingIndex = 0;
}

void pasteIntoTextEdit(EditorState *state)
{
    if (!state->editingText || state->editingIndex >= state->annotations.size())
        return;
    if (!OpenClipboard(state->hwnd))
        return;
    std::wstring pasted;
    HANDLE data = GetClipboardData(CF_UNICODETEXT);
    if (data != nullptr) {
        const wchar_t *text = static_cast<const wchar_t *>(GlobalLock(data));
        if (text != nullptr) {
            for (const wchar_t *p = text; *p != L'\0'; ++p) {
                if (*p != L'\r' && *p != L'\n')
                    pasted.push_back(*p);
            }
            GlobalUnlock(data);
        }
    }
    CloseClipboard();
    if (pasted.empty())
        return;
    state->annotations[state->editingIndex].text += pasted;
    InvalidateRect(state->hwnd, nullptr, FALSE);
}

/** 把输入法候选窗定位到画布上的文字光标处。 */
void positionCompositionWindow(HWND hwnd, const EditorState *state)
{
    HIMC imc = ImmGetContext(hwnd);
    if (imc == nullptr)
        return;

    HDC dc = GetDC(hwnd);
    if (dc != nullptr) {
        Graphics g(dc);
        const PointF caret = textCaretImagePos(g, state);
        POINT point = {
            state->imageX + static_cast<LONG>(caret.X * state->imageScale),
            state->imageY + static_cast<LONG>(caret.Y * state->imageScale)
        };
        ClientToScreen(hwnd, &point);
        COMPOSITIONFORM form = {};
        form.dwStyle = CFS_POINT;
        form.ptCurrentPos = point;
        ImmSetCompositionWindow(imc, &form);
        ReleaseDC(hwnd, dc);
    }
    ImmReleaseContext(hwnd, imc);
}

LRESULT CALLBACK editorProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    EditorState *state = reinterpret_cast<EditorState *>(
        GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (message) {
    case WM_NCCREATE: {
        CREATESTRUCTW *create = reinterpret_cast<CREATESTRUCTW *>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                          reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        return TRUE;
    }
    case WM_CREATE:
        if (state != nullptr)
            layoutEditor(state);
        SetTimer(hwnd, 1, 200, nullptr);
        return 0;
    case WM_SIZE:
        if (state != nullptr) {
            layoutEditor(state);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_NCHITTEST: {
        // 无标题栏窗口：工具栏空白处及画布外的深色区域都可拖动窗口；
        // 按钮和画布仍按客户区处理，不影响点击标注。
        if (state == nullptr)
            break;
        POINT point = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        ScreenToClient(hwnd, &point);
        if (!PtInRect(&state->canvasRect, point)
            && hitEditorButton(state, point) == nullptr)
            return HTCAPTION;
        break;
    }
    case WM_NCLBUTTONDBLCLK:
        if (wParam == HTCAPTION) {
            ShowWindow(hwnd, IsZoomed(hwnd) ? SW_RESTORE : SW_MAXIMIZE);
            return 0;
        }
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        if (state != nullptr)
            paintEditor(state);
        return 0;
    case WM_MOUSEMOVE: {
        if (state == nullptr)
            break;
        POINT point = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        EditorButton *button = hitEditorButton(state, point);
        const int hovered = button != nullptr ? button->id : 0;
        if (hovered != state->hoveredId) {
            state->hoveredId = hovered;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        if (!state->drawing)
            return 0;

        const PointF imagePoint = clientToImage(state, point);
        switch (state->tool) {
        case ToolRect:
        case ToolEllipse: {
            const PointF start = clientToImage(state, state->dragStart);
            state->current.rect = normalizedRectF(start, imagePoint);
            break;
        }
        case ToolArrow:
            if (state->current.points.size() >= 2)
                state->current.points[1] = imagePoint;
            else
                state->current.points.push_back(imagePoint);
            break;
        case ToolPen:
            if (state->current.points.empty()
                || distanceBetween(state->current.points.back(), imagePoint) >= 1.5f) {
                state->current.points.push_back(imagePoint);
            }
            break;
        case ToolText:
            break;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_LBUTTONDOWN: {
        if (state == nullptr)
            break;
        SetFocus(hwnd);
        finishTextEdit(state, true);
        POINT point = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        EditorButton *button = hitEditorButton(state, point);
        if (button != nullptr) {
            if (button->kind == ButtonTool) {
                state->tool = static_cast<Tool>(button->id - IdToolRect);
            } else if (button->kind == ButtonColor) {
                state->color = button->color;
            } else if (button->kind == ButtonWidth) {
                state->lineWidth = widthForButton(button->id);
            } else if (button->id == IdUndo) {
                if (!state->annotations.empty())
                    state->annotations.pop_back();
            } else if (button->id == IdSave) {
                saveEditor(state);
            } else if (button->id == IdCopy) {
                copyEditor(state);
            } else if (button->id == IdClose) {
                DestroyWindow(hwnd);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        if (!PtInRect(&state->canvasRect, point))
            return 0;

        const PointF imagePoint = clientToImage(state, point);
        if (state->tool == ToolText) {
            Annotation annotation;
            annotation.tool = ToolText;
            annotation.color = state->color;
            annotation.width = state->lineWidth;
            annotation.textPos = imagePoint;
            annotation.fontSize =
                std::max(16.0f, static_cast<float>(state->image.width) * 0.018f);
            state->annotations.push_back(annotation);
            state->editingText = true;
            state->editingIndex = state->annotations.size() - 1;
            showStatus(state, L"直接输入文字：回车确认，Esc 取消，Ctrl+V 粘贴");
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        state->drawing = true;
        state->dragStart = point;
        state->current = Annotation();
        state->current.tool = state->tool;
        state->current.color = state->color;
        state->current.width = state->lineWidth;
        state->current.rect = RectF(imagePoint.X, imagePoint.Y, 0, 0);
        if (state->tool == ToolArrow || state->tool == ToolPen)
            state->current.points.push_back(imagePoint);
        SetCapture(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_LBUTTONUP:
        if (state != nullptr && state->drawing) {
            state->drawing = false;
            ReleaseCapture();
            if (annotationValid(state->current))
                state->annotations.push_back(state->current);
            state->current = Annotation();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_IME_SETCONTEXT:
        // 组字串由画布自己绘制，隐藏输入法自带的组合窗口，只保留候选窗。
        if (wParam == TRUE && state != nullptr && state->editingText)
            lParam &= ~static_cast<LPARAM>(ISC_SHOWUICOMPOSITIONWINDOW);
        break;
    case WM_IME_STARTCOMPOSITION:
        if (state != nullptr && state->editingText) {
            state->composing = true;
            state->composition.clear();
            positionCompositionWindow(hwnd, state);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        break; // 交给 DefWindowProc 创建默认组合窗口
    case WM_IME_COMPOSITION: {
        if (state != nullptr && state->editingText && (lParam & GCS_COMPSTR)) {
            HIMC imc = ImmGetContext(hwnd);
            if (imc != nullptr) {
                const int bytes = ImmGetCompositionStringW(
                    imc, GCS_COMPSTR, nullptr, 0);
                const int unit = static_cast<int>(sizeof(wchar_t));
                if (bytes > 0 && bytes % unit == 0) {
                    std::vector<wchar_t> buffer(
                        static_cast<size_t>(bytes / unit) + 1, L'\0');
                    ImmGetCompositionStringW(imc, GCS_COMPSTR, buffer.data(),
                                             static_cast<DWORD>(bytes));
                    state->composition.assign(buffer.data());
                } else {
                    state->composition.clear();
                }
                ImmReleaseContext(hwnd, imc);
            }
            positionCompositionWindow(hwnd, state);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        break; // 仍交给 DefWindowProc，让提交的文字转成 WM_CHAR
    }
    case WM_IME_ENDCOMPOSITION:
        if (state != nullptr) {
            state->composing = false;
            state->composition.clear();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        break;
    case WM_CHAR: {
        if (state == nullptr || !state->editingText
            || state->editingIndex >= state->annotations.size()) {
            return 0;
        }
        const wchar_t ch = static_cast<wchar_t>(wParam);
        if (ch < 32 || ch == 127)
            return 0;
        if (state->composing && ch == L' ')
            return 0; // 组字时空格用于选字，不当作正文
        state->annotations[state->editingIndex].text.push_back(ch);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_KEYDOWN: {
        if (state == nullptr)
            break;
        if (state->editingText) {
            if (state->composing) {
                // 组字期间把按键交给输入法（选字、方向键、退格等）。
                break;
            }
            const bool ctrlEditing = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            if (ctrlEditing && wParam == 'V') {
                pasteIntoTextEdit(state);
                return 0;
            }
            switch (wParam) {
            case VK_BACK:
                if (state->editingIndex < state->annotations.size()) {
                    std::wstring &text =
                        state->annotations[state->editingIndex].text;
                    if (!text.empty())
                        text.pop_back();
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            case VK_RETURN:
                finishTextEdit(state, true);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            case VK_ESCAPE:
                finishTextEdit(state, false);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            default:
                return 0;
            }
        }
        const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (ctrl) {
            if (wParam == 'Z') {
                if (!state->annotations.empty())
                    state->annotations.pop_back();
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (wParam == 'C') {
                copyEditor(state);
                return 0;
            }
            if (wParam == 'S') {
                saveEditor(state);
                return 0;
            }
        }
        switch (wParam) {
        case VK_ESCAPE:
            DestroyWindow(hwnd);
            return 0;
        case 'R':
            state->tool = ToolRect;
            break;
        case 'E':
            state->tool = ToolEllipse;
            break;
        case 'A':
            state->tool = ToolArrow;
            break;
        case 'P':
            state->tool = ToolPen;
            break;
        case 'T':
            state->tool = ToolText;
            break;
        default:
            return 0;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_SETCURSOR: {
        if (LOWORD(lParam) == HTCLIENT && state != nullptr) {
            POINT point;
            GetCursorPos(&point);
            ScreenToClient(hwnd, &point);
            if (hitEditorButton(state, point) != nullptr) {
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            } else if (PtInRect(&state->canvasRect, point)) {
                SetCursor(LoadCursorW(nullptr, IDC_CROSS));
            } else {
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            }
            return TRUE;
        }
        break;
    }
    case WM_TIMER:
        if (state != nullptr) {
            bool repaint = state->editingText;
            if (!state->status.empty()) {
                const DWORD now = GetTickCount();
                if (static_cast<long>(state->statusUntil - now) <= 0) {
                    state->status.clear();
                    repaint = true;
                }
            }
            if (repaint)
                InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_KILLFOCUS:
        if (state != nullptr)
            finishTextEdit(state, true);
        return 0;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        if (state != nullptr) {
            state->closed = true;
            if (state->drawing) {
                state->drawing = false;
                ReleaseCapture();
            }
        }
        KillTimer(hwnd, 1);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

bool showEditor(CapturedImage image)
{
    if (!image.valid())
        return false;
    if (!ensureWindowClass(kEditorClass, editorProc))
        return false;

    EditorState state;
    state.image = std::move(image);
    state.base = bitmapFromImage(state.image);
    if (!state.base)
        return false;
    state.uiScale = dpiScale(nullptr);

    RECT work;
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) {
        work.left = 0;
        work.top = 0;
        work.right = GetSystemMetrics(SM_CXSCREEN);
        work.bottom = GetSystemMetrics(SM_CYSCREEN);
    }
    const int workWidth = work.right - work.left;
    const int workHeight = work.bottom - work.top;
    if (workWidth <= 0 || workHeight <= 0)
        return false;

    // 小屏 / 高缩放时按比例缩小工具栏，避免按钮跑出窗口。
    state.uiScale = std::min(state.uiScale, static_cast<float>(workWidth) / 860.0f);
    state.uiScale = std::max(state.uiScale, 0.75f);

    const int margin = static_cast<int>(16 * state.uiScale);
    const int toolbarHeight = static_cast<int>(56 * state.uiScale);
    const int maxImageWidth = workWidth - margin * 2;
    const int maxImageHeight = workHeight - toolbarHeight - margin * 2;
    float fit = 1.0f;
    if (state.image.width > 0 && state.image.height > 0) {
        fit = std::min(1.0f,
                       std::min(static_cast<float>(maxImageWidth) / state.image.width,
                                static_cast<float>(maxImageHeight) / state.image.height));
        if (fit <= 0.0f)
            fit = 1.0f;
    }
    const int displayWidth = std::max(1, static_cast<int>(state.image.width * fit));
    const int displayHeight = std::max(1, static_cast<int>(state.image.height * fit));
    int clientWidth = std::max(displayWidth + margin * 2,
                               static_cast<int>(860 * state.uiScale));
    clientWidth = std::min(clientWidth, workWidth);
    int clientHeight = toolbarHeight + displayHeight + margin * 2;
    clientHeight = std::min(clientHeight, workHeight);

    // 无系统标题栏：去掉 WS_CAPTION/WS_SYSMENU/WS_MINIMIZEBOX，
    // 工具栏空白处可拖动（见 editorProc 的 WM_NCHITTEST），Esc / 「关闭」按钮退出。
    const DWORD style = WS_POPUP | WS_BORDER;
    const DWORD exStyle = WS_EX_TOPMOST;
    RECT windowRect = {0, 0, clientWidth, clientHeight};
    AdjustWindowRectEx(&windowRect, style, FALSE, exStyle);
    const int windowWidth = windowRect.right - windowRect.left;
    const int windowHeight = windowRect.bottom - windowRect.top;
    const int x = work.left + (workWidth - windowWidth) / 2;
    const int y = work.top + (workHeight - windowHeight) / 2;

    HWND hwnd = CreateWindowExW(exStyle, kEditorClass, L"截图编辑 - Listery",
                                style, x, y, windowWidth, windowHeight,
                                nullptr, nullptr, g_instance, &state);
    if (hwnd == nullptr)
        return false;

    state.hwnd = hwnd;
    activateWindow(hwnd);
    UpdateWindow(hwnd);

    while (!state.closed) {
        MSG message;
        if (!GetMessageW(&message, nullptr, 0, 0))
            break;
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    if (IsWindow(hwnd))
        DestroyWindow(hwnd);
    return true;
}

int runScreenshot()
{
    Capture capture = captureDesktop();
    if (!capture.image.valid()) {
        MessageBoxW(nullptr, L"无法截取屏幕，请确认当前会话允许屏幕捕获。",
                    L"Listery 截图", MB_OK | MB_ICONWARNING);
        return 0;
    }

    CapturedImage selected;
    if (!showOverlay(std::move(capture), &selected))
        return 0;

    if (!showEditor(std::move(selected))) {
        MessageBoxW(nullptr, L"无法打开截图编辑器。",
                    L"Listery 截图", MB_OK | MB_ICONWARNING);
    }
    return 0;
}

// ===========================================================================
// 插件 ABI
// ===========================================================================

int pluginInit(const ListeryHostV1 *host)
{
    if (host == nullptr || host->apiVersion < LISTERY_PLUGIN_API_VERSION)
        return 1;

    Gdiplus::GdiplusStartupInput input;
    if (Gdiplus::GdiplusStartup(&g_gdiplusToken, &input, nullptr) != Gdiplus::Ok) {
        g_gdiplusToken = 0;
        return 2;
    }
    g_host = host;
    return 0;
}

void pluginShutdown()
{
    g_host = nullptr;
    releaseFontFamily();
    if (g_gdiplusToken != 0) {
        Gdiplus::GdiplusShutdown(g_gdiplusToken);
        g_gdiplusToken = 0;
    }
}

int pluginBeginQuery(unsigned long long requestId, const char *query, int maxResults)
{
    (void)query;
    (void)maxResults;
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

void pluginCancelQuery(unsigned long long requestId)
{
    (void)requestId;
}

int pluginActivate()
{
    if (g_host == nullptr)
        return 1;
    if (g_active)
        return 0; // 已经有一个截图界面在运行
    g_active = true;
    const int result = runScreenshot();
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
    nullptr,
    nullptr,
    pluginActivate
};

} // namespace

extern "C" LISTERY_PLUGIN_EXPORT const ListeryPluginV1 *LISTERY_PLUGIN_CALL
listery_plugin_v1(void)
{
    return &kPlugin;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_instance = instance;
        DisableThreadLibraryCalls(instance);
    }
    return TRUE;
}
