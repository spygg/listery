#pragma once

#include "Core/SearchEngine.h"
#include "listery_plugin_api.h"

#include <QHash>
#include <QMap>
#include <QMetaType>
#include <QMutex>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVector>

#include <functional>
#include <memory>
#include <vector>

class HttpClient;

/**
 * 插件宿主：加载插件动态库、分发查询、把结果安全地送回 GUI 线程。
 *
 * 线程模型：插件可以在任何线程调用 addResult / finish（翻译插件在网络回调里调用，
 * 也就是主线程），宿主内部加锁累积，结束时通过队列连接切回 GUI 线程再发信号。
 * 插件不链接 Qt：网络请求由宿主的 httpGet 代劳，因此插件不需要 OpenSSL，
 * 也不会因为主程序用静态 Qt 而出现“两份 Qt 实例”的问题。
 */
struct PluginRow
{
    QString title;
    QString subtitle;
    QString badge;
    QString action;
    /** 列视图下与表头等长的单元格文本；为空表示这行用经典两行样式。 */
    QStringList cells;
};

struct PluginInfo
{
    QString id;
    QString name;
    QString version;
    QString description;
    /** 插件描述符里的原文（简体中文）；切换语言时用它重新查表。 */
    QString rawName;
    QString rawDescription;
    QString filePath;
    QString defaultHotkey;
    /** 当前生效的热键（用户改过就用用户的，否则用插件默认值）。 */
    QString hotkey;
    bool enabled = true;
    /** 动态库与入口可用（不代表已经 init 运行）。 */
    bool loaded = false;
    /** init() 已成功，线程与查询接口可用；禁用后为 false。 */
    bool initialized = false;
    QString error;
    bool hasConfigUi = false;
    /** 插件提供 activate()：热键/托盘菜单可直接拉起自己的界面，不进入查询面板。 */
    bool activatable = false;
};

Q_DECLARE_METATYPE(PluginRow)
Q_DECLARE_METATYPE(QVector<PluginRow>)

class PluginHost : public QObject
{
    Q_OBJECT

public:
    explicit PluginHost(QObject *parent = nullptr);
    ~PluginHost() override;

    /**
     * 扫描目录加载插件（Windows: *.dll，Linux: *.so，macOS: *.dylib）。返回成功初始化数量。
     * enabledFilter 为空的插件不会 init：文件搜索这类插件不会在禁用时后台扫描。
     */
    int loadFromDirectory(const QString &directory, QString *errorMessage = nullptr,
                          const std::function<bool(const QString &)> &enabledFilter = {});

    QVector<PluginInfo> plugins() const;
    PluginInfo info(const QString &id) const;
    bool hasPlugin(const QString &id) const;
    /** 面板模式需要：第一个启用且热键等于 hotkey 的插件。 */
    QString pluginForHotkey(const QString &hotkey) const;

    void setEnabled(const QString &id, bool enabled);
    void setHotkey(const QString &id, const QString &hotkey);
    QStringList registeredHotkeys() const;
    /** 界面语言变化后，用插件原文重新生成显示名与说明。 */
    void retranslate();

    /** 发起一次插件查询，返回序号（与 SearchService 的序号语义一致）。 */
    quint64 beginQuery(const QString &id, const QString &query, int maxResults = 12);
    void cancel(const QString &id);

    /** 打开插件自带的设置界面（无界面则返回 false）。 */
    bool configure(const QString &id, void *nativeParentWindow);

    /**
     * 直接激活插件（截图、录屏这类自带界面的工具）。
     * 只有 apiVersion >= 3 且提供 activate() 的插件才支持；返回 false 时调用方可回退到查询会话。
     */
    bool activate(const QString &id);

    /**
     * 把表头点击转换给插件（列视图排序）。
     * 插件未声明 setResultSort（老插件）时返回 false，宿主保持表头箭头不变。
     */
    bool setSort(const QString &id, const QString &columnKey, bool ascending);

    // ---- 以下四个是 C ABI 回调的落点，普通调用方不要直接用 ----
    void appendRow(quint64 requestId, const QString &title, const QString &subtitle,
                   const QString &badge, const QString &action,
                   const QStringList &cells = QStringList());
    /** 插件声明本次查询的列定义（原始 spec 字符串，由界面解析）。 */
    void setColumns(quint64 requestId, const QString &spec);
    void finishRequest(quint64 requestId, const QString &errorMessage);
    void writeLog(int level, const QString &message);
    int startHttpGet(const QString &url, const QString &headers,
                     ListeryHttpCallback callback, void *userData, int timeoutMs);

signals:
    void queryFinished(quint64 sequence, QString pluginId, QString query,
                       QVector<PluginRow> rows, QString errorMessage, QString columnSpec);

private slots:
    void deliver(quint64 sequence, QString pluginId, QString query,
                 QVector<PluginRow> rows, QString errorMessage, QString columnSpec);
    /** 非主线程发起的 httpGet 会排队到这里，由主线程真正发请求。 */
    void dispatchHttp(const QVariant &request);

private:
    struct LoadedPlugin;
    bool initializePlugin(LoadedPlugin &plugin);

    /** 宿主能力表必须是常驻对象：插件在 init() 里保存的是这个指针。 */
    ListeryHostV1 m_hostTable;
    std::vector<std::unique_ptr<LoadedPlugin>> m_plugins;
    QMap<quint64, QString> m_activeOwner;   // requestId -> plugin id（仅用于排查）

    /** 插件发起的 HTTP 请求：完成时按序号找回 C 回调。 */
    struct PendingHttp
    {
        ListeryHttpCallback callback = nullptr;
        void *userData = nullptr;
    };
    HttpClient *m_http = nullptr;
    QHash<quint64, PendingHttp> m_httpPending;
    QHash<quint64, QVector<PluginRow>> m_pending;
    QHash<quint64, QString> m_pendingQuery;
    /** requestId -> 插件声明的列定义（空表示经典两行样式）。 */
    QHash<quint64, QString> m_pendingColumns;
    quint64 m_nextSequence = 1;
    QMutex m_mutex;
};
