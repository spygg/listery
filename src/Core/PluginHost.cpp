#include "Core/PluginHost.h"

#include "Core/HttpClient.h"
#include "Core/Localization.h"
#include "Core/QtCompat.h"
#include "listery_plugin_api.h"

#include <QApplication>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QLibrary>
#include <QMetaObject>
#include <QMutexLocker>
#include <QThread>
#include <QUrl>
#include <QVariant>

#include <memory>

namespace {

void fillHostTable(ListeryHostV1 *table, void *context)
{
    table->apiVersion = LISTERY_PLUGIN_API_VERSION;
    table->context = context;
    table->addResult = nullptr;
    table->finish = nullptr;
    table->log = nullptr;
    table->httpGet = nullptr;
    table->setResultColumns = nullptr;
    table->addResultRow = nullptr;
}

QString stringOrEmpty(const char *text)
{
    return text ? QString::fromUtf8(text) : QString();
}

} // namespace

struct PluginHost::LoadedPlugin
{
    std::unique_ptr<QLibrary> library;
    const ListeryPluginV1 *api = nullptr;
    PluginInfo info;
    bool initialized = false;
};

// ============================ 宿主回调（C ABI） ============================
namespace {

void LISTERY_PLUGIN_CALL hostAddResult(void *context,
                                       unsigned long long requestId,
                                       const char *title,
                                       const char *subtitle,
                                       const char *badge,
                                       const char *action)
{
    if (PluginHost *host = static_cast<PluginHost *>(context))
        host->appendRow(requestId, stringOrEmpty(title), stringOrEmpty(subtitle),
                        stringOrEmpty(badge), stringOrEmpty(action));
}

/** 列定义与带单元格的结果行：旧的 addResult 回调保持不动，老插件零改动可用。 */
void LISTERY_PLUGIN_CALL hostSetResultColumns(void *context,
                                               unsigned long long requestId,
                                               const char *spec)
{
    if (PluginHost *host = static_cast<PluginHost *>(context))
        host->setColumns(requestId, stringOrEmpty(spec));
}

void LISTERY_PLUGIN_CALL hostAddResultRow(void *context,
                                          unsigned long long requestId,
                                          const char *title,
                                          const char *subtitle,
                                          const char *badge,
                                          const char *action,
                                          const char *cells)
{
    if (PluginHost *host = static_cast<PluginHost *>(context))
        host->appendRow(requestId, stringOrEmpty(title), stringOrEmpty(subtitle),
                        stringOrEmpty(badge), stringOrEmpty(action),
                        QString::fromUtf8(cells ? cells : "")
                            .split(QLatin1Char('\x1f'), LISTERY_KEEP_EMPTY_PARTS));
}

void LISTERY_PLUGIN_CALL hostFinish(void *context,
                                    unsigned long long requestId,
                                    const char *errorMessage)
{
    if (PluginHost *host = static_cast<PluginHost *>(context))
        host->finishRequest(requestId, stringOrEmpty(errorMessage));
}

void LISTERY_PLUGIN_CALL hostLog(void *context, int level, const char *message)
{
    if (PluginHost *host = static_cast<PluginHost *>(context))
        host->writeLog(level, stringOrEmpty(message));
}

int LISTERY_PLUGIN_CALL hostHttpGet(void *context,
                                    const char *url,
                                    const char *headers,
                                    ListeryHttpCallback callback,
                                    void *userData,
                                    int timeoutMs)
{
    PluginHost *host = static_cast<PluginHost *>(context);
    if (host == nullptr)
        return 1;

    const QString qUrl = stringOrEmpty(url);
    const QString qHeaders = stringOrEmpty(headers);

    if (QThread::currentThread() != host->thread()) {
        // 插件在别的线程发起：排队到主线程（返回值只能表示“已受理”）
        QVariantList request;
        request << qUrl << qHeaders
                << static_cast<qulonglong>(reinterpret_cast<quintptr>(callback))
                << static_cast<qulonglong>(reinterpret_cast<quintptr>(userData))
                << timeoutMs;
        QMetaObject::invokeMethod(host, "dispatchHttp", Qt::QueuedConnection,
                                  Q_ARG(QVariant, QVariant(request)));
        return 0;
    }

    return host->startHttpGet(qUrl, qHeaders, callback, userData, timeoutMs);
}

} // namespace

// ================================ PluginHost ================================
PluginHost::PluginHost(QObject *parent)
    : QObject(parent)
{
    qRegisterMetaType<PluginRow>("PluginRow");
    qRegisterMetaType<QVector<PluginRow>>("QVector<PluginRow>");
    m_http = new HttpClient(this);
    connect(m_http, &HttpClient::finished, this,
            [this](quint64 requestId, int status, const QByteArray &body, const QString &error) {
                const PendingHttp pending = m_httpPending.take(requestId);
                if (!pending.callback)
                    return;
                const QByteArray errorUtf8 = error.toUtf8();
                pending.callback(pending.userData, status, body.constData(),
                                 static_cast<unsigned int>(body.size()),
                                 error.isEmpty() ? nullptr : errorUtf8.constData());
            });

    // 能力表常驻：插件 init() 里保存的就是 &m_hostTable
    fillHostTable(&m_hostTable, this);
    m_hostTable.addResult = hostAddResult;
    m_hostTable.finish = hostFinish;
    m_hostTable.log = hostLog;
    m_hostTable.httpGet = hostHttpGet;
    m_hostTable.setResultColumns = hostSetResultColumns;
    m_hostTable.addResultRow = hostAddResultRow;
}

PluginHost::~PluginHost()
{
    for (auto &plugin : m_plugins) {
        if (plugin->initialized && plugin->api->shutdown)
            plugin->api->shutdown();
    }
    // QLibrary 由 unique_ptr 释放（不主动 unload：插件可能仍有回调在飞）
    m_plugins.clear();
}

int PluginHost::loadFromDirectory(const QString &directory, QString *errorMessage,
                                  const std::function<bool(const QString &)> &enabledFilter)
{
    QDir dir(directory);
    if (!dir.exists()) {
        if (errorMessage)
            *errorMessage = tr("插件目录不存在：%1").arg(directory);
        return 0;
    }

    QStringList filters;
#if defined(Q_OS_WIN)
    filters << QStringLiteral("*.dll");
#elif defined(Q_OS_MAC)
    filters << QStringLiteral("*.dylib") << QStringLiteral("*.so");
#else
    filters << QStringLiteral("*.so");
#endif

    const QFileInfoList files = dir.entryInfoList(filters, QDir::Files | QDir::Readable);
    if (files.isEmpty()) {
        if (errorMessage)
            *errorMessage = QString();
        return 0;
    }

    int loaded = 0;
    for (const QFileInfo &file : files) {
        auto entry = std::make_unique<LoadedPlugin>();
        entry->library = std::make_unique<QLibrary>(file.absoluteFilePath());
        entry->info.filePath = file.absoluteFilePath();
        // 只在进程结束时释放句柄，不真正 FreeLibrary：插件可能仍有回调/线程在飞，
        // 卸载 DLL 会让那些代码段失效；两个以上插件时尤其容易在退出阶段崩溃
        entry->library->setLoadHints(QLibrary::PreventUnloadHint);

        if (!entry->library->load()) {
            entry->info.error = tr("无法加载：%1").arg(entry->library->errorString());
            m_plugins.push_back(std::move(entry));
            continue;
        }

        auto resolve = reinterpret_cast<ListeryPluginEntry>(
            entry->library->resolve("listery_plugin_v1"));
        if (resolve == nullptr) {
            entry->info.error = tr("不是 Listery 插件（缺少 listery_plugin_v1 入口）");
            m_plugins.push_back(std::move(entry));
            continue;
        }

        const ListeryPluginV1 *api = resolve();
        if (api == nullptr || api->id == nullptr || api->name == nullptr) {
            entry->info.error = tr("插件入口返回了空描述");
            m_plugins.push_back(std::move(entry));
            continue;
        }
        if (api->apiVersion < 1 || api->apiVersion > LISTERY_PLUGIN_API_VERSION) {
            entry->info.error = tr("插件接口版本 %1 与本程序不兼容（支持 1..%2）")
                                    .arg(api->apiVersion)
                                    .arg(LISTERY_PLUGIN_API_VERSION);
            m_plugins.push_back(std::move(entry));
            continue;
        }
        if (hasPlugin(QString::fromUtf8(api->id))) {
            entry->info.error = tr("插件标识 %1 已被占用").arg(QString::fromUtf8(api->id));
            m_plugins.push_back(std::move(entry));
            continue;
        }
        if (api->init == nullptr || api->beginQuery == nullptr) {
            entry->info.error = tr("插件缺少必需的 init / beginQuery 实现");
            m_plugins.push_back(std::move(entry));
            continue;
        }

        entry->api = api;
        entry->info.id = QString::fromUtf8(api->id);
        entry->info.rawName = QString::fromUtf8(api->name);
        entry->info.name = Localization::pluginText(entry->info.rawName);
        entry->info.version = QString::fromUtf8(api->version ? api->version : "");
        entry->info.rawDescription = QString::fromUtf8(api->description ? api->description : "");
        entry->info.description = Localization::pluginText(entry->info.rawDescription);
        entry->info.defaultHotkey = QString::fromUtf8(api->defaultHotkey ? api->defaultHotkey : "");
        entry->info.hotkey = entry->info.defaultHotkey;
        entry->info.hasConfigUi = api->configure != nullptr;
        // 老插件（apiVersion < 3）的描述符没有 activate 字段，必须先看版本再读，
        // 否则会越过结构体末尾读到随机内存。
        entry->info.activatable =
            api->apiVersion >= 3 && api->activate != nullptr;
        entry->info.loaded = true;
        entry->info.enabled = enabledFilter ? enabledFilter(entry->info.id) : true;

        // 禁用插件不 init：否则文件搜索这类插件仍会在后台扫描、建索引。
        if (!entry->info.enabled || initializePlugin(*entry)) {
            if (entry->info.enabled)
                ++loaded;
        } else {
            entry->info.enabled = false;
            entry->info.loaded = false;
        }
        m_plugins.push_back(std::move(entry));
    }

    return loaded;
}

bool PluginHost::initializePlugin(LoadedPlugin &plugin)
{
    if (plugin.initialized)
        return true;
    if (plugin.api == nullptr || plugin.api->init == nullptr)
        return false;

    const int rc = plugin.api->init(&m_hostTable);
    if (rc != 0) {
        plugin.info.error = tr("插件初始化失败（错误码 %1）").arg(rc);
        plugin.info.initialized = false;
        return false;
    }
    plugin.initialized = true;
    plugin.info.initialized = true;
    plugin.info.error.clear();
    return true;
}

QVector<PluginInfo> PluginHost::plugins() const
{
    QVector<PluginInfo> result;
    result.reserve(static_cast<int>(m_plugins.size()));
    for (const auto &plugin : m_plugins)
        result.append(plugin->info);
    return result;
}

PluginInfo PluginHost::info(const QString &id) const
{
    for (const auto &plugin : m_plugins) {
        if (plugin->info.id == id)
            return plugin->info;
    }
    return PluginInfo();
}

bool PluginHost::hasPlugin(const QString &id) const
{
    for (const auto &plugin : m_plugins) {
        if (plugin->info.id == id)
            return true;
    }
    return false;
}

QString PluginHost::pluginForHotkey(const QString &hotkey) const
{
    if (hotkey.isEmpty())
        return QString();
    for (const auto &plugin : m_plugins) {
        if (plugin->info.enabled && plugin->info.hotkey.compare(hotkey, Qt::CaseInsensitive) == 0)
            return plugin->info.id;
    }
    return QString();
}

void PluginHost::setEnabled(const QString &id, bool enabled)
{
    for (auto &plugin : m_plugins) {
        if (plugin->info.id != id)
            continue;

        if (!enabled) {
            // 真正停掉后台线程并释放索引，而不是只藏起入口
            if (plugin->initialized && plugin->api && plugin->api->shutdown) {
                plugin->api->shutdown();
                plugin->initialized = false;
                plugin->info.initialized = false;
            }
            plugin->info.enabled = false;
            return;
        }

        if (!plugin->info.loaded)
            return; // 加载/初始化失败过，不能启用
        if (!plugin->initialized && !initializePlugin(*plugin))
            return;
        plugin->info.enabled = true;
        return;
    }
}

void PluginHost::setHotkey(const QString &id, const QString &hotkey)
{
    for (auto &plugin : m_plugins) {
        if (plugin->info.id == id)
            plugin->info.hotkey = hotkey;
    }
}

QStringList PluginHost::registeredHotkeys() const
{
    QStringList keys;
    for (const auto &plugin : m_plugins) {
        if (plugin->info.enabled && !plugin->info.hotkey.isEmpty())
            keys.append(plugin->info.hotkey);
    }
    return keys;
}

void PluginHost::retranslate()
{
    for (auto &plugin : m_plugins) {
        plugin->info.name = Localization::pluginText(plugin->info.rawName);
        plugin->info.description = Localization::pluginText(plugin->info.rawDescription);
    }
}

quint64 PluginHost::beginQuery(const QString &id, const QString &query, int maxResults)
{
    LoadedPlugin *target = nullptr;
    for (auto &plugin : m_plugins) {
        if (plugin->info.id == id && plugin->info.loaded && plugin->info.initialized) {
            target = plugin.get();
            break;
        }
    }
    if (target == nullptr || target->api->beginQuery == nullptr)
        return 0;

    // 同一个插件的上一轮还没回来：让它尽快停止，界面只认最新序号。
    // 先在锁内收集旧请求，再在锁外调用插件（插件可能同步回调 finish，持锁调用会死锁）。
    QVector<quint64> stale;
    {
        QMutexLocker locker(&m_mutex);
        for (auto it = m_activeOwner.constBegin(); it != m_activeOwner.constEnd(); ++it) {
            if (it.value() == id)
                stale.append(it.key());
        }
    }
    for (quint64 requestId : stale) {
        if (target->api->cancelQuery)
            target->api->cancelQuery(requestId);
        // 插件不保证回调 finish：顺手丢掉它可能残留的行，避免 m_pending 无限增长
        QMutexLocker locker(&m_mutex);
        m_pending.remove(requestId);
        m_pendingQuery.remove(requestId);
        m_pendingColumns.remove(requestId);
        m_activeOwner.remove(requestId);
    }

    quint64 sequence = 0;
    {
        QMutexLocker locker(&m_mutex);
        sequence = m_nextSequence++;
        m_pendingQuery.insert(sequence, query);
        m_activeOwner.insert(sequence, id);
    }

    const QByteArray utf8 = query.toUtf8();
    const int rc = target->api->beginQuery(sequence, utf8.constData(), maxResults);
    if (rc != 0) {
        finishRequest(sequence, tr("插件拒绝了这次请求（错误码 %1）").arg(rc));
        return 0;
    }
    return sequence;
}

void PluginHost::cancel(const QString &id)
{
    for (auto &plugin : m_plugins) {
        if (plugin->info.id != id || !plugin->api)
            continue;
        if (plugin->api->cancelQuery == nullptr)
            continue;

        QVector<quint64> active;
        {
            QMutexLocker locker(&m_mutex);
            for (auto it = m_activeOwner.constBegin(); it != m_activeOwner.constEnd(); ++it) {
                if (it.value() == id)
                    active.append(it.key());
            }
        }
        for (quint64 requestId : active)
            plugin->api->cancelQuery(requestId);
    }
}

bool PluginHost::configure(const QString &id, void *nativeParentWindow)
{
    for (auto &plugin : m_plugins) {
        if (plugin->info.id == id && plugin->api && plugin->api->configure)
            return plugin->api->configure(nativeParentWindow) == 0;
    }
    return false;
}

bool PluginHost::activate(const QString &id)
{
    for (auto &plugin : m_plugins) {
        if (plugin->info.id != id || !plugin->info.enabled || !plugin->info.initialized)
            continue;
        if (plugin->api == nullptr || plugin->api->apiVersion < 3
            || plugin->api->activate == nullptr) {
            return false;
        }
        return plugin->api->activate() == 0;
    }
    return false;
}

bool PluginHost::setSort(const QString &id, const QString &columnKey, bool ascending)
{
    if (columnKey.isEmpty())
        return false;
    for (auto &plugin : m_plugins) {
        if (plugin->info.id != id || !plugin->info.initialized || plugin->api == nullptr)
            continue;
        // 先看 apiVersion 再读 setResultSort：老插件的描述符没有这个字段，
        // 直接按新布局读取会越界（apiVersion >= 2 才保证结构体完整）。
        if (plugin->api->apiVersion < 2 || plugin->api->setResultSort == nullptr)
            return false;
        const QByteArray keyUtf8 = columnKey.toUtf8();
        return plugin->api->setResultSort(keyUtf8.constData(), ascending ? 1 : 0) == 0;
    }
    return false;
}

void PluginHost::appendRow(quint64 requestId, const QString &title, const QString &subtitle,
                           const QString &badge, const QString &action,
                           const QStringList &cells)
{
    if (title.isEmpty())
        return;
    QMutexLocker locker(&m_mutex);
    m_pending[requestId].append(PluginRow{title, subtitle, badge, action, cells});
}

void PluginHost::setColumns(quint64 requestId, const QString &spec)
{
    QMutexLocker locker(&m_mutex);
    if (spec.isEmpty())
        m_pendingColumns.remove(requestId);
    else
        m_pendingColumns.insert(requestId, spec);
}

void PluginHost::finishRequest(quint64 requestId, const QString &errorMessage)
{
    QVector<PluginRow> rows;
    QString query;
    QString pluginId;
    QString columnSpec;
    {
        QMutexLocker locker(&m_mutex);
        rows = m_pending.take(requestId);
        query = m_pendingQuery.take(requestId);
        pluginId = m_activeOwner.take(requestId);
        columnSpec = m_pendingColumns.take(requestId);
    }

    QMetaObject::invokeMethod(this, "deliver", Qt::QueuedConnection,
                              Q_ARG(quint64, requestId),
                              Q_ARG(QString, pluginId),
                              Q_ARG(QString, query),
                              Q_ARG(QVector<PluginRow>, rows),
                              Q_ARG(QString, errorMessage),
                              Q_ARG(QString, columnSpec));
}

void PluginHost::deliver(quint64 sequence, QString pluginId, QString query,
                         QVector<PluginRow> rows, QString errorMessage, QString columnSpec)
{
    emit queryFinished(sequence, pluginId, query, rows, errorMessage, columnSpec);
}

void PluginHost::writeLog(int level, const QString &message)
{
    if (message.isEmpty())
        return;
    const QByteArray utf8 = message.toUtf8();
    if (level >= LISTERY_LOG_WARNING)
        qWarning("Listery[plugin]: %s", utf8.constData());
    else if (level == LISTERY_LOG_INFO)
        qInfo("Listery[plugin]: %s", utf8.constData());
    else
        qDebug("Listery[plugin]: %s", utf8.constData());
}

void PluginHost::dispatchHttp(const QVariant &request)
{
    const QVariantList parts = request.toList();
    if (parts.size() < 5)
        return;
    auto callback = reinterpret_cast<ListeryHttpCallback>(
        static_cast<quintptr>(parts.at(2).toULongLong()));
    auto userData = reinterpret_cast<void *>(
        static_cast<quintptr>(parts.at(3).toULongLong()));
    startHttpGet(parts.at(0).toString(), parts.at(1).toString(),
                 callback, userData, parts.at(4).toInt());
}

static const int kDefaultHttpTimeoutMs = 8000;

int PluginHost::startHttpGet(const QString &url,
                             const QString &headers,
                             ListeryHttpCallback callback,
                             void *userData,
                             int timeoutMs)
{
    const QUrl target = QUrl::fromUserInput(url);
    if (!target.isValid() || m_http == nullptr) {
        // 契约：返回非 0 表示无法发起，此时绝不回调（否则插件可能已释放 userData）
        return 1;
    }

#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
    const QStringList lines = headers.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
#else
    const QStringList lines = headers.split(QLatin1Char('\n'), QString::SkipEmptyParts);
#endif

    const int timeout = timeoutMs > 0 ? timeoutMs : kDefaultHttpTimeoutMs;
    const QString userAgent =
        QStringLiteral("Listery-Plugin-Host/%1").arg(QCoreApplication::applicationVersion());
    const quint64 requestId = m_http->get(target, userAgent, lines, timeout);
    m_httpPending.insert(requestId, PendingHttp{callback, userData});
    return 0;
}
