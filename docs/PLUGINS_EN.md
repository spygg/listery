# Listery Plugin Guide

A Listery plugin is a **plain shared library** behind a **pure C ABI**: no C++ objects cross the
boundary, no Qt, no OpenSSL. The same binary therefore loads into the Qt 5.7 (Windows XP),
Qt 5.15 and Qt 6 builds of Listery.
> Exception: the built-in screenshot plugin uses Qt Widgets for its cross-platform UI (via `activate()`)
> and is built with the same Qt toolchain as the host. Third-party plugins should stay dependency-free.

- Header: [`sdk/listery_plugin_api.h`](../sdk/listery_plugin_api.h)
- Reference implementation: [`plugins/translator/`](../plugins/translator/) (EN↔ZH translator, ~400 lines, zero dependencies)
- 中文版：[PLUGINS.md](PLUGINS.md)

## 30-second start

1. Copy `sdk/listery_plugin_api.h` into your project;
2. Implement `ListeryPluginV1` and export `listery_plugin_v1`;
3. Build a shared library (any file name, e.g. `translator.dll`) and drop it into Listery's `plugins/` folder;
4. Restart Listery — the plugin shows up in the Settings → Plugin Manager… dialog; its hotkey and enabled state are stored in `settings.ini`.

## Discovery and loading

| Item | Rule |
| --- | --- |
| Folder | `plugins/` next to the executable (the extracted folder for the portable build, the install folder for the setup build) |
| Extensions | Windows `*.dll`, Linux `*.so`, macOS `*.dylib` (`*.so` accepted too) |
| Entry symbol | `listery_plugin_v1` (C linkage, returns `const ListeryPluginV1 *`) |
| Version check | The host accepts `apiVersion` 1, 2 or 3: 1.x plugins keep loading, 2 adds the header-sort callback, 3 adds the direct-activation `activate` callback; anything else is rejected with the reason shown in Settings |
| Duplicate id | A second plugin with the same id is skipped |
| Unloading | Plugins stay loaded for the process lifetime; "disabled" only means they are no longer called |

## The interface

```c
typedef struct ListeryPluginV1 {
    int apiVersion;
    const char *id;             // stable id, used to persist enabled state and hotkey
    const char *name;
    const char *version;
    const char *description;
    const char *defaultHotkey;  // e.g. "Alt+E"; empty means "do not grab a hotkey"

    int  (*init)(const ListeryHostV1 *host);            // return 0 on success
    void (*shutdown)(void);
    int  (*beginQuery)(unsigned long long requestId, const char *query, int maxResults);
    void (*cancelQuery)(unsigned long long requestId);
    int  (*configure)(void *nativeParentWindow);        // optional, may be NULL
    int  (*setResultSort)(const char *columnKey, int ascending);  // API 2, optional, may be NULL
    int  (*activate)(void);                             // API 3, optional, may be NULL (see below)
} ListeryPluginV1;
```

Host capability table (save the pointer during `init()`, it stays valid):

```c
typedef struct ListeryHostV1 {
    int  apiVersion;
    void *context;                       // pass back verbatim on every call
    void (*addResult)(void *context, unsigned long long requestId,
                      const char *title, const char *subtitle,
                      const char *badge, const char *action);
    void (*finish)(void *context, unsigned long long requestId, const char *errorMessage);
    void (*log)(void *context, int level, const char *message);
    int  (*httpGet)(void *context, const char *url, const char *headers,
                    ListeryHttpCallback callback, void *userData, int timeoutMs);
    /* optional extension: column view, absent in older hosts (see below) */
    void (*setResultColumns)(void *context, unsigned long long requestId,
                             const char *spec);
    void (*addResultRow)(void *context, unsigned long long requestId,
                         const char *title, const char *subtitle,
                         const char *badge, const char *action, const char *cells);
} ListeryHostV1;
```

#### Optional extension: column view (Everything-style)

Hosts from 1.7.x can render plugin results as a table with a header row. Two function
pointers were appended to the capability table; **older hosts were built against a shorter
struct**, so always null-check before use:

```c
if (g_host->setResultColumns && g_host->addResultRow) {
    g_host->setResultColumns(g_host->context, requestId,
        "Name:0:l\x1FPath:0:l\x1FSize:92:r\x1FModified:140:l");
    g_host->addResultRow(g_host->context, requestId, title, subtitle, badge, action,
        "report.docx\x1FC:\\Docs\\report.docx\x1F24.6 KB\x1F2026-11-09 14:22");
} else {
    g_host->addResult(...);   /* older host: classic two-line rows */
}
```

- Both `spec` and `cells` are separated by ASCII `\x1F` (US). Each column is
  `label:width:align[:sortKey[:asc|desc]]`, where width `0` means a flexible column
  (shares leftover space) and align is `l` / `r`;
- The optional 4th field `sortKey` makes that header clickable; the 5th field `asc` / `desc`
  tells the host which arrow to draw (up = ascending, down = descending). Three-field
  specs from older plugins stay read-only;
- On a header click the host calls `setResultSort(columnKey, ascending)` (`1` = ascending,
  `0` = descending). Return `0` to accept; persist the choice so it survives queries and
  restarts (the bundled filesearch plugin writes `sort_mode` / `sort_desc` to
  `filesearch.ini`). A non-zero return or a NULL pointer leaves the list unchanged;
- `cells` must have the same length and order as the column spec; queries that never call
  `setResultColumns` keep the classic two-line layout;
- `title` / `subtitle` / `badge` / `action` behave exactly as in `addResult`; `subtitle` becomes
  the tooltip in column view;
- Keeping both paths makes a plugin work on old and new hosts without configuration.


### Query lifecycle

```
user types → host calls beginQuery(requestId, query, maxResults)
             you may answer immediately, or return 0 and submit rows later
async done → addResult(...) zero or more times → finish(requestId, NULL)
input changed / panel closed → cancelQuery(requestId)   (may be ignored, but stop network work)
```

Rules (please follow them):

- `query` is only valid during the `beginQuery` call — copy it if you need to keep it;
- **call `finish` exactly once per request** (pass `NULL` on success, a message on error), otherwise the panel never refreshes;
- `addResult` / `finish` may be called from any thread; the host locks internally and hops back to the GUI thread;
- while the user keeps typing, older `requestId` results are dropped — no ordering work needed on your side;
- keep `title` under ~120 characters (the UI elides longer text).

### action protocol

`action` decides what Enter / double click does:

| Value | Behaviour |
| --- | --- |
| `copy:text` | Copy to clipboard and show a tray notification |
| `copyfile:full path` | Copy the file itself to the clipboard (paste directly in Explorer) |
| `url:https://...` | Open in the default browser |
| `run:full path` | Open the path with the system default handler |
| `open:full path` | Reveal the file in the file manager |
| `plugin:plugin id` | Activate another plugin (same as pressing its hotkey / using the tray menu) |
| empty / NULL | Just close the panel |

> For rows with `run:` / `open:`, the right-click menu also offers “Open containing folder”, “Copy” and “Copy path to clipboard”.

`badge` is the short label drawn at the left of the row (the translator uses 译).

### Networking

Do **not** pull in OpenSSL or libcurl — use the host's `httpGet`:

```c
static void onHttp(void *userData, int status, const char *body,
                   unsigned int size, const char *error) {
    /* invoked on the host's network thread (usually the main thread) — don't block here */
}

g_host->httpGet(g_host->context, url,
                "User-Agent: my-plugin/1.0\nAccept: application/json",
                onHttp, userData, 6000);
```

- `headers` is `\n`-separated and may be `NULL`;
- `timeoutMs <= 0` uses the host default (8 s); on timeout the callback fires with `error = "请求超时"`;
- prefer plain HTTP endpoints when available (that's what the translator does) so targets without TLS runtimes still work.

### Global hotkeys

- Syntax: `Alt+E`, `Ctrl+Shift+F1`; modifiers accept `Ctrl/Control`, `Alt/Option`, `Shift`, `Meta/Win/Cmd/Command/Super`;
- Keys: `A–Z`, `0–9`, `F1–F12`, `Space`, `Enter`, `Tab`, `Esc`, `Home`, `End`, `Insert`, `Del`;
- Modifiers match **exactly**: with `Alt+E` registered, `Ctrl+Alt+E` does not trigger;
- Users can reassign or clear the hotkey in Settings → Plugin Manager… (cleared = only reachable from the tray's Plugins submenu).

### Direct activation: activate (API 3)

Tools such as screenshots or screen recorders don't need the query panel. Once a plugin
provides `activate` at the end of its descriptor, the host **hides the launcher first** and
then calls it directly (GUI thread) when the plugin hotkey or the tray Plugins item is used:

```c
static int pluginActivate(void)
{
    /* run your own modal UI here; return 0 when handled */
    return 0;
}

static const ListeryPluginV1 kPlugin = {
    LISTERY_PLUGIN_API_VERSION,
    /* … */
    pluginActivate   /* a non-zero return makes the host fall back to a normal query session */
};
```

- Older hosts (`apiVersion < 3`) never read this field, so the plugin still loads there;
- The host hides its own windows first, so a capture plugin does not need extra filtering;
- A plugin can also jump to another plugin from its own results with the `plugin:<id>` action.

## Minimal plugin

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
    const std::string echo = std::string("you typed: ") + (query ? query : "");
    g_host->addResult(g_host->context, requestId, echo.c_str(),
                      "example plugin", "e", ("copy:" + echo).c_str());
    g_host->finish(g_host->context, requestId, nullptr);
    return 0;
}

static void pluginCancelQuery(unsigned long long) {}

static const ListeryPluginV1 kPlugin = {
    LISTERY_PLUGIN_API_VERSION,
    "com.example.echo", "Echo", "1.0.0", "Echoes whatever you type",
    "Alt+E",
    pluginInit, pluginShutdown, pluginBeginQuery, pluginCancelQuery, nullptr,
    nullptr,                       // setResultSort: header sorting not supported
    nullptr                        // activate: no direct activation, query panel only
};

extern "C" LISTERY_PLUGIN_EXPORT const ListeryPluginV1 *LISTERY_PLUGIN_CALL
listery_plugin_v1(void) { return &kPlugin; }
```

CMake (mirror of `plugins/translator/CMakeLists.txt`):

```cmake
add_library(my_plugin MODULE my_plugin.cpp)
set_target_properties(my_plugin PROPERTIES
    CXX_STANDARD 14 CXX_VISIBILITY_PRESET hidden
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/plugins"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/plugins")
if(WIN32)
    set_target_properties(my_plugin PROPERTIES PREFIX "" SUFFIX ".dll")
endif()
target_include_directories(my_plugin PRIVATE <sdk dir>)
```

## Debugging

- Anything you send through `host->log` lands in `logs/YYYYMMDD.txt` (one file per day, 7 days kept; `LISTERY_LOG_DEBUG/INFO/WARNING`);
- Load failures (missing symbol, wrong `apiVersion`, non-zero `init`) never pop a dialog — the reason is listed in Settings → Plugin Manager…;
- `listery --selftest` loads `plugins/` and runs one real query, which is handy to validate a deployment.

## Known limitations

- Plugins can be **query plugins** (`beginQuery`) or **direct-activation plugins** (API 3 `activate`, like the screenshot plugin); no persistent panels, background tasks or custom row rendering yet;
- Plugins stay loaded for the process lifetime (restart Listery to pick up a new file);
- `configure` receives a native window handle — draw your own UI; third-party plugins should not rely on Qt (the built-in screenshot plugin is built with the host's toolchain and is an exception);
- On Linux, Wayland sessions cannot observe global keys, so hotkeys don't work there (the tray menu still opens plugins).
