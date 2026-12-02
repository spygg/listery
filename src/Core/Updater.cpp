#include "Core/Updater.h"

#include "Core/HttpClient.h"
#include "Core/QtCompat.h"

#ifndef LISTERY_VERSION
#define LISTERY_VERSION "0.0.0"
#endif

#include <QDesktopServices>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUrl>

namespace {
/**
 * GitHub 加速镜像。
 *
 * 国内直连 github.com 下载 Release 资产常被限速到几十 KB/s（12 MB 的安装包
 * 要几分钟，必然撞上 120 秒下载超时）；api.github.com 也可能被阻断。
 * 这里选用实测最快且同时支持 API 与资产下载的 gh-proxy.org：
 *   - API：    https://gh-proxy.org/https://api.github.com/...
 *   - 资产：   https://gh-proxy.org/https://github.com/...
 */
const char *kGitHubMirror = "https://gh-proxy.org/";

bool isGitHubUrl(const QString &url)
{
    return url.startsWith(QStringLiteral("https://github.com/"), Qt::CaseInsensitive)
        || url.startsWith(QStringLiteral("https://api.github.com/"), Qt::CaseInsensitive)
        || url.startsWith(QStringLiteral("https://raw.githubusercontent.com/"),
                          Qt::CaseInsensitive);
}

/** 把 "1.2.0" 拆成数字段，便于逐段比较。 */
QVector<int> parseVersionParts(const QString &version)
{
    QVector<int> parts;
    for (const QString &piece : version.split(QLatin1Char('.'), LISTERY_SKIP_EMPTY_PARTS)) {
        bool ok = false;
        const int value = piece.toInt(&ok);
        parts.append(ok ? value : 0);
    }
    return parts;
}
} // namespace

Updater::Updater(QObject *parent)
    : QObject(parent)
    , m_http(new HttpClient(this))
{
    connect(m_http, &HttpClient::finished, this, &Updater::onHttpFinished);
    connect(m_http, &HttpClient::downloadProgress, this, &Updater::onDownloadProgress);
    connect(m_http, &HttpClient::downloadFinished, this, &Updater::onDownloadFinished);
}

Updater::~Updater() = default;

QString Updater::currentVersion()
{
    return QStringLiteral(LISTERY_VERSION);
}

QString Updater::stripTag(const QString &tag)
{
    QString value = tag.trimmed();
    if (value.startsWith(QLatin1Char('v'), Qt::CaseInsensitive)
        || value.startsWith(QLatin1Char('V')))
        value = value.mid(1);
    return value;
}

int Updater::compareVersions(const QString &a, const QString &b)
{
    const QVector<int> pa = parseVersionParts(a);
    const QVector<int> pb = parseVersionParts(b);
    const int n = qMax(pa.size(), pb.size());
    for (int i = 0; i < n; ++i) {
        const int va = i < pa.size() ? pa.at(i) : 0;
        const int vb = i < pb.size() ? pb.at(i) : 0;
        if (va != vb)
            return va > vb ? 1 : -1;
    }
    return 0;
}

QString Updater::mirroredUrl(const QString &url)
{
    if (!isGitHubUrl(url))
        return url;
    return QString::fromLatin1(kGitHubMirror) + url;
}

void Updater::checkForUpdates(const QString &apiUrl)
{
    m_checkQueue.clear();
    if (apiUrl.isEmpty() || !m_http)
        return;

    // 镜像优先；镜像不可用时再直连兜底
    const QString mirrored = mirroredUrl(apiUrl);
    if (mirrored != apiUrl)
        m_checkQueue.append(mirrored);
    m_checkQueue.append(apiUrl);
    startNextCheck();
}

void Updater::startNextCheck()
{
    if (!m_http || m_checkQueue.isEmpty())
        return;

    // GitHub API 要求带 UA，否则 403；Cache-Control 避免代理返回陈旧结果
    m_checkRequestId =
        m_http->get(QUrl::fromUserInput(m_checkQueue.takeFirst()),
                    QStringLiteral("Listery/%1 (update-check)").arg(currentVersion()),
                    QStringList() << QStringLiteral("Cache-Control: no-cache"), 10000);
}

void Updater::openUrl(const QString &url)
{
    if (!url.isEmpty())
        QDesktopServices::openUrl(QUrl::fromUserInput(url));
}

void Updater::onHttpFinished(quint64 requestId, int status, const QByteArray &body,
                             const QString &error)
{
    if (requestId != m_checkRequestId)
        return; // 已有更新的检查请求，丢弃这次迟到的结果

    // 网络 / HTTP 错误才换下一个地址；JSON 解析失败换地址也没用
    if ((!error.isEmpty() || status != 200) && !m_checkQueue.isEmpty()) {
        startNextCheck();
        return;
    }

    if (!error.isEmpty()) {
        emit checkFailed(error);
        return;
    }
    if (status != 200) {
        emit checkFailed(status > 0
                             ? QStringLiteral("服务器返回 HTTP %1").arg(status)
                             : QStringLiteral("服务器没有返回内容"));
        return;
    }

    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(body, &parseError);
    if (doc.isNull() || !doc.isObject()) {
        emit checkFailed(parseError.errorString());
        return;
    }

    const QJsonObject root = doc.object();
    const QString tag = root.value(QStringLiteral("tag_name")).toString();
    if (tag.isEmpty()) {
        emit checkFailed(QStringLiteral("响应中缺少 tag_name（可能不是 Releases API）"));
        return;
    }

    ReleaseInfo release;
    release.tag = tag;
    release.version = stripTag(tag);
    release.name = root.value(QStringLiteral("name")).toString();
    release.htmlUrl = root.value(QStringLiteral("html_url")).toString();
    release.body = root.value(QStringLiteral("body")).toString();
    release.publishedAt = root.value(QStringLiteral("published_at")).toString();
    release.prerelease = root.value(QStringLiteral("prerelease")).toBool();

    const QJsonArray assets = root.value(QStringLiteral("assets")).toArray();
    for (const QJsonValue &value : assets) {
        if (!value.isObject())
            continue;
        const QJsonObject asset = value.toObject();
        ReleaseAsset item;
        item.name = asset.value(QStringLiteral("name")).toString();
        item.browserDownloadUrl = asset.value(QStringLiteral("browser_download_url")).toString();
        item.size = static_cast<qint64>(asset.value(QStringLiteral("size")).toDouble());
        if (!item.name.isEmpty() && !item.browserDownloadUrl.isEmpty())
            release.assets.append(item);
    }

    const QString current = currentVersion();
    if (compareVersions(release.version, current) > 0)
        emit updateAvailable(release, current);
    else
        emit upToDate(current);
}

QString Updater::windowsInstallerAssetName()
{
    return QStringLiteral("listery-windows-setup.exe");
}

QString Updater::windowsInstallerUrl(const ReleaseInfo &release)
{
    const QString wanted = windowsInstallerAssetName().toLower();
    for (const ReleaseAsset &asset : release.assets) {
        if (asset.name.toLower() == wanted)
            return asset.browserDownloadUrl;
    }
    return QString();
}

bool Updater::downloadInstaller(const QString &downloadUrl, const QString &targetPath)
{
    if (!m_http || downloadUrl.isEmpty() || targetPath.isEmpty())
        return false;

    m_downloadTarget = targetPath;
    m_downloadQueue.clear();
    // 安装包走镜像通常比直连快一个数量级；镜像失败再回退直连
    const QString mirrored = mirroredUrl(downloadUrl);
    if (mirrored != downloadUrl)
        m_downloadQueue.append(mirrored);
    m_downloadQueue.append(downloadUrl);
    startNextDownload();
    return true;
}

void Updater::startNextDownload()
{
    if (!m_http || m_downloadQueue.isEmpty())
        return;
    m_downloadRequestId =
        m_http->downloadToFile(QUrl::fromUserInput(m_downloadQueue.takeFirst()),
                               QStringLiteral("Listery/%1 (update-download)").arg(currentVersion()),
                               m_downloadTarget, 120000);
}

void Updater::onDownloadProgress(quint64 requestId, qint64 received, qint64 total)
{
    if (requestId != m_downloadRequestId)
        return;
    emit downloadProgress(received, total);
}

void Updater::onDownloadFinished(quint64 requestId, const QString &filePath, const QString &error)
{
    if (requestId != m_downloadRequestId)
        return; // 已有更新的下载请求，丢弃这次迟到的结果

    if (!error.isEmpty() && !m_downloadQueue.isEmpty()) {
        startNextDownload();
        return;
    }
    emit downloadFinished(filePath, error);
}
