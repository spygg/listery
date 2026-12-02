# Listery 插件开发指南

Listery 的插件是**普通动态库**，接口是**纯 C 的 ABI**：不传 C++ 对象、不依赖 Qt、不需要 OpenSSL。
因此同一份插件二进制可以在 Qt 5.7（Windows XP 版）、Qt 5.15、Qt 6 的 Listery 上加载。
> 例外：内置的截图插件用 Qt Widgets 实现跨平台 UI（`activate()` 直接激活），与宿主使用同一套 Qt 构建；第三方插件仍推荐保持零依赖。

- 接口头：[`sdk/listery_plugin_api.h`](../sdk/listery_plugin_api.h)
- 参考实现：[`plugins/translator/`](../plugins/translator/)（英汉翻译，约 400 行，零依赖）
- 英文版：[PLUGINS_EN.md](PLUGINS_EN.md)

## 30 秒上手

1. 复制 `sdk/listery_plugin_api.h` 到你的工程；
2. 实现 `ListeryPluginV1` 并导出 `listery_plugin_v1`；
3. 编译成动态库，文件名随意（如 `translator.dll`），放进 Listery 的 `plugins/` 目录；
4. 重启 Listery —— 插件出现在「设置 → 插件管理…」对话框里，热键与启用状态会自动写进 `settings.ini`。

## 目录与加载规则

| 项目 | 规则 |
| --- | --- |
| 插件目录 | 可执行文件同目录下的 `plugins/`（便携版就是解压目录；安装版是安装目录） |
| 识别后缀 | Windows `*.dll`、Linux `*.so`、macOS `*.dylib`（也接受 `*.so`） |
| 入口符号 | `listery_plugin_v1`（C 链接，返回 `const ListeryPluginV1 *`） |
| 版本校验 | 宿主接受 `apiVersion` 1、2 或 3：1.x 老插件照常加载，2 版新增表头排序回调，3 版新增直接激活回调 `activate`；超出范围拒绝加载并在设置页显示原因 |
| 重复 id | 后加载的同 id 插件会被跳过 |
| 卸载 | 插件在进程生命周期内常驻，不支持热卸载；「禁用」只是不再调用它 |

## 接口

```c
typedef struct ListeryPluginV1 {
    int apiVersion;
    const char *id;             // 稳定标识，用于保存启用状态与热键，如 com.example.foo
    const char *name;           // 显示名
    const char *version;        // 版本字符串
    const char *description;    // 一句话说明
    const char *defaultHotkey;  // 默认全局热键，如 "Alt+E"；留空表示不占热键

    int  (*init)(const ListeryHostV1 *host);            // 返回 0 成功
    void (*shutdown)(void);
    int  (*beginQuery)(unsigned long long requestId, const char *query, int maxResults);
    void (*cancelQuery)(unsigned long long requestId);
    int  (*configure)(void *nativeParentWindow);        // 可选，可填 NULL
    int  (*setResultSort)(const char *columnKey, int ascending);  // API 2 可选，可填 NULL
    int  (*activate)(void);                             // API 3 可选，可填 NULL，见下节
} ListeryPluginV1;
```

宿主能力表（插件在 `init()` 里保存指针，之后一直有效）：

```c
typedef struct ListeryHostV1 {
    int  apiVersion;
    void *context;                       // 调用下面每个函数时原样传回
    void (*addResult)(void *context, unsigned long long requestId,
                      const char *title, const char *subtitle,
                      const char *badge, const char *action);
    void (*finish)(void *context, unsigned long long requestId, const char *errorMessage);
    void (*log)(void *context, int level, const char *message);
    int  (*httpGet)(void *context, const char *url, const char *headers,
                    ListeryHttpCallback callback, void *userData, int timeoutMs);
    /* 可选扩展：列视图，老宿主没有这两个字段，见下节 */
    void (*setResultColumns)(void *context, unsigned long long requestId,
                             const char *spec);
    void (*addResultRow)(void *context, unsigned long long requestId,
                         const char *title, const char *subtitle,
                         const char *badge, const char *action, const char *cells);
} ListeryHostV1;
```

#### 可选扩展：列视图（Everything 风格）

宿主自 1.7.x 起支持把插件结果画成带表头的多列表格。能力表末尾追加了两个函数指针，
**老宿主编译时结构体较短，这两个字段不存在**，所以使用前必须先判空：

```c
if (g_host->setResultColumns && g_host->addResultRow) {
    g_host->setResultColumns(g_host->context, requestId,
        "名称:0:l\x1F路径:0:l\x1F大小:92:r\x1F修改日期:140:l");
    g_host->addResultRow(g_host->context, requestId, title, subtitle, badge, action,
        "报告.docx\x1FC:\\Docs\\报告.docx\x1F24.6 KB\x1F2026-11-09 14:22");
} else {
    g_host->addResult(...);   /* 老宿主：经典两行样式 */
}
```

- `spec` / `cells` 都用 ASCII `\x1F`（US）分隔；列定义每列是 `标题:宽度:对齐[:排序键[:asc|desc]]`，
  宽度 `0` 表示弹性列（平分剩余宽度），对齐 `l` / `r`；
- 第 4 段 `排序键` 让该列表头可点击，第 5 段 `asc` / `desc` 表示当前排序方向（宿主据此画三角）；
  只写 3 段的老插件列保持只读；
- 宿主点击表头后调用插件 `setResultSort(columnKey, ascending)`：`ascending` 为 1 升序、0 降序，
  返回 0 表示接受。插件应记住这次选择（文件搜索插件写进 `filesearch.ini` 的
  `sort_mode` / `sort_desc`，跨查询、跨重启保留）；返回非 0 或未实现时宿主不改箭头、不重查；
- `cells` 必须与列定义等长，顺序一致；不声明 `setResultColumns` 的查询走经典两行样式；
- `addResultRow` 的 `title` / `subtitle` / `badge` / `action` 语义与 `addResult` 完全相同，
  `subtitle` 在列视图下作为 tooltip 使用；
- 插件可以同时保留两条路径：老宿主自动降级，不需要改配置。


### 一次查询的时序

```
用户输入 → 宿主调用 beginQuery(requestId, query, maxResults)
           插件可以立刻返回结果，也可以先返回 0、稍后异步提交
异步完成 → addResult(...) 提交 0~N 行 → finish(requestId, NULL)
输入变了 / 面板关了 → cancelQuery(requestId)   （插件可忽略，但应尽快停止网络动作）
```

约定（务必遵守）：

- `query` 只在 `beginQuery` 调用期间有效，需要留存请自己拷贝；
- **每次请求必须调用一次 `finish`**（正常结束传 `NULL`，出错传错误信息），否则界面不会刷新；
- `addResult` / `finish` 可以从任意线程调用，宿主内部加锁并通过队列切回 GUI 线程；
- 连续输入时旧的 `requestId` 结果会被丢弃，插件不需要自己排序；
- `title` 建议控制在 120 字符内（UI 会截断显示）。

### action 协议

`addResult` 的 `action` 决定回车 / 双击这一行时做什么：

| 写法 | 行为 |
| --- | --- |
| `copy:文本` | 复制到剪贴板，并弹一条托盘提示 |
| `copyfile:完整路径` | 把文件本身复制到剪贴板（可在资源管理器直接粘贴） |
| `url:https://...` | 用系统默认浏览器打开 |
| `run:完整路径` | 用系统默认方式打开该路径 |
| `open:完整路径` | 在文件管理器里定位该文件 |
| `plugin:插件id` | 激活另一个插件（相当于按它的热键 / 点托盘菜单） |
| 空 / NULL | 只收起面板，不执行动作 |

> 对 `run:` / `open:` 的行，面板右键菜单会自动提供「打开所在目录」「复制」「复制路径到剪贴板」。

`badge` 是行首徽标，1~2 个字符最合适（翻译插件用「译」）。

### 网络请求

插件**不要**自己引 OpenSSL / libcurl：用宿主的 `httpGet`。

```c
static void onHttp(void *userData, int status, const char *body,
                   unsigned int size, const char *error) {
    /* 在宿主的网络线程（通常是主线程）回调，别在这里阻塞 */
}

g_host->httpGet(g_host->context, url,
                "User-Agent: my-plugin/1.0\nAccept: application/json",
                onHttp, userData, 6000);
```

- `headers` 用 `\n` 分隔多行，可传 `NULL`；
- `timeoutMs <= 0` 用宿主默认（8 秒）；超时会以 `error = "请求超时"` 回调；
- 优先用明文 HTTP 的公开接口（翻译插件就这么做），可以避免目标机缺 TLS 运行库。

### 全局热键

- 写法：`Alt+E`、`Ctrl+Shift+F1`；修饰键支持 `Ctrl/Control`、`Alt/Option`、`Shift`、`Meta/Win/Cmd/Command/Super`；
- 主键支持 `A–Z`、`0–9`、`F1–F12`、`Space`、`Enter`、`Tab`、`Esc`、`Home`、`End`、`Insert`、`Del`；
- 修饰键**严格匹配**：登记 `Alt+E` 后，`Ctrl+Alt+E` 不会触发；
- 用户可在「设置 → 插件管理…」里改热键或清空（清空后只能从托盘的「插件」子菜单进入）。

### 直接激活：activate（API 3）

截图、录屏这类工具不需要查询面板。插件在描述符末尾提供 `activate` 后，宿主在命中插件热键
或点击托盘「插件」菜单时会**先隐藏搜索面板**，再直接调用它（GUI 线程）：

```c
static int pluginActivate(void)
{
    /* 在这里运行自己的模态界面，返回 0 表示已处理 */
    return 0;
}

static const ListeryPluginV1 kPlugin = {
    LISTERY_PLUGIN_API_VERSION,
    /* … */
    pluginActivate   /* 返回非 0 时宿主回退到普通查询会话 */
};
```

- 老宿主（`apiVersion < 3`）不会读取这个字段，插件仍可正常加载；
- 宿主会跳过自己的窗口，插件抓屏时不必额外过滤；
- 插件也可以在自己的查询结果里用 `plugin:<id>` 动作跳到另一个插件。

## 最小插件

```cpp
#include "listery_plugin_api.h"
#include <string>

static const ListeryHostV1 *g_host = nullptr;

static int pluginInit(const ListeryHostV1 *host)
{
    if (host == nullptr || host->apiVersion < LISTERY_PLUGIN_API_VERSION)
        return 1;
    g_host = host;
    return 0;
}

static void pluginShutdown() { g_host = nullptr; }

static int pluginBeginQuery(unsigned long long requestId, const char *query, int)
{
    if (g_host == nullptr)
        return 1;
    const std::string echo = std::string("你说的是：") + (query ? query : "");
    g_host->addResult(g_host->context, requestId, echo.c_str(),
                      "示例插件", "例", ("copy:" + echo).c_str());
    g_host->finish(g_host->context, requestId, nullptr);
    return 0;
}

static void pluginCancelQuery(unsigned long long) {}

static const ListeryPluginV1 kPlugin = {
    LISTERY_PLUGIN_API_VERSION,
    "com.example.echo", "回音", "1.0.0", "把输入原样返回一遍",
    "Alt+E",                       // 默认热键
    pluginInit, pluginShutdown, pluginBeginQuery, pluginCancelQuery, nullptr,
    nullptr,                       // setResultSort：不支持表头排序
    nullptr                        // activate：不直接激活，只走查询面板
};

extern "C" LISTERY_PLUGIN_EXPORT const ListeryPluginV1 *LISTERY_PLUGIN_CALL
listery_plugin_v1(void) { return &kPlugin; }
```

配套的 CMake（照抄 `plugins/translator/CMakeLists.txt` 即可）：

```cmake
add_library(my_plugin MODULE my_plugin.cpp)
set_target_properties(my_plugin PROPERTIES
    CXX_STANDARD 14 CXX_VISIBILITY_PRESET hidden
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/plugins"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/plugins")
if(WIN32)
    set_target_properties(my_plugin PROPERTIES PREFIX "" SUFFIX ".dll")
endif()
target_include_directories(my_plugin PRIVATE <sdk 目录>)
```

## 调试与排错

- 插件调用 `host->log` 的内容会写进 `logs/YYYYMMDD.txt`（按天分文件，保留 7 天；级别：`LISTERY_LOG_DEBUG/INFO/WARNING`）；
- 加载失败（缺符号、apiVersion 不符、init 非 0）不会弹窗，原因显示在「设置 → 插件管理…」里；
- 自检 `listery --selftest` 会加载 `plugins/` 目录并跑一次真实查询，可用于验证部署是否完整。

## 已知限制

- 插件形态有**查询型**（`beginQuery`）和**直接激活型**（API 3 的 `activate`，如截图插件）两种；暂不支持常驻面板、后台任务或自定义结果样式；
- 插件进程内常驻，不支持热更新（换文件后需重启 Listery）；
- `configure` 收到的是原生窗口句柄，插件需要自己画界面；第三方插件建议不要依赖 Qt（内置截图插件是与宿主同工具链构建的例外）；
- Linux 下 Wayland 会话拿不到全局按键，热键不可用（托盘菜单仍可进入插件）。
