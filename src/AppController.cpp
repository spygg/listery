#include "AppController.h"

#include "Core/LaunchService.h"
#include "Core/Localization.h"
#include "Core/PluginHost.h"
#include "Core/Scanner.h"
#include "Core/SearchService.h"
#include "Core/Updater.h"
#include "Platform/Autostart.h"
#include "Platform/Branding.h"
#include "Platform/HotkeyHook.h"
#include "Ui/LauncherWindow.h"
#include "Ui/PluginManagerDialog.h"
#include "Ui/SettingsDialog.h"

#include "Core/UsageRecorder.h"
#include "Core/QtCompat.h"

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QDesktopServices>
#include <QDateTime>
#include <QDir>
#include <QEventLoop>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLocale>
#include <QMenu>
#include <QMetaObject>
#include <QMessageBox>
#include <QMimeData>
#include <QPainter>
#include <QPainterPath>
#include <QSystemTrayIcon>
#include <QThread>
#include <QTimer>
#include <QUrl>

#include <algorithm>

namespace {
/**
 * 智能调度的档位基线（毫秒）。
 *  - 有可执行文件的卷：用户配置的刷新间隔（默认 12 小时）；
 *  - 只有零星几个：2 倍；
 *  - 一个都没有：4 倍起步，每空扫一轮再翻倍，最多放宽到 14 天。
 */
const qint64 kMaxScanIntervalMs = 14LL * 24 * 60 * 60 * 1000;
/** 调度器最长休眠时间：挂载的卷会变，至少每 3 小时重新评估一次。 */
const qint64 kMaxPollIntervalMs = 3LL * 60 * 60 * 1000;

/** 在线升级：GitHub Releases 最新版查询接口（仓库 spygg/listery）。
 *  Updater 会自动套 gh-proxy.org 加速镜像，这里保留 GitHub 原始地址。 */
const char *kGitHubReleasesApi = "https://api.github.com/repos/spygg/listery/releases/latest";
/** 自动检查至少间隔一天，避免反复打扰 GitHub API 限流（匿名 60 次/小时/IP）。 */
const qint64 kUpdateCheckIntervalMs = 24LL * 60 * 60 * 1000;
/** 启动后延迟几秒再查，先把索引与界面跑顺。 */
const int kUpdateCheckDelayMs = 8000;
/** 挂载点枚举（会 stat 每个卷）的缓存时间：一次调度里要连着问两遍，没必要重复问系统。 */
const qint64 kRootsCacheTtlMs = 60LL * 1000;
} // namespace

AppController::AppController(QObject *parent)
    : QObject(parent)
{
}

void AppController::setSilentStart(bool silent)
{
    m_silentStart = silent;
}

AppController::~AppController()
{
    if (m_searchService)
        m_searchService->stop();
    if (m_usageThread) {
        // finished 信号已在后台线程里触发 UsageRecorder::shutdown（关闭其连接），随后 deleteLater
        m_usageThread->quit();
        if (!m_usageThread->wait(3000)) {
            // 后台线程卡在数据库写入里没退出：把它从对象树上摘下来直接放弃。
            // QThread 析构时若线程仍在运行会 abort 整个进程，宁可漏一个线程也不要让退出变成崩溃
            qWarning("Listery: 统计写入线程未在 3 秒内退出，放弃回收");
            m_usageThread->setParent(nullptr);
        }
        m_usageThread = nullptr;
        m_usage = nullptr;
    }
    if (m_scanner) {
        m_scanner->requestStop();
        if (!m_scanner->wait(8000)) {
            // 同上：扫描线程可能正卡在慢盘的目录遍历上
            qWarning("Listery: 扫描线程未在 8 秒内退出，放弃回收");
            m_scanner->setParent(nullptr);
        }
    }
    if (m_hook) {
        m_hook->requestStop();
        if (!m_hook->wait(2000)) {
            qWarning("Listery: 热键线程未在 2 秒内退出，放弃回收");
            m_hook->setParent(nullptr);
        }
    }
}

bool AppController::initialize()
{
    // 语言必须在创建任何窗口/托盘菜单之前生效；设置里没存过时跟随系统区域
    Localization::install(m_settings.language());

    // 先抢单实例锁：第二个实例不该再去碰索引库或启动检索线程
    if (!setupSingleInstance())
        return false;

    QDir().mkpath(m_settings.dataDir());

    m_database.reset(new Database(m_settings.databasePath()));
    QString error;
    if (!m_database->open(&error)) {
        QMessageBox::critical(nullptr,
                              QStringLiteral("Listery"),
                              tr("无法打开索引库：\n%1\n\n路径：%2")
                                  .arg(error, m_settings.databasePath()));
        return false;
    }
    m_database->setMeta(QStringLiteral("app_version"), Updater::currentVersion());

    // 检索在独立线程执行；首次升级时 FTS 索引的建立也发生在这里
    m_searchService = new SearchService(m_settings.databasePath(), this);
    QString searchError;
    if (!m_searchService->start(&searchError))
        qWarning("Listery: 检索线程启动失败，搜索功能不可用：%s", qUtf8Printable(searchError));

    // 使用统计写入器：独立后台线程 + 独立连接，不占用 GUI 线程
    m_usageThread = new QThread(this);
    m_usage = new UsageRecorder(m_settings.databasePath());
    m_usage->moveToThread(m_usageThread);
    connect(m_usageThread, &QThread::finished, m_usage, &UsageRecorder::shutdown);
    connect(m_usageThread, &QThread::finished, m_usage, &QObject::deleteLater);
    m_usageThread->start();

    m_window = new LauncherWindow(m_searchService, m_settings.maxResults());
    m_window->setSettings(&m_settings);
    m_window->setHideOnFocusLost(m_settings.hideWhenFocusLost());
    m_window->setPinned(m_settings.pinResults());
    m_window->setStatusText(tr("索引尚未建立"));

    setupPlugins();
    createTrayIcon();
    setupUpdater();
    setupHotkey();
    refreshPluginHotkeys(); // 钩子起来后才能真正注册组合键
    setupScanSchedule();
    setupConnections();

    const int count = indexCount();
    const qint64 lastScan = m_database->meta(QStringLiteral("last_scan_time"),
                                             QStringLiteral("0")).toLongLong();
    const bool interrupted = !m_database->meta(QStringLiteral("scan_in_progress")).isEmpty();
    const bool indexComplete = count > 0 && lastScan > 0 && !interrupted;

    if (count == 0) {
        m_window->setStatusText(tr("索引尚未建立 · 首次扫描进行中"));
        if (!m_silentStart)
            QTimer::singleShot(600, this, &AppController::showLauncher);
    }
    updateStatus();
    applyAutoStart();

    // 索引缺失、上次扫描被中断时立刻补扫；否则交给调度器按“每个卷各自的到期时间”决定
    if (!indexComplete) {
        QTimer::singleShot(300, this, [this]() {
            startScan(false);
        });
        scheduleNextScan(10000);
    } else if (m_settings.autoScanOnStart()) {
        scheduleNextScan(1500);
    } else {
        // 用户关掉了开机扫描：等到下一个卷自然到期再动（最多 3 小时后重新评估）
        scheduleNextScan(static_cast<int>(kMaxPollIntervalMs));
    }

    if (m_tray && !QSystemTrayIcon::isSystemTrayAvailable())
        m_tray->showMessage(QStringLiteral("Listery"),
                            tr("系统托盘不可用，请用热键或托盘外方式启动"),
                            QSystemTrayIcon::Warning, 4000);

    return true;
}

QString AppController::dataDirectory() const
{
    return m_settings.dataDir();
}

bool AppController::isLauncherVisible() const
{
    return m_window && m_window->isVisible();
}

void AppController::setupConnections()
{
    connect(m_window, &LauncherWindow::launchRequested, this, &AppController::onLaunchRequested);
    connect(m_window, &LauncherWindow::revealRequested, this, &AppController::onRevealRequested);
    connect(m_window, &LauncherWindow::settingsRequested, this, &AppController::openSettings);
    connect(m_window, &LauncherWindow::pluginActionRequested, this, &AppController::onPluginAction);
    connect(m_window, &LauncherWindow::pluginSessionClosed, this, &AppController::onPluginSessionClosed);
    // 面板上的“固定”按钮立刻写回配置，下次唤起保持用户的选择。
    connect(m_window, &LauncherWindow::pinChanged, this, [this](bool pinned) {
        m_settings.setPinResults(pinned);
    });
}

void AppController::setupPlugins()
{
    m_plugins = new PluginHost(this);
    m_window->setPluginHost(m_plugins);

    QDir().mkpath(m_settings.pluginDir());
    QString error;
    // 禁用插件不 init：避免文件搜索在用户关闭它之后仍然后台扫描建索引
    const int loaded = m_plugins->loadFromDirectory(
        m_settings.pluginDir(), &error,
        [this](const QString &id) { return m_settings.pluginEnabled(id); });
    if (loaded > 0) {
        qInfo("Listery: 已加载 %d 个插件", loaded);
    } else if (!error.isEmpty()) {
        qWarning("Listery: %s", qUtf8Printable(error));
    }

    // 应用用户设置：启用状态与自定义热键
    for (const PluginInfo &info : m_plugins->plugins()) {
        m_plugins->setEnabled(info.id, m_settings.pluginEnabled(info.id));
        const QString custom = m_settings.pluginHotkey(info.id);
        const QString effective =
            AppSettings::isHotkeyDisabled(custom)
                ? QString()
                : (custom.isEmpty() ? info.defaultHotkey : custom);
        m_plugins->setHotkey(info.id, effective);
    }
    refreshPluginHotkeys();
}

void AppController::refreshPluginHotkeys()
{
    if (!m_plugins || !m_hook)
        return;

    QVector<HotkeySpec> specs;
    for (const PluginInfo &info : m_plugins->plugins()) {
        if (!info.enabled || info.hotkey.isEmpty() || !info.initialized)
            continue;
        HotkeySpec spec = parseHotkey(info.hotkey);
        if (!spec.valid()) {
            qWarning("Listery: 插件 %s 的热键“%s”无法识别，已忽略",
                     qUtf8Printable(info.id), qUtf8Printable(info.hotkey));
            continue;
        }
        spec.text = info.hotkey;
        specs.append(spec);
    }
    m_hook->setHotkeys(specs);
}

void AppController::onHotkeyTriggered(const QString &hotkey)
{
    if (!m_plugins || m_pluginActivating)
        return;
    const QString pluginId = m_plugins->pluginForHotkey(hotkey);
    if (pluginId.isEmpty())
        return;

    const PluginInfo info = m_plugins->info(pluginId);
    if (!info.initialized)
        return;
    if (info.activatable && activatePlugin(pluginId))
        return;
    startPluginSession(pluginId, info.name);
}

bool AppController::activatePlugin(const QString &pluginId)
{
    if (!m_plugins || m_pluginActivating)
        return false;

    const PluginInfo info = m_plugins->info(pluginId);
    if (!info.enabled || !info.initialized || !info.activatable)
        return false;

    m_pluginActivating = true;

    // 截图这类插件会直接抓屏：先把搜索面板收起来并让窗口系统完成一次重绘，
    // 否则面板会被截进图里。ExcludeUserInputEvents 防止 processEvents 重入热键。
    if (m_window && m_window->isVisible()) {
        m_window->hideNow();
        QApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
        QThread::msleep(40);
    }

    const bool handled = m_plugins->activate(pluginId);
    m_pluginActivating = false;
    return handled;
}

void AppController::startPluginSession(const QString &pluginId, const QString &displayName)
{
    if (m_plugins && !m_plugins->info(pluginId).initialized)
        return;

    QString placeholder;
    if (pluginId == QStringLiteral("com.listery.filesearch"))
        placeholder = tr("搜索本机文件：文件名、ext:pdf、path:项目；!help 查看命令");
    else
        placeholder = tr("输入要%1的内容，Enter 复制结果").arg(displayName);
    m_window->beginPluginSession(pluginId, displayName, placeholder);

    // 文件搜索插件闲置时会卸载内存索引：进入会话时先发一次空查询预热，
    // 让它趁用户输入前从快照加载。空查询结果不绑定 UI 序列号，不会显示出来。
    if (pluginId == QStringLiteral("com.listery.filesearch") && m_plugins)
        m_plugins->beginQuery(pluginId, QString(), 0);
}

void AppController::onPluginAction(const QString &action)
{
    if (action.isEmpty())
        return;

    // plugin:<id>：结果行直接激活另一个插件（截图插件在查询会话里的兜底入口）。
    if (action.startsWith(QStringLiteral("plugin:"))) {
        const QString targetId = action.mid(7);
        if (!activatePlugin(targetId)) {
            const PluginInfo target = m_plugins ? m_plugins->info(targetId) : PluginInfo();
            if (target.initialized)
                startPluginSession(targetId, target.name);
        }
        return;
    }

    // copyfile: 把文件本身放进剪贴板（Windows 上是 CF_HDROP，可直接在资源管理器粘贴）
    if (action.startsWith(QStringLiteral("copyfile:"))) {
        const QString path = action.mid(9);
        QMimeData *data = new QMimeData();
        data->setUrls(QList<QUrl>() << QUrl::fromLocalFile(path));
        data->setText(path);
        QGuiApplication::clipboard()->setMimeData(data);
        if (m_tray)
            m_tray->showMessage(QStringLiteral("Listery"),
                                tr("已复制文件：%1").arg(path),
                                QSystemTrayIcon::Information, 2500);
        return;
    }
    if (action.startsWith(QStringLiteral("copy:"))) {
        const QString text = action.mid(5);
        QGuiApplication::clipboard()->setText(text);
        if (m_tray)
            m_tray->showMessage(QStringLiteral("Listery"),
                                tr("已复制：%1").arg(text),
                                QSystemTrayIcon::Information, 2500);
        return;
    }
    if (action.startsWith(QStringLiteral("url:"))) {
        QDesktopServices::openUrl(QUrl(action.mid(4)));
        return;
    }
    if (action.startsWith(QStringLiteral("run:"))) {
        const QString path = action.mid(4);
        // 交给系统默认处理方式，避免在这里猜测目标类型
        if (!QDesktopServices::openUrl(QUrl::fromLocalFile(path)) && m_tray)
            m_tray->showMessage(QStringLiteral("Listery"),
                                tr("无法打开：%1").arg(path),
                                QSystemTrayIcon::Warning, 3000);
        return;
    }
    if (action.startsWith(QStringLiteral("open:"))) {
        const QString path = action.mid(5);
        QString error;
        if (!LaunchService::revealInFolder(path, &error) && m_tray)
            m_tray->showMessage(QStringLiteral("Listery"), error,
                                QSystemTrayIcon::Warning, 3000);
        return;
    }
    qWarning("Listery: 无法识别的插件动作：%s", qUtf8Printable(action));
}

void AppController::onPluginSessionClosed()
{
    updateStatus();
}

void AppController::createTrayIcon()
{
    m_tray = new QSystemTrayIcon(Branding::appIcon(), this);
    m_tray->setToolTip(tr("Listery · 双击 Ctrl 唤起搜索"));

    auto *menu = new QMenu();
    m_actionShow = menu->addAction(tr("打开搜索框"));
    m_actionRescan = menu->addAction(tr("重新扫描全盘"));
    m_actionSettings = menu->addAction(tr("设置…"));
    m_actionPlugins = menu->addAction(tr("插件管理…"));
    if (m_plugins) {
        m_pluginMenu = menu->addMenu(tr("插件"));
        rebuildPluginMenu();
    }
    menu->addSeparator();
    m_actionQuit = menu->addAction(tr("退出"));

    connect(m_actionShow, &QAction::triggered, this, &AppController::showLauncher);
    connect(m_actionRescan, &QAction::triggered, this,
            [this]() { startScan(true, true); }); // 人工重建：强制全量遍历
    connect(m_actionSettings, &QAction::triggered, this, &AppController::openSettings);
    connect(m_actionPlugins, &QAction::triggered, this, &AppController::openPluginManager);
    connect(m_actionQuit, &QAction::triggered, qApp, &QApplication::quit);

    m_tray->setContextMenu(menu);
    connect(m_tray, &QSystemTrayIcon::activated, this,
            [this](QSystemTrayIcon::ActivationReason reason) {
                if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick)
                    showLauncher();
            });
    connect(m_tray, &QSystemTrayIcon::messageClicked, this, &AppController::openPendingUpdate);
    m_tray->show();
}

void AppController::rebuildPluginMenu()
{
    if (!m_pluginMenu || !m_plugins)
        return;

    m_pluginMenu->clear();
    for (const PluginInfo &info : m_plugins->plugins()) {
        if (!info.initialized || !info.enabled)
            continue;
        const QString label = info.hotkey.isEmpty()
                                  ? info.name
                                  : tr("%1（%2）").arg(info.name, info.hotkey);
        QAction *action = m_pluginMenu->addAction(label);
        const QString pluginId = info.id;
        connect(action, &QAction::triggered, this, [this, pluginId]() {
            const PluginInfo target = m_plugins->info(pluginId);
            if (target.activatable && activatePlugin(pluginId))
                return;
            startPluginSession(pluginId, target.name);
        });
    }
    m_pluginMenu->setEnabled(!m_pluginMenu->isEmpty());
}

void AppController::setupUpdater()
{
    m_updater = new Updater(this);
    connect(m_updater, &Updater::updateAvailable,
            this, &AppController::onUpdateAvailable);
    connect(m_updater, &Updater::upToDate,
            this, &AppController::onUpdateUpToDate);
    connect(m_updater, &Updater::checkFailed,
            this, &AppController::onUpdateCheckFailed);
    connect(m_updater, &Updater::downloadFinished,
            this, &AppController::onUpdateDownloadFinished);

    // 托盘菜单里提供手动检查入口
    if (m_tray && m_tray->contextMenu())
        m_actionCheckUpdate = m_tray->contextMenu()->addAction(tr("检查更新…"));
    if (m_actionCheckUpdate) {
        connect(m_actionCheckUpdate, &QAction::triggered, this, [this]() {
            // 手动检查必须给结果反馈：否则没更新时点完菜单像是没反应
            m_updateNotify = true;
            checkForUpdatesNow();
        });
    }

    // 启动时按每天至多一次的频率自动检查；用户关掉开关或距上次不足一天则跳过
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const bool due = now - m_settings.lastUpdateCheck() > kUpdateCheckIntervalMs;
    if (m_settings.autoCheckUpdates() && due)
        QTimer::singleShot(kUpdateCheckDelayMs, this, &AppController::checkForUpdatesNow);
}

void AppController::checkForUpdatesNow()
{
    if (!m_updater)
        return;
    m_updater->checkForUpdates(kGitHubReleasesApi);
    // 检查时间只在拿到结果后记录：断网/被墙时也记成“今天查过”，
    // 会让自动更新在 24 小时内都不再重试，用户永远看不到新版本
}

void AppController::onUpdateAvailable(const ReleaseInfo &release, const QString &current)
{
    m_pendingUpdateUrl = release.htmlUrl;
    m_updateNotify = false;
    m_settings.setLastUpdateCheck(QDateTime::currentMSecsSinceEpoch());

#ifdef Q_OS_WIN
    // Windows 安装包随 Release 一起发布：优先内置下载，点通知即下载+安装，
    // 不再让用户去浏览器里翻页面（某些网络环境下发布页打不开但 API 可用）
    m_pendingInstallUrl = Updater::windowsInstallerUrl(release);
    if (!m_pendingInstallUrl.isEmpty()) {
        m_pendingInstallFile = dataDirectory() + QStringLiteral("/updates/")
                             + Updater::windowsInstallerAssetName();
        if (m_tray) {
            m_tray->showMessage(tr("Listery 有更新"),
                                tr("发现新版本 %1（当前 %2），点击下载并安装")
                                    .arg(release.version, current),
                                QSystemTrayIcon::Information, 10000);
        }
        qInfo("Listery: 新版本可用 %s（当前 %s），安装包 %s",
              qUtf8Printable(release.version), qUtf8Printable(current),
              qUtf8Printable(m_pendingInstallUrl));
        return;
    }
#endif

    // 没有可内置下载的安装包（非 Windows 平台或 Release 改了附件名）：退回发布页
    m_pendingInstallUrl.clear();
    m_pendingInstallFile.clear();
    if (m_tray) {
        m_tray->showMessage(tr("Listery 有更新"),
                            tr("发现新版本 %1（当前 %2），点击前往下载")
                                .arg(release.version, current),
                            QSystemTrayIcon::Information, 10000);
    }
    qInfo("Listery: 新版本可用 %s（当前 %s），发布页 %s",
          qUtf8Printable(release.version), qUtf8Printable(current), qUtf8Printable(release.htmlUrl));
}

void AppController::onUpdateUpToDate(const QString &current)
{
    qInfo("Listery: 已是最新版本 %s", qUtf8Printable(current));
    m_settings.setLastUpdateCheck(QDateTime::currentMSecsSinceEpoch());
    if (m_updateNotify && m_tray) {
        m_tray->showMessage(QStringLiteral("Listery"),
                            tr("已是最新版本（%1）").arg(current),
                            QSystemTrayIcon::Information, 3000);
    }
    m_updateNotify = false;
}

void AppController::onUpdateCheckFailed(const QString &error)
{
    qWarning("Listery: 更新检查失败：%s", qUtf8Printable(error));
    if (m_updateNotify && m_tray) {
        m_tray->showMessage(QStringLiteral("Listery"),
                            tr("检查更新失败：%1").arg(error),
                            QSystemTrayIcon::Warning, 5000);
    }
    m_updateNotify = false;
}

void AppController::openPendingUpdate()
{
    if (!m_pendingInstallUrl.isEmpty()) {
        const QString url = m_pendingInstallUrl;
        const QString file = m_pendingInstallFile;
        // 先清掉，避免用户连点两次通知触发两个下载任务
        m_pendingInstallUrl.clear();
        m_pendingInstallFile.clear();
        if (m_updater && m_updater->downloadInstaller(url, file)) {
            qInfo("Listery: 开始下载更新包到 %s", qUtf8Printable(file));
            if (m_tray) {
                m_tray->showMessage(QStringLiteral("Listery"), tr("正在下载更新…"),
                                    QSystemTrayIcon::Information, 3000);
            }
            return;
        }
    }
    if (!m_pendingUpdateUrl.isEmpty()) {
        Updater::openUrl(m_pendingUpdateUrl);
        m_pendingUpdateUrl.clear();
    }
}

void AppController::onUpdateDownloadFinished(const QString &filePath, const QString &error)
{
    if (!error.isEmpty()) {
        qWarning("Listery: 更新包下载失败：%s", qUtf8Printable(error));
        if (m_tray) {
            m_tray->showMessage(QStringLiteral("Listery"),
                                tr("更新下载失败：%1").arg(error),
                                QSystemTrayIcon::Warning, 6000);
        }
        return;
    }

    qInfo("Listery: 更新包已下载：%s", qUtf8Printable(filePath));
    if (m_tray) {
        m_tray->showMessage(QStringLiteral("Listery"), tr("更新已下载，正在安装…"),
                            QSystemTrayIcon::Information, 4000);
    }
    // 通知 main()：先退出事件循环让本进程释放文件，再由 main 拉起静默安装
    emit installUpdateRequested(filePath);
}

bool AppController::setupSingleInstance()
{
    const QString key = QString::fromLatin1(AppConstants::kSingleInstanceKey);

    // 先探测有没有活着的实例：Unix 上 removeServer 会把正在使用的 socket 文件直接 unlink 掉，
    // 单靠 listen 是否成功判断会漏掉，导致两个实例同时抢索引库和全局热键
    {
        QLocalSocket probe;
        probe.connectToServer(key);
        if (probe.waitForConnected(300)) {
            // 已有实例：把“打开搜索框”的意图交给它，然后自己安静退出
            probe.write("show");
            probe.flush();
            probe.waitForBytesWritten(300);
            probe.disconnectFromServer();
            return false;
        }
    }

    m_server = new QLocalServer(this);
    connect(m_server, &QLocalServer::newConnection, this, [this]() {
        while (m_server->hasPendingConnections()) {
            QLocalSocket *socket = m_server->nextPendingConnection();
            connect(socket, &QLocalSocket::readyRead, this, [this, socket]() {
                const QByteArray payload = socket->readAll();
                if (payload.contains("show"))
                    showLauncher();
                socket->disconnectFromServer();
            });
            connect(socket, &QLocalSocket::disconnected, socket, &QLocalSocket::deleteLater);
        }
    });

    // 走到这里说明没有活着的实例，残留的 socket 文件（上次异常退出）可以直接清掉
    QLocalServer::removeServer(key);
    if (!m_server->listen(key)) {
        // 拿不到单实例锁说明已有实例在运行：只能退出，否则会出现两个钩子和两个扫描线程写同一索引库
        qWarning("Listery: 单实例监听失败，退出：%s", qUtf8Printable(m_server->errorString()));
        return false;
    }
    return true;
}

void AppController::setupHotkey()
{
    if (!GlobalHotkeys::isSupported()) {
        QString hint = tr("当前平台未实现全局双击 Ctrl，请用托盘菜单打开搜索框");
#if defined(Q_OS_LINUX)
        const QString session = qEnvironmentVariable("XDG_SESSION_TYPE");
        if (session.compare(QStringLiteral("wayland"), Qt::CaseInsensitive) == 0
            || QGuiApplication::platformName().contains(QStringLiteral("wayland"))) {
            hint = tr("Wayland 会话下无法监听全局按键，请改用 X11 会话，或从托盘菜单打开搜索框");
        }
#endif
        if (m_tray)
            m_tray->showMessage(QStringLiteral("Listery"), hint,
                                QSystemTrayIcon::Information, 5000);
        return;
    }

    m_hook = new GlobalHotkeys(this);
    m_hook->setIntervalMs(m_settings.hotkeyIntervalMs());
    connect(m_hook, &GlobalHotkeys::activated, this, &AppController::showLauncher);
    connect(m_hook, &GlobalHotkeys::hotkeyTriggered, this, &AppController::onHotkeyTriggered);
    connect(m_hook, &GlobalHotkeys::failed, this, [this](const QString &reason) {
        qWarning("Listery: %s", qUtf8Printable(reason));
        if (m_tray)
            m_tray->showMessage(QStringLiteral("Listery"),
                                tr("双击 Ctrl 不可用：%1\n可先用托盘菜单打开搜索框")
                                    .arg(reason),
                                QSystemTrayIcon::Warning, 6000);
    });
    m_hook->start();
}

void AppController::setupScanSchedule()
{
    m_scanTimer = new QTimer(this);
    m_scanTimer->setSingleShot(true);
    connect(m_scanTimer, &QTimer::timeout, this, &AppController::runScheduledScan);
    scheduleNextScan(1500);
}

void AppController::runScheduledScan()
{
    if (!m_database)
        return;

    const QStringList due = dueVolumes();
    if (due.isEmpty()) {
        scheduleNextScan();
        return;
    }
    // 一次只扫到期的卷：没装过软件的分区不会被反复遍历
    startScan(false, needsDeepScan(due), due);
}

void AppController::scheduleNextScan(int immediateDelayMs)
{
    if (!m_scanTimer)
        return;

    m_scanTimer->stop();
    if (m_settings.rescanIntervalMinutes() <= 0)
        return; // 用户关掉了定时刷新

    const qint64 wait = nextScanDelayMs();
    // 已经到期 → 稍等一会就扫；还没到期 → 睡到下一个到期点（但不超过 3 小时，便于感知新挂载的卷）
    const qint64 delay = wait > 0 ? qMin(wait, kMaxPollIntervalMs) : qMax<qint64>(500, immediateDelayMs);
    m_scanTimer->start(static_cast<int>(qMin<qint64>(delay, kMaxPollIntervalMs)));
}

QStringList AppController::currentRoots() const
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (m_rootsCacheAt > 0 && now - m_rootsCacheAt < kRootsCacheTtlMs)
        return m_rootsCache;

    m_rootsCache = Scanner::availableRoots(m_settings.includeRemovableDrives());
    m_rootsCacheAt = now;
    return m_rootsCache;
}

QStringList AppController::dueVolumes() const
{
    if (!m_database)
        return QStringList();

    const QStringList roots = currentRoots();
    if (roots.isEmpty())
        return QStringList();

    const qint64 baseMs = qMax(30, m_settings.rescanIntervalMinutes()) * 60LL * 1000LL;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();

    QStringList due;
    for (const QString &root : roots) {
        const VolumeStat stat = m_database->volumeStat(root);
        if (stat.lastScan <= 0 || stat.deepPending) {
            due.append(root); // 从没扫过，或上一轮快速通道的结果需要用全量遍历复核
            continue;
        }
        if (now - stat.lastScan >= intervalForVolume(stat, baseMs))
            due.append(root);
    }

    // 关掉智能调度时回到老行为：一次把所有卷都扫一遍
    if (!m_settings.smartSchedule() && !due.isEmpty())
        return roots;

    return due;
}

qint64 AppController::nextScanDelayMs() const
{
    if (!m_database)
        return kMaxPollIntervalMs;

    const QStringList roots = currentRoots();
    if (roots.isEmpty())
        return kMaxPollIntervalMs;

    const qint64 baseMs = qMax(30, m_settings.rescanIntervalMinutes()) * 60LL * 1000LL;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();

    qint64 best = kMaxPollIntervalMs;
    for (const QString &root : roots) {
        const VolumeStat stat = m_database->volumeStat(root);
        if (stat.lastScan <= 0 || stat.deepPending)
            return 0;

        const qint64 wait = stat.lastScan + intervalForVolume(stat, baseMs) - now;
        best = qMin(best, qMax<qint64>(0, wait));
    }
    return best;
}

qint64 AppController::intervalForVolume(const VolumeStat &stat, qint64 baseMs) const
{
    return scanIntervalForVolume(stat, baseMs, m_settings.smartSchedule());
}

qint64 AppController::scanIntervalForVolume(const VolumeStat &stat, qint64 baseMs, bool smart)
{
    if (!smart)
        return baseMs;

    if (stat.exeCount <= 0) {
        // 一个可执行文件都没有的分区（纯数据盘、备份盘）：4 倍起步，每空一轮翻倍
        qint64 multiplier = 4;
        for (int i = 1; i < qMin(stat.emptyRounds, 5); ++i)
            multiplier *= 2;
        return qMin(baseMs * multiplier, kMaxScanIntervalMs);
    }
    if (stat.exeCount <= 5)
        return qMin(baseMs * 2, kMaxScanIntervalMs); // 只有零星几个，不必勤快

    return baseMs;
}

bool AppController::needsDeepScan(const QStringList &volumes) const
{
    if (!m_database)
        return true;
    if (!m_settings.useLocateIndex())
        return true; // 用户要求每次都真遍历

    for (const QString &root : volumes) {
        const VolumeStat stat = m_database->volumeStat(root);
        if (stat.lastScan <= 0 || stat.deepPending)
            return true;
    }
    return false;
}

void AppController::showLauncher()
{
    if (!m_window)
        return;
    qInfo("Listery: 唤起搜索面板");
    // 双击 Ctrl / 托盘唤起代表“我想找程序”：插件模式下要退出来，
    // 否则输入会被继续发给上一次的插件，面板看起来像卡住了
    if (m_window->mode() == LauncherMode::Plugin)
        m_window->endPluginSession();
    updateStatus();
    m_window->popup();
}

int AppController::indexCount() const
{
    return m_database ? m_database->totalCount() : 0;
}

void AppController::updateStatus()
{
    if (!m_window || !m_database)
        return;

    const int count = indexCount();
    if (count <= 0) {
        m_window->setStatusText(tr("索引尚未建立"));
        if (m_tray)
            m_tray->setToolTip(tr("Listery · 正在建立索引"));
        return;
    }

    const qint64 lastScan = m_database->meta(QStringLiteral("last_scan_time"), QStringLiteral("0")).toLongLong();
    const QString suffix = lastScan > 0
        ? tr(" · 更新于 %1").arg(QDateTime::fromMSecsSinceEpoch(lastScan).toString(QStringLiteral("MM-dd HH:mm")))
        : QString();

    m_window->setStatusText(tr("已索引 %1 个可执行文件%2")
                                .arg(QLocale().toString(count), suffix));
    if (m_tray)
        m_tray->setToolTip(tr("Listery · 已索引 %1 个可执行文件").arg(QLocale().toString(count)));
}

void AppController::startScan(bool notifyUser, bool deep, const QStringList &volumes)
{
    if (!m_database)
        return;

    if (m_scanner) {
        if (m_scanner->isRunning()) {
            m_scanPending = true;
            m_pendingDeep = deep;
            m_pendingVolumes = volumes;
            if (notifyUser && m_tray)
                m_tray->showMessage(QStringLiteral("Listery"),
                                    tr("已有扫描在进行，完成后会自动再扫一遍"),
                                    QSystemTrayIcon::Information, 3000);
            return;
        }
        // run() 已结束、finished 尚未派发：放弃指针即可，对象由 finished 连接负责 deleteLater
        m_scanner = nullptr;
    }

    // 面板正在被使用时不要抢磁盘 IO，等用户搜完再说（最多让三次）
    if (!notifyUser && isLauncherVisible() && m_scanDeferred < 3) {
        ++m_scanDeferred;
        QTimer::singleShot(4000, this, [this, deep, volumes]() {
            startScan(false, deep, volumes);
        });
        return;
    }
    m_scanDeferred = 0;

    const qint64 generation = QDateTime::currentMSecsSinceEpoch();
    m_scanNotify = notifyUser;

    Scanner *scanner = new Scanner(m_settings.databasePath(),
                                   m_settings.executableExtensions(),
                                   m_settings.skipDirectoryPatterns(),
                                   m_settings.includeRemovableDrives(),
                                   generation,
                                   volumes,
                                   deep,
                                   this);
    m_scanner = scanner;
    connect(scanner, &Scanner::progressChanged, this, &AppController::onScanProgress);
    connect(scanner, &Scanner::scanFinished, this, &AppController::onScanFinished);
    // QThread 必须等 run() 真正返回后再删；同时在这里清掉指针，避免悬垂
    connect(scanner, &QThread::finished, this, [this, scanner]() {
        if (m_scanner == scanner)
            m_scanner = nullptr;
        scanner->deleteLater();
    });
    scanner->start();

    m_window->setStatusText(tr("正在准备扫描…"));
    if (notifyUser && m_tray)
        m_tray->showMessage(QStringLiteral("Listery"),
                            tr("开始重建索引，可继续使用已有结果"),
                            QSystemTrayIcon::Information, 3000);
}

void AppController::onScanProgress(const QString &root, int directories, int filesFound)
{
    Q_UNUSED(directories)
    if (!m_window)
        return;
    m_window->setStatusText(tr("正在扫描 %1 · 已找到 %2 个可执行文件")
                                .arg(QDir::toNativeSeparators(root),
                                     QLocale().toString(filesFound)));
}

void AppController::onScanFinished(int filesFound, int removed, bool canceled, const QString &error)
{
    Scanner *scanner = qobject_cast<Scanner *>(sender());
    // 上一次扫描迟到的完成信号不能影响当前这次扫描
    if (!scanner || (m_scanner && scanner != m_scanner))
        return;

    if (!error.isEmpty()) {
        if (m_window)
            m_window->setStatusText(tr("索引失败：%1").arg(error));
        if (m_tray)
            m_tray->showMessage(QStringLiteral("Listery"),
                                tr("扫描失败：%1").arg(error),
                                QSystemTrayIcon::Warning, 6000);
    } else if (!canceled) {
        if (m_window) {
            m_window->refreshResults();
        }
        updateStatus();
        if (m_scanNotify && m_tray) {
            m_tray->showMessage(QStringLiteral("Listery"),
                                tr("索引完成：%1 个可执行文件，清理 %2 条失效记录")
                                    .arg(QLocale().toString(filesFound), QLocale().toString(removed)),
                                QSystemTrayIcon::Information, 4000);
        }
    } else {
        updateStatus();
    }

    if (m_scanPending) {
        m_scanPending = false;
        const bool deep = m_pendingDeep;
        const QStringList volumes = m_pendingVolumes;
        m_pendingVolumes.clear();
        QTimer::singleShot(200, this, [this, deep, volumes]() { startScan(true, deep, volumes); });
        return;
    }
    scheduleNextScan();
}

void AppController::onLaunchRequested(const ExecutableRecord &record, bool asAdmin)
{
    QString error;
    if (!LaunchService::launch(record, asAdmin, &error)) {
        // 失败时只用托盘通知，不弹模态对话框骚扰用户
        if (m_tray)
            m_tray->showMessage(QStringLiteral("Listery"),
                                tr("启动失败：\n%1\n%2").arg(record.path, error),
                                QSystemTrayIcon::Warning, 4000);
        else
            qWarning("Listery: 启动失败：%s | %s", qUtf8Printable(record.path), qUtf8Printable(error));
        return;
    }

    // 使用统计写入放到后台线程，绝不阻塞 GUI（修复 Enter 执行时界面卡住）
    if (m_usage)
        QMetaObject::invokeMethod(m_usage, "record", Qt::QueuedConnection,
                                  Q_ARG(QString, record.path));
    m_window->dismiss();
}

void AppController::onRevealRequested(const ExecutableRecord &record)
{
    QString error;
    if (!LaunchService::revealInFolder(record.path, &error)) {
        if (m_tray)
            m_tray->showMessage(QStringLiteral("Listery"),
                                tr("无法定位：\n%1\n%2").arg(record.path, error),
                                QSystemTrayIcon::Warning, 4000);
        else
            qWarning("Listery: 无法定位：%s | %s", qUtf8Printable(record.path), qUtf8Printable(error));
        return;
    }
    m_window->dismiss();
}

void AppController::openSettings()
{
    // 设置对话框是模态的，固定面板也必须让出屏幕；固定状态本身不改变。
    if (m_window)
        m_window->hideNow();

    const QStringList previousExtensions = m_settings.executableExtensions();

    SettingsDialog dialog(&m_settings, m_plugins);
    listerySetWindowFlag(&dialog, Qt::WindowStaysOnTopHint, true);
    connect(&dialog, &SettingsDialog::rescanRequested, this, [this]() { startScan(true); });
    connect(&dialog, &SettingsDialog::pluginsChanged, this, [this]() {
        refreshPluginHotkeys();
        rebuildPluginMenu();
    });

    if (dialog.exec() == QDialog::Accepted) {
        const bool extensionsChanged = previousExtensions != m_settings.executableExtensions();
        applySettings();
        // 插件的启用状态 / 热键可能改了：重新注册全局热键
        refreshPluginHotkeys();
        if (extensionsChanged && !(m_scanner && m_scanner->isRunning()))
            startScan(false, true); // 后缀变了要重新遍历，不能用 locate 快照
    }
}

void AppController::openPluginManager()
{
    if (!m_plugins)
        return;
    if (m_window)
        m_window->hideNow();

    PluginManagerDialog dialog(&m_settings, m_plugins);
    listerySetWindowFlag(&dialog, Qt::WindowStaysOnTopHint, true);
    connect(&dialog, &PluginManagerDialog::pluginsChanged, this, [this]() {
        refreshPluginHotkeys();
        rebuildPluginMenu();
    });
    dialog.exec();
}

void AppController::applySettings()
{
    // 语言先于其它设置生效，刷新界面文字时用的就是新翻译
    if (Localization::install(m_settings.language())) {
        if (m_plugins)
            m_plugins->retranslate();
        retranslateUi();
    }

    if (m_window) {
        m_window->setMaxResults(m_settings.maxResults());
        m_window->setHideOnFocusLost(m_settings.hideWhenFocusLost());
        m_window->setPinned(m_settings.pinResults());
    }

    if (m_hook)
        m_hook->setIntervalMs(m_settings.hotkeyIntervalMs());

    // “包含可移动盘”可能改了：挂载点缓存立即失效，别按旧结论排下一次扫描
    m_rootsCacheAt = 0;

    // 刷新间隔/智能调度改了：按新策略重新排下一次扫描
    scheduleNextScan();

    applyAutoStart();
}

void AppController::retranslateUi()
{
    if (m_window)
        m_window->retranslateUi();

    if (m_tray)
        m_tray->setToolTip(tr("Listery · 双击 Ctrl 唤起搜索"));

    // 托盘菜单是常驻对象，切换语言后要逐项改文案
    if (m_actionShow)
        m_actionShow->setText(tr("打开搜索框"));
    if (m_actionRescan)
        m_actionRescan->setText(tr("重新扫描全盘"));
    if (m_actionSettings)
        m_actionSettings->setText(tr("设置…"));
    if (m_actionPlugins)
        m_actionPlugins->setText(tr("插件管理…"));
    if (m_pluginMenu)
        m_pluginMenu->setTitle(tr("插件"));
    // 子菜单项是插件名，语言切换后要用新的译文重建
    rebuildPluginMenu();
    if (m_actionCheckUpdate)
        m_actionCheckUpdate->setText(tr("检查更新…"));
    if (m_actionQuit)
        m_actionQuit->setText(tr("退出"));

    updateStatus();
}

void AppController::applyAutoStart()
{
    if (!Autostart::isSupported())
        return;

    QString error;
    if (m_settings.autoStart()) {
        // 只在没登记、或登记的 exe 已不存在时修正。无脑重写会让构建目录里的一次试跑
        // 抢走自启项：那份构建旁边没有 Qt 运行库，下次开机就是启动即崩。
        if (!Autostart::pointsToExistingExecutable()) {
            if (!Autostart::setEnabled(true, &error))
                qWarning("Listery: 写入开机自启动失败：%s", qUtf8Printable(error));
        }
    } else if (Autostart::isEnabled()) {
        if (!Autostart::setEnabled(false, &error))
            qWarning("Listery: 取消开机自启动失败：%s", qUtf8Printable(error));
    }
}
