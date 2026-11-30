#pragma once

#include "Core/AppSettings.h"
#include "Core/Database.h"

#include <QObject>

class GlobalHotkeys;
class LauncherWindow;
class PluginHost;
class Updater;
struct ReleaseInfo;
class QAction;
class QLocalServer;
class QMenu;
class QSystemTrayIcon;
class QThread;
class QTimer;
class Scanner;
class SearchService;
class UsageRecorder;
struct ExecutableRecord;

namespace AppConstants {
constexpr const char *kSingleInstanceKey = "listery-spotlight";
}

/** 把索引库、扫描线程、全局热键、搜索面板和托盘串起来的应用控制器。 */
class AppController : public QObject
{
    Q_OBJECT

public:
    explicit AppController(QObject *parent = nullptr);
    ~AppController() override;

    /** 开机自启（--autostart）时不主动弹出搜索框，只在托盘静默运行。 */
    void setSilentStart(bool silent);

    bool initialize();
    QString dataDirectory() const;
    bool isLauncherVisible() const;

    /**
     * 单个卷的刷新间隔（纯函数，便于自检）：
     * 有程序的卷按用户配置的间隔，程序很少的卷放宽，一个都没有的卷指数退避，最多 14 天。
     */
    static qint64 scanIntervalForVolume(const VolumeStat &stat, qint64 baseMs, bool smart);

    /** 插件宿主（设置界面与托盘菜单要用）。 */
    PluginHost *pluginHost() const { return m_plugins; }

signals:
    /** 更新包已下载完成：主程序先退出，再由 main() 启动安装器。 */
    void installUpdateRequested(const QString &installerPath);

public slots:
    void showLauncher();
    /** @param deep true 表示强制全量遍历（人工重建索引、或快速通道结果可疑时复核）。 */
    void startScan(bool notifyUser, bool deep = false, const QStringList &volumes = QStringList());

private slots:
    void runScheduledScan();

private slots:
    void onLaunchRequested(const ExecutableRecord &record, bool asAdmin);
    /** 全局组合键命中：找到对应插件并进入插件模式。 */
    void onHotkeyTriggered(const QString &hotkey);
    /** 插件行的 Enter 动作：copy: / url: / run: / open:。 */
    void onPluginAction(const QString &action);
    void onPluginSessionClosed();
    void onRevealRequested(const ExecutableRecord &record);
    void onScanProgress(const QString &root, int directories, int filesFound);
    void onScanFinished(int filesFound, int removed, bool canceled, const QString &error);
    void openSettings();
    /** 独立插件管理对话框：启用状态、热键、插件自带设置。 */
    void openPluginManager();
    void updateStatus();

private:
    void createTrayIcon();
    /** 进入插件会话：填好占位提示；文件搜索这类插件会顺带预热索引。 */
    void startPluginSession(const QString &pluginId, const QString &displayName);
    /**
     * 直接激活带界面的插件（截图等）。成功返回 true；插件不支持或失败时返回 false，
     * 调用方可以回退到普通查询会话。
     */
    bool activatePlugin(const QString &pluginId);
    /** 按当前插件状态重建托盘“插件”子菜单（热键/启用状态变化后调用）。 */
    void rebuildPluginMenu();
    bool setupSingleInstance();
    void setupHotkey();
    void setupPlugins();
    void refreshPluginHotkeys();
    /** 初始化在线升级检查（创建 Updater、挂托盘菜单项、安排自动检查）。 */
    void setupUpdater();
    void checkForUpdatesNow();
    void onUpdateAvailable(const ReleaseInfo &release, const QString &current);
    void onUpdateUpToDate(const QString &current);
    void onUpdateCheckFailed(const QString &error);
    void onUpdateDownloadFinished(const QString &filePath, const QString &error);
    /** 托盘消息被点击时：有内置安装包就下载，否则打开发布页。 */
    void openPendingUpdate();
    void setupScanSchedule();
    void setupConnections();
    void applySettings();
    void applyAutoStart();
    /** 切换界面语言后刷新窗口、托盘菜单与状态栏上的文字。 */
    void retranslateUi();
    int indexCount() const;

    // ----- 智能调度 -----
    /** 当前挂载点（带短时缓存：调度一次会连着问两遍）。 */
    QStringList currentRoots() const;
    /** 到期的卷：没扫过、到点了、或需要全量复核的。 */
    QStringList dueVolumes() const;
    /** 距离下一个到期卷还有多少毫秒；<=0 表示已经到期。 */
    qint64 nextScanDelayMs() const;
    /** 单个卷的刷新间隔：没有可执行文件的卷按指数退避，最多放宽到 14 天。 */
    qint64 intervalForVolume(const VolumeStat &stat, qint64 baseMs) const;
    /** 这些卷里是否有任何一个需要全量遍历。 */
    bool needsDeepScan(const QStringList &volumes) const;
    void scheduleNextScan(int immediateDelayMs = 2000);

    AppSettings m_settings;
    std::unique_ptr<Database> m_database;
    SearchService *m_searchService = nullptr;

    LauncherWindow *m_window = nullptr;
    Scanner *m_scanner = nullptr;
    GlobalHotkeys *m_hook = nullptr;
    PluginHost *m_plugins = nullptr;
    Updater *m_updater = nullptr;
    QSystemTrayIcon *m_tray = nullptr;
    QLocalServer *m_server = nullptr;
    QTimer *m_scanTimer = nullptr;

    // 使用统计写入在独立后台线程进行，避免主线程 recordLaunch 与扫描线程的写锁互相阻塞
    UsageRecorder *m_usage = nullptr;
    QThread *m_usageThread = nullptr;

    QAction *m_actionShow = nullptr;
    QAction *m_actionCheckUpdate = nullptr;
    QMenu *m_pluginMenu = nullptr;
    /** 点击托盘更新通知时要打开的发布页（仅一条，避免 messageClicked 串台）。 */
    QString m_pendingUpdateUrl;
    /** 发现 New Release 时缓存的安装包直链；Windows 下优先走内置下载。 */
    QString m_pendingInstallUrl;
    QString m_pendingInstallFile;
    /** 本次检查是否由用户从托盘手动触发：结果要用气泡反馈，自动检查则只记日志。 */
    bool m_updateNotify = false;
    QAction *m_actionRescan = nullptr;
    QAction *m_actionSettings = nullptr;
    QAction *m_actionPlugins = nullptr;
    QAction *m_actionQuit = nullptr;

    bool m_scanNotify = false;
    bool m_scanPending = false;
    bool m_pendingDeep = false;
    QStringList m_pendingVolumes;
    /** currentRoots() 的缓存内容与时间戳（0 表示尚未缓存）。 */
    mutable QStringList m_rootsCache;
    mutable qint64 m_rootsCacheAt = 0;
    /** 面板正在使用时推迟扫描的次数上限，避免无限让位。 */
    int m_scanDeferred = 0;
    bool m_silentStart = false;
    /** 防止激活插件时 processEvents 再次投递热键导致重入。 */
    bool m_pluginActivating = false;
};
