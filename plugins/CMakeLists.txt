# Listery 插件 / Plugins
#
# 四个内置插件在 Windows / Linux / macOS 上都会构建：
#   - translator / french / filesearch 是零依赖 MODULE 库（C++ 标准库 + 宿主回调），
#     同一份源码可在 Qt 5.7(XP)、Qt 5.15、Qt 6 上加载；
#   - screenshot 用 Qt Widgets 实现跨平台抓屏与标注编辑器（宿主已带 Qt），
#     因此它与宿主使用同一套 Qt 工具链构建。
add_subdirectory(translator)
add_subdirectory(french)
add_subdirectory(filesearch)
add_subdirectory(screenshot)
