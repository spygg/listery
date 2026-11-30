# 截图插件 / Screenshot plugin（仅 Windows）
#
# 纯 Win32 + GDI+，不依赖 Qt：截图选择、标注编辑器、剪贴板与 PNG/JPEG/BMP 保存
# 都在插件内部完成。宿主只负责热键与 activate() 调用。

add_library(listery_screenshot MODULE screenshot.cpp)

set_target_properties(listery_screenshot PROPERTIES
    OUTPUT_NAME "screenshot"
    CXX_STANDARD 14
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/plugins"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/plugins"
)

if(WIN32)
    set_target_properties(listery_screenshot PROPERTIES PREFIX "" SUFFIX ".dll")
endif()

target_include_directories(listery_screenshot PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../sdk"
)

target_compile_definitions(listery_screenshot PRIVATE
    _WIN32_WINNT=0x0501
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

target_link_libraries(listery_screenshot PRIVATE
    gdiplus
    gdi32
    user32
    shell32
    comdlg32
    ole32
    imm32
)

if(MSVC)
    target_compile_options(listery_screenshot PRIVATE /utf-8 /W3)
else()
    target_compile_options(listery_screenshot PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
