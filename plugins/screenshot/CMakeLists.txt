# 截图插件 / Screenshot plugin（跨平台 Windows / Linux / macOS）
#
# 纯 Win32 + GDI+ 的实现已改为 Qt Widgets / Qt Gui 实现：
# UI、绘图、剪贴板与文件保存全部用 Qt，宿主本身已经链接 Qt，
# 因此不需要 GDI+、comdlg32 等 Windows 专属库。
# 平台辅助（窗口矩形查询）在 platform_window.cpp 中按平台条件编译。

find_package(Qt${QT_VERSION_MAJOR} QUIET COMPONENTS Gui)

# Qt6 头文件要求 C++17；Qt5 保持 C++14（兼容 XP / MinGW 工具链）。
if(QT_VERSION_MAJOR EQUAL 6)
    set(LISTERY_SCREENSHOT_CXX_STANDARD 17)
else()
    set(LISTERY_SCREENSHOT_CXX_STANDARD 14)
endif()

set(LISTERY_SCREENSHOT_SOURCES
    screenshot.cpp
    capture.cpp
    selection_overlay.cpp
    annotation_editor.cpp
    platform_window.cpp
)

# 头文件也加入 target sources，确保 CMAKE_AUTOMOC 扫描到 Q_OBJECT 类。
set(LISTERY_SCREENSHOT_HEADERS
    capture.h
    selection_overlay.h
    annotation_editor.h
    platform_window.h
)

add_library(listery_screenshot MODULE
    ${LISTERY_SCREENSHOT_SOURCES}
    ${LISTERY_SCREENSHOT_HEADERS}
)

set_target_properties(listery_screenshot PROPERTIES
    OUTPUT_NAME "screenshot"
    CXX_STANDARD ${LISTERY_SCREENSHOT_CXX_STANDARD}
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/plugins"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/plugins"
)

# 输出文件名：Windows screenshot.dll（无 lib 前缀）；Linux libscreenshot.so；
# macOS CMake 默认给 MODULE 用 .so 后缀，这里显式改成 .dylib。
if(WIN32)
    set_target_properties(listery_screenshot PROPERTIES PREFIX "" SUFFIX ".dll")
elseif(APPLE)
    set_target_properties(listery_screenshot PROPERTIES SUFFIX ".dylib")
endif()

target_include_directories(listery_screenshot PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../sdk"
)

target_link_libraries(listery_screenshot PRIVATE
    Qt${QT_VERSION_MAJOR}::Widgets
    Qt${QT_VERSION_MAJOR}::Gui
)

# 只为窗口矩形辅助链接必要的平台库：
#  - Linux：X11（仅在 X11 可用时编译 X11 分支；Wayland 运行时返回空矩形）
#  - macOS：ApplicationServices（CoreGraphics 窗口列表）
#  - Windows：dwmapi 在运行时用 QLibrary 解析，无需额外链接库。
if(UNIX AND NOT APPLE)
    find_package(X11 QUIET)
    if(X11_FOUND)
        target_compile_definitions(listery_screenshot PRIVATE LISTERY_HAVE_X11=1)
        target_include_directories(listery_screenshot PRIVATE ${X11_INCLUDE_DIR})
        target_link_libraries(listery_screenshot PRIVATE ${X11_LIBRARIES})
    else()
        message(STATUS "未找到 X11：截图插件的窗口模式将不可用，桌面/区域模式仍可用")
    endif()
elseif(APPLE)
    find_library(LISTERY_SCREENSHOT_APP_SERVICES ApplicationServices REQUIRED)
    target_link_libraries(listery_screenshot PRIVATE ${LISTERY_SCREENSHOT_APP_SERVICES})
endif()

if(MSVC)
    target_compile_options(listery_screenshot PRIVATE /utf-8 /W3)
else()
    target_compile_options(listery_screenshot PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
