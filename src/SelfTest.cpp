#include "SelfTest.h"

#include "AppController.h"

#include "Core/AppSettings.h"
#include "Core/Database.h"
#include "Core/Localization.h"
#include "Core/PluginHost.h"
#include "Core/Pinyin.h"
#include "Core/Scanner.h"
#include "Core/SearchEngine.h"
#include "Core/SearchService.h"
#include "Core/Updater.h"
#include "Platform/DoubleCtrlDetector.h"
#include "Platform/HotkeyHook.h"
#include "Platform/WindowUtils.h"
#include "Core/QtCompat.h"
#include "Ui/LauncherWindow.h"
#include "Ui/PanelResizeGrip.h"
#include "Ui/ResultColumns.h"

#ifdef LISTERY_WITH_BREAKPAD
#  include "crashhandler.h"
#endif

#include <QAction>
#include <QApplication>
#include <QCursor>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QListView>
#include <QMenu>
#include <QMouseEvent>
#include <QScreen>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QToolButton>
#include <QWidget>
#include <QtGlobal>

#include <QDebug>

#include <cstdio>

#ifdef Q_OS_WIN
#  include <windows.h>
#  include <shlobj.h>
#endif

namespace {
int g_failures = 0;

void check(bool condition, const QString &message)
{
    qInfo().noquote() << (condition ? QStringLiteral("[PASS]") : QStringLiteral("[FAIL]")) << message;
    if (!condition)
        ++g_failures;
}

bool writeStub(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        qWarning("Listery: 写存根失败 %s：%s", qPrintable(path), qPrintable(file.errorString()));
        return false;
    }
    if (file.write("stub") <= 0) {
        qWarning("Listery: 写存根无字节写入 %s", qPrintable(path));
        return false;
    }
    return true;
}

void addRecord(Database &database, const QString &path)
{
    ExecutableRecord record;
    record.path = QDir::toNativeSeparators(path);
    record.displayName = QFileInfo(path).fileName();
    record.dir = QDir::toNativeSeparators(QFileInfo(path).absolutePath());
    record.ext = QFileInfo(path).suffix().toLower();
    record.size = 1;
    record.mtime = 1;
    database.upsertExecutable(record, 777);
}

#ifdef Q_OS_WIN
/** 用系统组件造一个真实 .lnk，供目标解析测试使用。 */
bool createShortcut(const QString &lnkPath, const QString &targetPath)
{
    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool saved = false;
    IShellLinkW *link = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_IShellLinkW, reinterpret_cast<void **>(&link)))) {
        const QString nativeTarget = QDir::toNativeSeparators(targetPath);
        const QString nativeLnk = QDir::toNativeSeparators(lnkPath);
        link->SetPath(reinterpret_cast<const wchar_t *>(nativeTarget.utf16()));
        IPersistFile *file = nullptr;
        if (SUCCEEDED(link->QueryInterface(IID_IPersistFile, reinterpret_cast<void **>(&file)))) {
            saved = SUCCEEDED(file->Save(reinterpret_cast<const wchar_t *>(nativeLnk.utf16()), TRUE));
            file->Release();
        }
        link->Release();
    }
    if (SUCCEEDED(init))
        CoUninitialize();
    return saved && QFileInfo(lnkPath).exists();
}
#endif
} // namespace

int SelfTest::run()
{
    QTemporaryDir tempDir;
    check(tempDir.isValid(), QStringLiteral("创建临时工作目录"));
    if (!tempDir.isValid())
        return 1;

    const QString root = tempDir.path();
    QDir().mkpath(root + QStringLiteral("/bin/nested"));

    writeStub(root + QStringLiteral("/bin/alpha.exe"));
    writeStub(root + QStringLiteral("/bin/beta.bat"));
    writeStub(root + QStringLiteral("/bin/gamma.sh"));
    writeStub(root + QStringLiteral("/bin/delta.txt"));
    writeStub(root + QStringLiteral("/bin/nested/epsilon.exe"));
    const QString lnkStub = root + QStringLiteral("/bin/腾讯会议.lnk");
    // 沙箱/杀软可能会拦截 .lnk 的创建（open 成功但文件不落地），落不了盘就退回到直接写记录
    const bool lnkStubOnDisk = writeStub(lnkStub) && QFileInfo::exists(lnkStub);
    if (!lnkStubOnDisk)
        qInfo().noquote() << QStringLiteral("[INFO] 当前环境不允许创建 .lnk 存根，改为直接写入索引记录");

    // ---- 1. 扫描与入库 ----
    const QString databasePath = root + QStringLiteral("/index.db");
    const QStringList extensions = QStringList() << QStringLiteral("exe")
                                                 << QStringLiteral("bat")
                                                 << QStringLiteral("sh");
    Scanner scanner(databasePath, extensions, QStringList(), false, 42,
                    QStringList() << root);
    scanner.start();
    const bool scannerFinished = scanner.wait(20000);
    check(scannerFinished, QStringLiteral("扫描线程完成（20s 内）"));

    Database database(databasePath);
    QString error;
    check(database.open(&error), QStringLiteral("打开索引库：%1").arg(error));

    if (!lnkStubOnDisk) {
        ExecutableRecord shortcut;
        shortcut.path = QDir::toNativeSeparators(lnkStub);
        shortcut.displayName = QStringLiteral("腾讯会议");
        shortcut.dir = QDir::toNativeSeparators(QFileInfo(lnkStub).absolutePath());
        shortcut.ext = QStringLiteral("lnk");
        shortcut.size = 4;
        shortcut.mtime = 1;
        Pinyin::buildSearchForms(shortcut.displayName, &shortcut.pinyin,
                                 &shortcut.pinyinInitials);
        database.beginBulk();
        database.upsertExecutable(shortcut, 42);
        database.commitBulk();
    }

    // exe/bat/sh 共 4 条 + .lnk 快捷方式 1 条（显示名去掉扩展名由扫描器负责）
    check(database.totalCount() == 5,
          QStringLiteral("索引 exe/bat/sh 与 lnk 快捷方式，共 5 条，实际 %1 条")
              .arg(database.totalCount()));
    check(!database.meta(QStringLiteral("last_scan_time")).isEmpty(),
          QStringLiteral("扫描时间写入元信息"));

    // ---- 拼音转换：全拼 / 首字母 / 多音字 ----
    QString fullPinyin;
    QString initials;
    Pinyin::buildSearchForms(QStringLiteral("腾讯会议.lnk"), &fullPinyin, &initials);
    check(fullPinyin.contains(QStringLiteral("tengxunhuiyi"))
              && initials.contains(QStringLiteral("txhy")),
          QStringLiteral("腾讯会议 生成全拼与首字母：%1 / %2").arg(fullPinyin, initials));

    Pinyin::buildSearchForms(QStringLiteral("招商银行"), &fullPinyin, &initials);
    check(fullPinyin.contains(QStringLiteral("zhaoshangyinhang")),
          QStringLiteral("多音字“行”保留 yinhang 读音：%1").arg(fullPinyin));

    Pinyin::buildSearchForms(QStringLiteral("chrome.exe"), &fullPinyin, &initials);
    check(fullPinyin.isEmpty() && initials.isEmpty(),
          QStringLiteral("纯英文名不生成拼音"));

#ifdef Q_OS_WIN
    // ---- 快捷方式目标解析：检索去重依赖索引里存下的 target ----
    {
        const QString targetExe = root + QStringLiteral("/bin/shortcut-target.exe");
        writeStub(targetExe);
        const QString shortcutPath = root + QStringLiteral("/bin/目标解析.lnk");
        if (createShortcut(shortcutPath, targetExe)) {
            const QString resolved = Scanner::resolveShortcutTarget(shortcutPath);
            check(QFileInfo(resolved).fileName().compare(QStringLiteral("shortcut-target.exe"),
                                                         Qt::CaseInsensitive) == 0,
                  QStringLiteral("解析 .lnk 目标：%1").arg(resolved));
        } else {
            qInfo().noquote() << QStringLiteral("[INFO] 当前环境无法创建 .lnk，跳过目标解析测试");
        }
    }
#endif

    // ---- 快捷方式与它指向的程序只保留一条 ----
    {
        QTemporaryDir dedupeDir;
        check(dedupeDir.isValid(), QStringLiteral("创建去重测试目录"));
        const QString dedupeRoot = dedupeDir.path();
        Database dedupeDb(dedupeRoot + QStringLiteral("/dedupe.db"));
        QString dedupeError;
        check(dedupeDb.open(&dedupeError),
              QStringLiteral("打开去重测试库：%1").arg(dedupeError));

        ExecutableRecord target;
        target.path = QDir::toNativeSeparators(dedupeRoot + QStringLiteral("/WeChat/WeChat.exe"));
        target.displayName = QStringLiteral("WeChat.exe");
        target.dir = QDir::toNativeSeparators(dedupeRoot + QStringLiteral("/WeChat"));
        target.ext = QStringLiteral("exe");
        target.size = 1;
        target.mtime = 1;

        ExecutableRecord shortcut;
        shortcut.path = QDir::toNativeSeparators(
            dedupeRoot + QStringLiteral("/Start Menu/WeChat.lnk"));
        shortcut.displayName = QStringLiteral("WeChat");
        shortcut.dir = QDir::toNativeSeparators(dedupeRoot + QStringLiteral("/Start Menu"));
        shortcut.ext = QStringLiteral("lnk");
        shortcut.target = target.path;
        shortcut.size = 1;
        shortcut.mtime = 1;

        dedupeDb.beginBulk();
        dedupeDb.upsertExecutable(target, 11);
        dedupeDb.upsertExecutable(shortcut, 11);
        dedupeDb.commitBulk();

        SearchEngine dedupeEngine(&dedupeDb);
        const QVector<SearchResult> bothHits = dedupeEngine.search(QStringLiteral("wechat"), 10);
        check(bothHits.size() == 1
                  && bothHits.first().record.ext == QStringLiteral("lnk")
                  && bothHits.first().record.target.compare(target.path, Qt::CaseInsensitive) == 0,
              QStringLiteral("快捷方式与目标同时命中时只保留快捷方式（实际 %1 条）")
                  .arg(bothHits.size()));

        // 快捷方式名字不匹配、只有 exe 名命中时，目标程序照常返回
        const QVector<SearchResult> exeOnlyHits =
            dedupeEngine.search(QStringLiteral("wechat.exe"), 10);
        check(exeOnlyHits.size() == 1
                  && exeOnlyHits.first().record.ext == QStringLiteral("exe"),
              QStringLiteral("快捷方式未命中时目标程序照常出现（实际 %1 条）")
                  .arg(exeOnlyHits.size()));
    }

    // ---- 2. 关键字检索与高亮 ----
    SearchEngine engine(&database);
    const QVector<SearchResult> alphaHits = engine.search(QStringLiteral("alpha"), 10);
    check(!alphaHits.isEmpty()
              && alphaHits.first().record.displayName.compare(QStringLiteral("alpha.exe"),
                                                              Qt::CaseInsensitive) == 0,
          QStringLiteral("关键字 alpha 命中 alpha.exe"));
    if (!alphaHits.isEmpty())
        check(alphaHits.first().highlights.size() == 5,
              QStringLiteral("高亮覆盖 5 个字符，实际 %1 个").arg(alphaHits.first().highlights.size()));

    check(engine.search(QStringLiteral("zzzzzz"), 10).isEmpty(),
          QStringLiteral("无关关键字返回空结果"));

    // ---- 中文名：汉字、全拼、首字母三种输入都要命中同一快捷方式 ----
    const QVector<SearchResult> hanziHits = engine.search(QStringLiteral("腾讯会议"), 10);
    check(!hanziHits.isEmpty()
              && hanziHits.first().record.displayName == QStringLiteral("腾讯会议"),
          QStringLiteral("汉字输入命中腾讯会议快捷方式"));

    const QVector<SearchResult> pinyinHits = engine.search(QStringLiteral("tengxunhuiyi"), 10);
    check(!pinyinHits.isEmpty()
              && pinyinHits.first().record.displayName == QStringLiteral("腾讯会议"),
          QStringLiteral("全拼 tengxunhuiyi 命中腾讯会议快捷方式"));

    const QVector<SearchResult> initialsHits = engine.search(QStringLiteral("txhy"), 10);
    check(!initialsHits.isEmpty()
              && initialsHits.first().record.displayName == QStringLiteral("腾讯会议"),
          QStringLiteral("首字母 txhy 命中腾讯会议快捷方式"));

    const QVector<SearchResult> oneCharHits = engine.search(QStringLiteral("a"), 10);
    check(!oneCharHits.isEmpty()
              && oneCharHits.first().record.displayName.compare(QStringLiteral("alpha.exe"),
                                                               Qt::CaseInsensitive) == 0,
          QStringLiteral("单字符查询走前缀匹配，命中 alpha.exe"));

    // ---- 3. 使用频次影响排序 ----
    const QString toolA = root + QStringLiteral("/bin/toolA.exe");
    const QString toolB = root + QStringLiteral("/bin/toolB.exe");
    writeStub(toolA);
    writeStub(toolB);
    database.beginBulk();
    addRecord(database, toolA);
    addRecord(database, toolB);
    database.commitBulk();

    for (int i = 0; i < 3; ++i)
        database.recordLaunch(toolB);

    const QVector<SearchResult> toolHits = engine.search(QStringLiteral("tool"), 10);
    check(toolHits.size() >= 2,
          QStringLiteral("关键字 tool 至少命中 2 条，实际 %1 条").arg(toolHits.size()));
    check(!toolHits.isEmpty()
              && toolHits.first().record.displayName.startsWith(QStringLiteral("toolB")),
          QStringLiteral("使用 3 次的 toolB 排在 toolA 前面"));

    // ---- FTS5 倒排索引随增量写入同步 ----
    if (database.ftsAvailable()) {
        const QVector<ExecutableRecord> ftsHits =
            database.searchByFts(QStringList() << QStringLiteral("toolb"), 10, false);
        check(!ftsHits.isEmpty(),
              QStringLiteral("FTS5 索引随扫描与增量写入同步（toolb 命中 %1 条）").arg(ftsHits.size()));
    } else {
        qInfo().noquote() << QStringLiteral("[INFO] 当前 SQLite 未启用 FTS5，检索自动退化为 LIKE 扫描");
    }

    // ---- 含扩展名的查询必须命中：detail=column 下短语查询会直接报错 ----
    if (database.ftsAvailable()) {
        check(!database.searchByFts(QStringList() << QStringLiteral("alpha.exe"), 10, true).isEmpty(),
              QStringLiteral("含扩展名的 FTS 查询命中 alpha.exe"));
    }

    // ---- 使用率种子：rowid 靠后的常用程序也要能进入候选 ----
    const QVector<ExecutableRecord> seedHits =
        database.searchUsageSeeds(QStringList() << QStringLiteral("tool"), 10);
    check(!seedHits.isEmpty()
              && QFileInfo(seedHits.first().path).fileName().startsWith(QStringLiteral("toolB")),
          QStringLiteral("使用率种子把常用程序排在最前（%1 条）").arg(seedHits.size()));

    const QHash<QString, UsageStat> snapshot = database.usageSnapshot();
    check(snapshot.value(QDir::toNativeSeparators(toolB)).launchCount == 3,
          QStringLiteral("使用统计快照与写入一致"));

    const QVector<SearchResult> fullNameHits = engine.search(QStringLiteral("toolb.exe"), 10);
    check(!fullNameHits.isEmpty()
              && fullNameHits.first().record.displayName.startsWith(QStringLiteral("toolB")),
          QStringLiteral("输入完整文件名 toolb.exe 精确命中"));

    // ---- 卷级别统计：智能调度据此决定下一次什么时候再扫 ----
    const int expectedVolumeCount = 4 + (lnkStubOnDisk ? 1 : 0);
    const VolumeStat rootStat = database.volumeStat(root);
    check(rootStat.exeCount == expectedVolumeCount && rootStat.lastScan > 0,
          QStringLiteral("扫描后写入卷统计：%1 条（期望 %2）")
              .arg(rootStat.exeCount).arg(expectedVolumeCount));
    check(database.countInVolume(root) == database.totalCount(),
          QStringLiteral("按路径前缀统计卷内条目：%1 条").arg(database.countInVolume(root)));

    // 只扫一个“从没装过软件”的卷：它自己的统计要记为连续空扫，其它卷的记录不能被清理
    const int beforePartial = database.totalCount();
    const QString emptyVolume = root + QStringLiteral("/other/empty-bin");
    QDir().mkpath(emptyVolume);
    Scanner emptyScanner(databasePath, extensions, QStringList(), false, 43,
                         QStringList() << emptyVolume);
    emptyScanner.start();
    check(emptyScanner.wait(20000), QStringLiteral("只扫单个卷的扫描线程完成"));

    const VolumeStat emptyStat = database.volumeStat(emptyVolume);
    check(emptyStat.exeCount == 0 && emptyStat.emptyRounds == 1 && emptyStat.lastScan > 0,
          QStringLiteral("空卷记录为连续 0 条（rounds=%1）").arg(emptyStat.emptyRounds));
    check(database.totalCount() == beforePartial,
          QStringLiteral("只扫空卷时其它卷的 %1 条记录仍然保留（扫描前 %2 条）")
              .arg(database.totalCount()).arg(beforePartial));

    // ---- 智能调度的间隔策略 ----
    const qint64 base = 720LL * 60 * 1000; // 12 小时
    VolumeStat busy;
    busy.exeCount = 1200;
    check(AppController::scanIntervalForVolume(busy, base, true) == base,
          QStringLiteral("装满程序的卷按用户配置的间隔刷新"));

    VolumeStat few;
    few.exeCount = 3;
    check(AppController::scanIntervalForVolume(few, base, true) == base * 2,
          QStringLiteral("只有零星几个程序的卷放宽到 2 倍"));

    VolumeStat none1;
    none1.exeCount = 0;
    none1.emptyRounds = 1;
    check(AppController::scanIntervalForVolume(none1, base, true) == base * 4,
          QStringLiteral("空卷第一次放宽到 4 倍（2 天）"));

    VolumeStat none3 = none1;
    none3.emptyRounds = 3;
    check(AppController::scanIntervalForVolume(none3, base, true) == base * 16,
          QStringLiteral("连续空扫 3 轮放宽到 16 倍（8 天）"));

    VolumeStat none9 = none1;
    none9.emptyRounds = 9;
    check(AppController::scanIntervalForVolume(none9, base, true) <= 14LL * 24 * 60 * 60 * 1000,
          QStringLiteral("再空扫也不会超过 14 天"));

    check(AppController::scanIntervalForVolume(none9, base, false) == base,
          QStringLiteral("关闭智能调度后所有卷一视同仁"));

    // ---- 扫描元信息 ----
    check(database.meta(QStringLiteral("scan_in_progress")).isEmpty(),
          QStringLiteral("扫描完成后清除“扫描进行中”标记"));
    check(database.meta(QStringLiteral("last_scan_error")).isEmpty(),
          QStringLiteral("成功扫描后清空上次错误"));

    // ---- 6. 拼音首字母前缀检索：输入 "wx" 必须命中 "微信" ----
    // 这是用户真实反馈的问题：开始菜单里的微信快捷方式（displayName=微信）搜不到。
    // 关键：searchByPrefix / searchByTokens 都要纳入拼音列，无论 FTS5 是否可用。
    {
        QTemporaryDir wxDir;
        const QString wxRoot = wxDir.path();
        QDir().mkpath(wxRoot + QStringLiteral("/bin"));
        const QString wechatLnk = wxRoot + QStringLiteral("/bin/微信.lnk");
        const bool onDisk = writeStub(wechatLnk);
        const QString wxDbPath = wxRoot + QStringLiteral("/wx.db");
        const QStringList wxExts = QStringList() << QStringLiteral("exe");

        {
            Scanner wxScanner(wxDbPath, wxExts, QStringList(), false, 7,
                              QStringList() << wxRoot);
            QObject::connect(&wxScanner, &Scanner::scanFinished,
                             &wxScanner, [](int found, int, bool canceled, QString err) {
                                 qInfo().noquote() << QStringLiteral("[DIAG] scanFinished found=")
                                                  << found << "canceled=" << canceled
                                                  << "err=" << err;
                             });
            wxScanner.start();
            check(wxScanner.wait(20000), QStringLiteral("wx 测试扫描线程完成"));
        }

        // 与主测试一致：open+write 可能成功但文件被沙箱/杀软拦截落不了盘，
        // 必须再用 exists 兜底判定；落不了盘时直接写一条带拼音的记录，验证检索路径本身。
        // （用户真实机器上 .lnk 能正常落盘，扫描器会把它收进索引，这里只是测试环境的降级。）
        const bool wechatOnDisk = onDisk && QFileInfo::exists(wechatLnk);

        if (!wechatOnDisk) {
            // .lnk 被沙箱拦截落不了盘时，直接写一条带拼音的记录，验证检索路径本身
            Database altDb(wxDbPath);
            QString e;
            check(altDb.open(&e), QStringLiteral("打开 wx 兜底库：%1").arg(e));
            ExecutableRecord rec;
            rec.path = QDir::toNativeSeparators(wechatLnk);
            rec.displayName = QStringLiteral("微信");
            rec.dir = QDir::toNativeSeparators(QFileInfo(wechatLnk).absolutePath());
            rec.ext = QStringLiteral("lnk");
            rec.size = 4;
            rec.mtime = 1;
            Pinyin::buildSearchForms(rec.displayName, &rec.pinyin, &rec.pinyinInitials);
            altDb.beginBulk();
            altDb.upsertExecutable(rec, 7);
            altDb.commitBulk();
        }

        Database wxDb(wxDbPath);
        QString wxErr;
        check(wxDb.open(&wxErr), QStringLiteral("打开 wx 测试库：%1").arg(wxErr));

        // 真实场景：wx 开头的 WXWork/WXDrive 占满展示区，其中 WXWork 本身还有使用记录；
        // 整词缩写命中的微信仍须排第一（kAbbrevExactBonus 要高于使用度权重上限）。
        {
            ExecutableRecord wxwork;
            wxwork.path = QDir::toNativeSeparators(
                wxRoot + QStringLiteral("/Program Files (x86)/WXWork/WXWork.exe"));
            wxwork.displayName = QStringLiteral("WXWork.exe");
            wxwork.dir = QDir::toNativeSeparators(QFileInfo(wxwork.path).absolutePath());
            wxwork.ext = QStringLiteral("exe");
            wxwork.size = 1;
            wxwork.mtime = 1;

            ExecutableRecord wxdrive = wxwork;
            wxdrive.path = QDir::toNativeSeparators(
                wxRoot + QStringLiteral("/Program Files (x86)/WXWork/WXDrive.exe"));
            wxdrive.displayName = QStringLiteral("WXDrive.exe");

            wxDb.beginBulk();
            wxDb.upsertExecutable(wxwork, 9);
            wxDb.upsertExecutable(wxdrive, 9);
            wxDb.commitBulk();
            for (int i = 0; i < 5; ++i)
                wxDb.recordLaunch(wxwork.path);
        }

        SearchEngine wxEngine(&wxDb);

        // 直接验证前缀检索覆盖拼音首字母（无需 FTS 也能命中）
        const QVector<ExecutableRecord> prefixHits = wxDb.searchByPrefix(QStringLiteral("wx"), 10);
        bool prefixOk = false;
        for (const ExecutableRecord &r : prefixHits)
            if (r.displayName == QStringLiteral("微信"))
                prefixOk = true;

        // 诊断：record 是否在库、拼音前缀能否命中
        qInfo().noquote() << QStringLiteral("[DIAG] wechatOnDisk=") << wechatOnDisk
                         << "total=" << wxDb.totalCount();
        const QVector<ExecutableRecord> byName = wxDb.searchByPrefix(QStringLiteral("微信"), 10);
        qInfo().noquote() << QStringLiteral("[DIAG] searchByPrefix(\"微信\") ->")
                         << byName.size() << "rows";
        for (const ExecutableRecord &r : byName)
            qInfo().noquote() << QStringLiteral("[DIAG]   ") << r.displayName
                             << "py=" << r.pinyin << "ini=" << r.pinyinInitials;
        qInfo().noquote() << QStringLiteral("[DIAG] searchByPrefix(\"wx\") ->")
                         << prefixHits.size() << "rows";

        check(prefixOk, QStringLiteral("searchByPrefix(\"wx\") 命中微信（拼音首字母路径）"));

        // 完整检索链路：与用户实际输入一致，首条必须是微信而不是用过的 WXWork
        const QVector<SearchResult> hits = wxEngine.search(QStringLiteral("wx"), 10);
        check(!hits.isEmpty()
                  && hits.first().record.displayName == QStringLiteral("微信"),
              QStringLiteral("输入 wx 首条为微信（缩写整词命中优先于已使用的 WXWork）"));
        bool ok = false;
        for (const SearchResult &r : hits)
            if (r.record.displayName == QStringLiteral("微信"))
                ok = true;
        check(ok, QStringLiteral("输入 wx 命中微信（完整检索链路）"));
    }

#ifdef LISTERY_WITH_BREAKPAD
    // ---- Breakpad：确认崩溃处理器已安装且能真正写出 minidump ----
    {
        const QDir crashDir(AppSettings::resolveDataDir() + QStringLiteral("/crashes"));
        const QStringList before = crashDir.entryList(QStringList() << QStringLiteral("*.dmp"),
                                                     QDir::Files);
        const bool dumped = Breakpad::CrashHandler::instance()->writeMinidump();
        const QStringList after = crashDir.entryList(QStringList() << QStringLiteral("*.dmp"),
                                                    QDir::Files);
        QString created;
        for (const QString &name : after) {
            if (!before.contains(name)) {
                created = name;
                break;
            }
        }
        check(dumped && !created.isEmpty(),
              QStringLiteral("Breakpad 写出 minidump（%1）").arg(created));
        if (!created.isEmpty())
            QFile::remove(crashDir.filePath(created));
    }
#endif

    // ---- 7. 版本比较：语义化大小比较，避开 1.2.0 被误判大于 1.10.0 的坑 ----
    {
        check(Updater::compareVersions(QStringLiteral("1.2.0"), QStringLiteral("1.10.0")) == -1,
              QStringLiteral("1.2.0 < 1.10.0（逐段比较）"));
        check(Updater::compareVersions(QStringLiteral("1.10.0"), QStringLiteral("1.2.0")) == 1,
              QStringLiteral("1.10.0 > 1.2.0"));
        check(Updater::compareVersions(QStringLiteral("1.2.0"), QStringLiteral("1.2.0")) == 0,
              QStringLiteral("相等版本返回 0"));
        check(Updater::compareVersions(QStringLiteral("2.0.0"), QStringLiteral("1.9.9")) == 1,
              QStringLiteral("主版本号优先：2.0.0 > 1.9.9"));
        check(Updater::compareVersions(QStringLiteral("1.2.0"), QStringLiteral("1.2")) == 0,
              QStringLiteral("缺省低位的版本视作 0"));
        check(Updater::stripTag(QStringLiteral("v1.2.0")) == QStringLiteral("1.2.0"),
              QStringLiteral("去掉版本号前缀 v"));
        check(Updater::compareVersions(Updater::currentVersion(), QStringLiteral("0.0.1")) >= 0,
              QStringLiteral("当前版本 %1 不低于 0.0.1").arg(Updater::currentVersion()));

        // 内置更新：能从 Release assets 里挑出 Windows 安装包；缺附件时返回空
        ReleaseInfo fake;
        ReleaseAsset zip;
        zip.name = QStringLiteral("listery-windows.zip");
        zip.browserDownloadUrl = QStringLiteral("https://example.test/listery-windows.zip");
        fake.assets.append(zip);
        check(Updater::windowsInstallerUrl(fake).isEmpty(),
              QStringLiteral("没有安装包附件时不提供内置下载链接"));
        ReleaseAsset setup;
        setup.name = Updater::windowsInstallerAssetName();
        setup.browserDownloadUrl = QStringLiteral("https://example.test/listery-windows-setup.exe");
        setup.size = 1024;
        fake.assets.append(setup);
        check(Updater::windowsInstallerUrl(fake) == setup.browserDownloadUrl,
              QStringLiteral("从 assets 中识别 Windows 安装包直链"));

        // GitHub 加速镜像：API / 资产直链都套镜像，其它域名保持原样
        check(Updater::mirroredUrl(QStringLiteral(
                  "https://api.github.com/repos/spygg/listery/releases/latest"))
                  == QStringLiteral("https://gh-proxy.org/"
                                    "https://api.github.com/repos/spygg/listery/releases/latest"),
              QStringLiteral("Releases API 套用 GitHub 加速镜像"));
        check(Updater::mirroredUrl(QStringLiteral(
                  "https://github.com/spygg/listery/releases/download/v1.9.2/"
                  "listery-windows-setup.exe"))
                  == QStringLiteral("https://gh-proxy.org/"
                                    "https://github.com/spygg/listery/releases/download/v1.9.2/"
                                    "listery-windows-setup.exe"),
              QStringLiteral("Release 资产直链套用 GitHub 加速镜像"));
        check(Updater::mirroredUrl(QStringLiteral("https://example.test/file.zip"))
                  == QStringLiteral("https://example.test/file.zip"),
              QStringLiteral("非 GitHub 地址不做镜像替换"));

        // 回归：QDir::match 会把空格当多个模式，"code cache" 曾误伤 D:\code，
        // 导致整个盘的可执行文件被 removeStale 清空
        check(!Scanner::matchesSkipPattern(QStringLiteral("code"), QStringLiteral("code cache")),
              QStringLiteral("跳过规则 \"Code Cache\" 不会误伤名为 code 的目录"));
        check(Scanner::matchesSkipPattern(QStringLiteral("code cache"), QStringLiteral("code cache")),
              QStringLiteral("多词跳过规则仍匹配同名目录"));
        check(Scanner::matchesSkipPattern(QStringLiteral("temp123"), QStringLiteral("temp*")),
              QStringLiteral("显式通配符规则仍然有效"));
    }

    // ---- 8. AppData 隐藏目录扫描：用户级应用（豆包等）装在 AppData\Local，
    //        这些目录是隐藏目录，全盘遍历进不去、开始菜单又没它们的快捷方式，
    //        必须通过 userAppDataRoots() 显式扫描。这是用户真实反馈“搜 doublao 找不到豆包”的根因。
    {
        QTemporaryDir appDataDir;
        const QString appDataRoot = appDataDir.path();
        // 模拟 C:\Users\<user>\AppData\Local\Doubao\Application\Doubao.exe
        const QString doubaoPath = appDataRoot
            + QStringLiteral("/Doubao/Application/Doubao.exe");
        QDir().mkpath(QFileInfo(doubaoPath).absolutePath());
        check(writeStub(doubaoPath), QStringLiteral("写入模拟豆包可执行文件"));

        const QString adDbPath = appDataDir.path() + QStringLiteral("/ad.db");
        const QStringList adExts = QStringList() << QStringLiteral("exe");
        Scanner adScanner(adDbPath, adExts, QStringList(), false, 11,
                          QStringList() << appDataRoot);
        adScanner.start();
        check(adScanner.wait(20000), QStringLiteral("AppData 模拟扫描线程完成"));

        Database adDb(adDbPath);
        QString adErr;
        check(adDb.open(&adErr), QStringLiteral("打开 AppData 测试库：%1").arg(adErr));
        SearchEngine adEngine(&adDb);

        // 完整检索链路：与用户实际输入一致，“doubao” 必须命中深藏在 AppData 下的 Doubao.exe
        const QVector<SearchResult> doubaoHits = adEngine.search(QStringLiteral("doubao"), 10);
        bool found = false;
        for (const SearchResult &r : doubaoHits)
            if (r.record.displayName == QStringLiteral("Doubao.exe"))
                found = true;
        check(found, QStringLiteral("搜 doubao 命中 AppData 下的 Doubao.exe"));

        // userAppDataRoots() 在 Windows 上应返回 Local / Roaming，其余平台返回空
#ifdef Q_OS_WIN
        const QStringList appDataRoots = Scanner::userAppDataRoots();
        bool hasLocal = false;
        for (const QString &r : appDataRoots) {
            const QString tail = QDir::toNativeSeparators(r);
            if (tail.endsWith(QStringLiteral("AppData\\Local"), Qt::CaseInsensitive)
                || tail.endsWith(QStringLiteral("AppData\\Roaming"), Qt::CaseInsensitive))
                hasLocal = true;
        }
        check(!appDataRoots.isEmpty() && hasLocal,
              QStringLiteral("userAppDataRoots() 返回本地 AppData（%1 条）").arg(appDataRoots.size()));
#else
        check(Scanner::userAppDataRoots().isEmpty(),
              QStringLiteral("非 Windows 平台 userAppDataRoots() 返回空"));
#endif
    }

    // ---- 8b. 定时重扫必须带上隐藏根 ----
    // 定时重扫只扫「到期的那几个卷」（Scanner 的 m_volumes 非空）。隐藏根若不同时扫，
    // 这一轮拿不到当前 generation，会被 removeStale 按卷前缀当成失效记录删掉——
    // 表现是豆包这类只有 exe、没有快捷方式的程序，装完能搜到，第一次定时刷新后就消失了。
#ifdef Q_OS_WIN
    {
        const QStringList appData = Scanner::userAppDataRoots();
        const QString volume = appData.isEmpty() ? QString() : appData.first().left(3);
        const QStringList underVolume = volume.isEmpty()
            ? QStringList()
            : Scanner::hiddenRootsFor(QStringList() << QDir::toNativeSeparators(volume));
        check(!appData.isEmpty() && underVolume.contains(appData.first()),
              QStringLiteral("按卷重扫时带上 AppData 隐藏根（共 %1 条）").arg(underVolume.size()));
        check(Scanner::hiddenRootsFor(QStringList() << QStringLiteral("Q:/")).isEmpty(),
              QStringLiteral("卷不在本轮范围内时不返回任何隐藏根"));
    }
#endif

    // ---- 4. 空查询按最近使用 ----
    const QVector<SearchResult> recentHits = engine.search(QString(), 5);
    check(!recentHits.isEmpty(),
          QStringLiteral("空查询返回最近使用列表"));
    check(!recentHits.isEmpty()
              && recentHits.first().record.displayName.startsWith(QStringLiteral("toolB")),
          QStringLiteral("空查询首项为最近使用的 toolB"));

    // ---- 5. 数据目录与弹窗形态 ----
    const QString dataDir = AppSettings::resolveDataDir();
    check(QDir(dataDir).canonicalPath() == QDir(QCoreApplication::applicationDirPath()).canonicalPath(),
          QStringLiteral("数据目录与可执行文件同目录：%1").arg(QDir::toNativeSeparators(dataDir)));

    QWidget probe;
    probe.setAttribute(Qt::WA_DontShowOnScreen, true);
    probe.resize(760, 200);
    WindowUtils::placeCenterTop(&probe);
    QScreen *screen = listeryScreenAtCursor();
    if (!screen)
        screen = QGuiApplication::primaryScreen();
    const QRect available = screen ? screen->availableGeometry() : QRect();
    const int expectedX = available.left() + (available.width() - probe.width()) / 2;
    const int expectedY = available.top() + qMax(48, available.height() * 12 / 100);
    check(qAbs(probe.x() - expectedX) <= 1 && qAbs(probe.y() - expectedY) <= 1,
          QStringLiteral("弹窗水平居中、垂直靠上（x=%1, y=%2）").arg(probe.x()).arg(probe.y()));

    SearchService service(databasePath);
    QString searchError;
    const bool serviceStarted = service.start(&searchError);
    check(serviceStarted, QStringLiteral("后台检索线程启动：%1").arg(searchError));

    LauncherWindow window(&service, 10);
    window.setQueryForPreview(QStringLiteral("zzzzzz"));
    check(window.waitForSearch(3000), QStringLiteral("异步检索在 3 秒内返回结果"));
    const int compactHeight = window.height();
    window.setQueryForPreview(QStringLiteral("alpha"));
    window.waitForSearch(3000);
    const int expandedHeight = window.height();
    window.setQueryForPreview(QString());
    const int inputOnlyHeight = window.height();
    check(compactHeight == 148,
          QStringLiteral("无候选时不展开列表，窗口高度 %1（期望 148）").arg(compactHeight));
    check(expandedHeight == 203,
          QStringLiteral("有候选时展开列表，窗口高度 %1（期望 203）").arg(expandedHeight));
    check(inputOnlyHeight == 148,
          QStringLiteral("空输入也保留状态栏，窗口高度 %1（期望 148）").arg(inputOnlyHeight));

    // ---- 窗口几何：真实“显示过”的窗口展开后必须能缩回 ----
    // 顶层窗口 show() 后，布局的 SetDefaultConstraint 会把 minimumHeight 抬到展开高度，
    // 之后 resize() 会被最小高度钳住 —— 这正是“Enter 启动后再唤起面板变高”的原因。
    LauncherWindow shownWindow(&service, 10);
    shownWindow.setAttribute(Qt::WA_DontShowOnScreen, true);
    shownWindow.show();
    shownWindow.setQueryForPreview(QStringLiteral("alpha"));
    shownWindow.waitForSearch(3000);
    const int shownExpanded = shownWindow.height();
    shownWindow.dismiss();
    shownWindow.popup();
    const int shownCompact = shownWindow.height();
    check(shownExpanded == 203,
          QStringLiteral("显示后的窗口展开到 %1（期望 203）").arg(shownExpanded));
    check(shownCompact == 148,
          QStringLiteral("展开后再唤起缩回输入框高度 %1（期望 148）").arg(shownCompact));

    // ---- 固定面板：dismiss() 保持、hideNow()/Esc 强制关闭 ----
    {
        LauncherWindow pinnedWindow(&service, 10);
        pinnedWindow.setAttribute(Qt::WA_DontShowOnScreen, true);
        pinnedWindow.setPinned(true);
        pinnedWindow.show();
        pinnedWindow.dismiss();
        check(pinnedWindow.isVisible(),
              QStringLiteral("固定模式下 dismiss() 不隐藏面板"));
        pinnedWindow.hideNow();
        check(!pinnedWindow.isVisible(),
              QStringLiteral("固定模式下 hideNow()（Esc 路径）仍能关闭面板"));
        pinnedWindow.setPinned(false);
        pinnedWindow.show();
        pinnedWindow.dismiss();
        check(!pinnedWindow.isVisible(),
              QStringLiteral("取消固定后 dismiss() 恢复“选择后隐藏”"));
        QToolButton *pinButton = pinnedWindow.findChild<QToolButton *>(QStringLiteral("pinButton"));
        check(pinButton != nullptr && pinButton->isCheckable(),
              QStringLiteral("输入框右侧存在可勾选的固定按钮"));
    }

    // ---- 表头点击排序：spec 排序键解析 + 点击发信号 ----
    {
        const QString spec = QStringLiteral("名称:0:l:name:asc") + QChar(0x1F)
                             + QStringLiteral("大小:92:r:size") + QChar(0x1F)
                             + QStringLiteral("修改日期:140:l:mtime");
        const QVector<ResultColumn> columns = parseColumnSpec(spec);
        check(columns.size() == 3
                  && columns.at(0).sortKey == QStringLiteral("name")
                  && columns.at(0).sortOrder == 1
                  && columns.at(1).sortKey == QStringLiteral("size")
                  && columns.at(1).sortOrder == 0,
              QStringLiteral("列 spec 解析排序键与当前方向（名称升序、大小未排序）"));

        ResultColumnHeader header;
        header.resize(600, ResultLayout::kColumnHeaderHeight);
        header.setColumns(columns);
        header.setSortIndicator(QStringLiteral("name"), true);
        check(header.sortKey() == QStringLiteral("name") && header.ascending(),
              QStringLiteral("表头能记录当前排序列与方向（供画箭头）"));

        int clicked = -1;
        QObject::connect(&header, &ResultColumnHeader::columnClicked,
                         [&clicked](int column) { clicked = column; });
        const QVector<QRect> cells = resultColumnRects(header.rect(), columns);
        check(cells.size() == 3, QStringLiteral("表头三列几何可计算"));
        if (cells.size() == 3) {
            const QPoint center = cells.at(1).center();
            QMouseEvent press(QEvent::MouseButtonPress, center, Qt::LeftButton,
                              Qt::LeftButton, Qt::NoModifier);
            QMouseEvent release(QEvent::MouseButtonRelease, center, Qt::LeftButton,
                                Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(&header, &press);
            QApplication::sendEvent(&header, &release);
        }
        check(clicked == 1, QStringLiteral("点击“大小”表头发出 columnClicked(1)"));

        // 拖动“名称 / 大小”边界：左列变宽、右列（固定宽度）变窄并发出新列宽
        clicked = -1;
        QVector<ResultColumn> resized;
        QObject::connect(&header, &ResultColumnHeader::columnsResized,
                         [&resized](const QVector<ResultColumn> &value, bool committed) {
                             if (committed)
                                 resized = value;
                         });
        if (cells.size() == 3) {
            const int boundary = cells.at(0).right() + 4;
            const int y = header.rect().center().y();
            const QPoint start(boundary, y);
            const QPoint moved(boundary + 30, y);
            QMouseEvent press(QEvent::MouseButtonPress, start, Qt::LeftButton,
                              Qt::LeftButton, Qt::NoModifier);
            QMouseEvent move(QEvent::MouseMove, moved, Qt::NoButton,
                             Qt::LeftButton, Qt::NoModifier);
            QMouseEvent release(QEvent::MouseButtonRelease, moved, Qt::LeftButton,
                                Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(&header, &press);
            QApplication::sendEvent(&header, &move);
            QApplication::sendEvent(&header, &release);
        }
        check(resized.size() == 3 && resized.at(0).width > columns.at(0).width
                  && resized.at(1).width < columns.at(1).width,
              QStringLiteral("拖动表头边界能改列宽并发出 columnsResized"));
        check(clicked == -1, QStringLiteral("拖动列宽不会误触发排序"));

        clicked = -1;
        ResultColumnHeader legacyHeader;
        legacyHeader.resize(600, ResultLayout::kColumnHeaderHeight);
        ResultColumn plain;
        plain.label = QStringLiteral("标题");
        legacyHeader.setColumns(QVector<ResultColumn>() << plain);
        QVector<QRect> plainCells = resultColumnRects(legacyHeader.rect(), legacyHeader.columns());
        if (!plainCells.isEmpty()) {
            const QPoint center = plainCells.first().center();
            QMouseEvent press(QEvent::MouseButtonPress, center, Qt::LeftButton,
                              Qt::LeftButton, Qt::NoModifier);
            QMouseEvent release(QEvent::MouseButtonRelease, center, Qt::LeftButton,
                                Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(&legacyHeader, &press);
            QApplication::sendEvent(&legacyHeader, &release);
        }
        check(clicked == -1, QStringLiteral("无排序键的旧列点击后不触发排序"));
    }

    // ---- 面板宽度：拖动手把调整 + 上下限钳制 + 持久化 ----
    {
        AppSettings panelSettings;
        const int originalPanelWidth = panelSettings.panelWidth();
        // 从一个确定的宽度出发，避免受上一次运行留下的配置影响
        panelSettings.setPanelWidth(760);

        LauncherWindow resizeWindow(&service, 10);
        resizeWindow.setAttribute(Qt::WA_DontShowOnScreen, true);
        resizeWindow.show();
        resizeWindow.setSettings(&panelSettings);
        resizeWindow.setQueryForPreview(QStringLiteral("alpha"));
        resizeWindow.waitForSearch(3000);

        check(resizeWindow.panelWidth() == 760,
              QStringLiteral("面板默认宽度 760（实际 %1）").arg(resizeWindow.panelWidth()));
        check(resizeWindow.width() == 760,
              QStringLiteral("窗口宽度跟随面板宽度 760（实际 %1）").arg(resizeWindow.width()));

        // 拖右边缘把手：宽度跟着鼠标走
        PanelResizeGrip *rightGrip = resizeWindow.findChild<PanelResizeGrip *>(
            QStringLiteral("panelResizeGripRight"));
        PanelResizeGrip *leftGrip = resizeWindow.findChild<PanelResizeGrip *>(
            QStringLiteral("panelResizeGripLeft"));
        check(rightGrip != nullptr && leftGrip != nullptr,
              QStringLiteral("卡片左右边缘各有一个拖拽把手"));

        if (rightGrip) {
            const int startWidth = resizeWindow.panelWidth();
            const QPoint localStart = rightGrip->rect().center();
            const QPoint globalStart = rightGrip->mapToGlobal(localStart);
            const QPoint globalMoved = globalStart + QPoint(60, 0);
            QMouseEvent press(QEvent::MouseButtonPress, localStart, globalStart, Qt::LeftButton,
                              Qt::LeftButton, Qt::NoModifier);
            QMouseEvent move(QEvent::MouseMove, localStart, globalMoved, Qt::NoButton,
                             Qt::LeftButton, Qt::NoModifier);
            QMouseEvent release(QEvent::MouseButtonRelease, localStart, globalMoved,
                                Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(rightGrip, &press);
            QApplication::sendEvent(rightGrip, &move);
            QApplication::sendEvent(rightGrip, &release);

            const int expected = qBound(LauncherWindow::minimumPanelWidth(), startWidth + 60,
                                        resizeWindow.maximumPanelWidth());
            check(resizeWindow.panelWidth() == expected,
                  QStringLiteral("拖右边缘把手把面板宽度调到 %1（期望 %2）")
                      .arg(resizeWindow.panelWidth()).arg(expected));
            check(resizeWindow.width() == expected,
                  QStringLiteral("窗口宽度同步为 %1（期望 %2）")
                      .arg(resizeWindow.width()).arg(expected));
            check(panelSettings.panelWidth() == expected,
                  QStringLiteral("松手后面板宽度写入设置（%1）").arg(panelSettings.panelWidth()));
        }

        // 拖左边缘把手：右边缘保持不动，宽度同样跟着走
        if (leftGrip) {
            const int startWidth = resizeWindow.panelWidth();
            const int rightEdgeBefore = resizeWindow.x() + resizeWindow.width();
            const QPoint localStart = leftGrip->rect().center();
            const QPoint globalStart = leftGrip->mapToGlobal(localStart);
            const QPoint globalMoved = globalStart - QPoint(40, 0);
            QMouseEvent press(QEvent::MouseButtonPress, localStart, globalStart, Qt::LeftButton,
                              Qt::LeftButton, Qt::NoModifier);
            QMouseEvent move(QEvent::MouseMove, localStart, globalMoved, Qt::NoButton,
                             Qt::LeftButton, Qt::NoModifier);
            QMouseEvent release(QEvent::MouseButtonRelease, localStart, globalMoved,
                                Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(leftGrip, &press);
            QApplication::sendEvent(leftGrip, &move);
            QApplication::sendEvent(leftGrip, &release);

            const int expected = qBound(LauncherWindow::minimumPanelWidth(), startWidth + 40,
                                        resizeWindow.maximumPanelWidth());
            check(resizeWindow.panelWidth() == expected,
                  QStringLiteral("拖左边缘把手把面板宽度调到 %1（期望 %2）")
                      .arg(resizeWindow.panelWidth()).arg(expected));
            check(resizeWindow.x() + resizeWindow.width() == rightEdgeBefore,
                  QStringLiteral("拖左边缘时右边缘保持不动"));
        }

        // 双击把手：恢复默认宽度
        if (rightGrip) {
            const QPoint localStart = rightGrip->rect().center();
            const QPoint globalStart = rightGrip->mapToGlobal(localStart);
            QMouseEvent doubleClick(QEvent::MouseButtonDblClick, localStart, globalStart,
                                    Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(rightGrip, &doubleClick);
            check(resizeWindow.panelWidth() == 760,
                  QStringLiteral("双击把手恢复默认宽度 760（实际 %1）")
                      .arg(resizeWindow.panelWidth()));
        }

        // 上下限钳制
        resizeWindow.setPanelWidth(10);
        check(resizeWindow.panelWidth() == LauncherWindow::minimumPanelWidth(),
              QStringLiteral("面板宽度下限被钳到 %1（实际 %2）")
                  .arg(LauncherWindow::minimumPanelWidth()).arg(resizeWindow.panelWidth()));
        resizeWindow.setPanelWidth(100000);
        check(resizeWindow.panelWidth() == resizeWindow.maximumPanelWidth(),
              QStringLiteral("面板宽度上限不超过屏幕（%1）").arg(resizeWindow.panelWidth()));
        check(resizeWindow.width() == resizeWindow.panelWidth(),
              QStringLiteral("钳制后窗口宽度与面板宽度一致"));

        // 面板变宽后，列视图里的弹性列（路径）跟着变宽
        QVector<ResultColumn> flexColumns;
        ResultColumn nameColumn;
        nameColumn.label = QStringLiteral("名称");
        nameColumn.sortKey = QStringLiteral("name");
        ResultColumn pathColumn;
        pathColumn.label = QStringLiteral("路径");
        pathColumn.sortKey = QStringLiteral("path");
        ResultColumn sizeColumn;
        sizeColumn.label = QStringLiteral("大小");
        sizeColumn.width = 92;
        sizeColumn.sortKey = QStringLiteral("size");
        flexColumns << nameColumn << pathColumn << sizeColumn;
        const QVector<QRect> narrowCells =
            resultColumnRects(QRect(0, 0, 700, 30), flexColumns);
        const QVector<QRect> wideCells =
            resultColumnRects(QRect(0, 0, 1300, 30), flexColumns);
        check(narrowCells.size() == 3 && wideCells.size() == 3
                  && wideCells.at(1).width() > narrowCells.at(1).width(),
              QStringLiteral("面板变宽后弹性列（路径）从 %1 加宽到 %2")
                  .arg(narrowCells.size() > 1 ? narrowCells.at(1).width() : 0)
                  .arg(wideCells.size() > 1 ? wideCells.at(1).width() : 0));

        // ---- 伸缩列：宽度 -1 声明，吃掉所有剩余空间（路径列自由拉伸）----
        const QString stretchSpec = QStringLiteral("名称:0:l:name") + QChar(0x1F)
                                    + QStringLiteral("路径:-1:l:path") + QChar(0x1F)
                                    + QStringLiteral("大小:92:r:size");
        const QVector<ResultColumn> stretchColumns = parseColumnSpec(stretchSpec);
        check(stretchColumns.size() == 3 && stretchColumns.at(1).stretch
                  && stretchColumns.at(1).width == 0,
              QStringLiteral("列 spec 宽度 -1 解析为伸缩列（stretch）"));

        // 其余列被拖成固定宽度后，面板拉宽时多出来的空间全给伸缩列
        QVector<ResultColumn> pinnedColumns = stretchColumns;
        pinnedColumns[0].width = 166;  // 用户把名称拖成了固定宽
        const QVector<QRect> pinnedNarrow =
            resultColumnRects(QRect(0, 0, 700, 30), pinnedColumns);
        const QVector<QRect> pinnedWide =
            resultColumnRects(QRect(0, 0, 1400, 30), pinnedColumns);
        const int stretchNarrow = pinnedNarrow.size() > 1 ? pinnedNarrow.at(1).width() : 0;
        const int stretchWide = pinnedWide.size() > 1 ? pinnedWide.at(1).width() : 0;
        // 预算多 700，固定列不变，伸缩列就该正好多吃 700
        check(pinnedNarrow.size() == 3 && pinnedWide.size() == 3
                  && stretchWide - stretchNarrow == 700
                  && pinnedWide.at(0).width() == pinnedNarrow.at(0).width()
                  && pinnedWide.at(2).width() == pinnedNarrow.at(2).width(),
              QStringLiteral("其余列固定后，加宽的空间全给伸缩列（%1 -> %2）")
                  .arg(stretchNarrow).arg(stretchWide));

        // 拖动伸缩列右边的边界：伸缩列不能被钉死，右列（大小）让位
        {
            ResultColumnHeader stretchHeader;
            stretchHeader.resize(600, ResultLayout::kColumnHeaderHeight);
            stretchHeader.setColumns(stretchColumns);
            QVector<ResultColumn> stretchResized;
            QObject::connect(&stretchHeader, &ResultColumnHeader::columnsResized,
                             [&stretchResized](const QVector<ResultColumn> &value, bool committed) {
                                 if (committed)
                                     stretchResized = value;
                             });
            const QVector<QRect> stretchCells =
                resultColumnRects(stretchHeader.rect(), stretchColumns);
            if (stretchCells.size() == 3) {
                const int boundary = stretchCells.at(1).right() + 4;
                const int y = stretchHeader.rect().center().y();
                const int rightWidthBefore = stretchCells.at(2).width() + 8;
                QMouseEvent press(QEvent::MouseButtonPress, QPoint(boundary, y),
                                  Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                QMouseEvent move(QEvent::MouseMove, QPoint(boundary + 40, y),
                                 Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
                QMouseEvent release(QEvent::MouseButtonRelease, QPoint(boundary + 40, y),
                                    Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
                QApplication::sendEvent(&stretchHeader, &press);
                QApplication::sendEvent(&stretchHeader, &move);
                QApplication::sendEvent(&stretchHeader, &release);
                const int rightWidthAfter =
                    stretchResized.isEmpty() ? -1 : stretchResized.at(2).width;
                check(stretchResized.size() == 3
                          && stretchResized.at(1).stretch  // 伸缩属性保留
                          && stretchResized.at(2).width < rightWidthBefore,
                      QStringLiteral("拖动伸缩列边界：伸缩列不被钉死，右列让位（%1 -> %2）")
                          .arg(rightWidthBefore).arg(rightWidthAfter));
            }
        }

        // 持久化：新窗口读设置后恢复上次拖动留下的宽度
        const int remembered = panelSettings.panelWidth();
        LauncherWindow restored(&service, 10);
        restored.setAttribute(Qt::WA_DontShowOnScreen, true);
        restored.setSettings(&panelSettings);
        check(restored.panelWidth() == remembered,
              QStringLiteral("重新打开面板时恢复上次宽度 %1（实际 %2）")
                  .arg(remembered).arg(restored.panelWidth()));

        panelSettings.setPanelWidth(originalPanelWidth);
    }

    // 连续输入两次：只允许最新一次请求的结果落进列表
    window.setQueryForPreview(QStringLiteral("alpha"));
    window.setQueryForPreview(QStringLiteral("zzzzzz"));
    check(window.waitForSearch(3000) && window.height() == 148,
          QStringLiteral("连续输入时丢弃过期的检索结果"));

    // ---- 鼠标单击结果直接运行 ----
    {
        LauncherWindow clickWindow(&service, 10);
        clickWindow.setAttribute(Qt::WA_DontShowOnScreen, true);
        clickWindow.show();
        clickWindow.setQueryForPreview(QStringLiteral("alpha"));
        clickWindow.waitForSearch(3000);

        bool launched = false;
        bool launchedAsAdmin = true;
        QString launchedPath;
        QObject::connect(&clickWindow, &LauncherWindow::launchRequested, &clickWindow,
                         [&launched, &launchedAsAdmin, &launchedPath](
                             const ExecutableRecord &record, bool asAdmin) {
                             launched = true;
                             launchedAsAdmin = asAdmin;
                             launchedPath = record.path;
                         });

        QListView *list = clickWindow.findChild<QListView *>(QStringLiteral("resultList"));
        const QModelIndex first = list != nullptr ? list->model()->index(0, 0) : QModelIndex();
        check(list != nullptr && first.isValid(),
              QStringLiteral("单击测试：结果列表存在且至少有一条结果"));
        if (list != nullptr && first.isValid()) {
            const QPoint center = list->visualRect(first).center();
            QMouseEvent press(QEvent::MouseButtonPress, center, Qt::LeftButton,
                              Qt::LeftButton, Qt::NoModifier);
            QMouseEvent release(QEvent::MouseButtonRelease, center, Qt::LeftButton,
                                Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(list->viewport(), &press);
            QApplication::sendEvent(list->viewport(), &release);
        }
        check(launched && !launchedAsAdmin && !launchedPath.isEmpty(),
              QStringLiteral("单击结果直接运行：%1").arg(launchedPath));
        clickWindow.dismiss();
    }

    SearchResult menuResult;
    menuResult.record.path = QStringLiteral("C:\\Windows\\System32\\cmd.exe");
    QAction *runAction = nullptr;
    QAction *adminAction = nullptr;
    QAction *revealAction = nullptr;
    QAction *copyAction = nullptr;
    QMenu *contextMenu = window.createResultMenu(menuResult, &runAction, &adminAction,
                                                 &revealAction, &copyAction);
    const QList<QAction *> menuActions = contextMenu ? contextMenu->actions() : QList<QAction *>();
    const bool menuOk = contextMenu != nullptr
        && menuActions.size() == 4
        && runAction != nullptr && adminAction != nullptr && revealAction != nullptr && copyAction != nullptr
        && menuActions.at(0) == runAction
        && menuActions.at(1) == adminAction
        && menuActions.at(2) == revealAction
        && menuActions.at(3) == copyAction
        && runAction->text() == QStringLiteral("执行")
        && adminAction->text() == QStringLiteral("管理员权限执行")
        && revealAction->text() == QStringLiteral("打开路径")
        && copyAction->text() == QStringLiteral("复制路径到剪贴板");
    delete contextMenu;
    check(menuOk, QStringLiteral("结果右键菜单为“执行 / 管理员权限执行 / 打开路径 / 复制路径”四项且顺序固定"));

    // ---- 6. 双击 Ctrl 状态机 ----
    DoubleCtrlDetector detector;
    detector.setIntervalMs(300);

    check(!detector.handleKey(true, true, 1000), QStringLiteral("第一次按下 Ctrl 不触发"));
    detector.handleKey(true, false, 1010);
    check(detector.handleKey(true, true, 1200), QStringLiteral("300ms 内第二次按下触发"));

    detector.reset();
    detector.handleKey(true, true, 2000);
    detector.handleKey(true, false, 2010);
    check(!detector.handleKey(true, true, 2600), QStringLiteral("超过 300ms 不触发"));

    detector.reset();
    detector.handleKey(true, true, 3000);
    detector.handleKey(false, true, 3010);
    detector.handleKey(false, false, 3020);
    detector.handleKey(true, false, 3030);
    check(!detector.handleKey(true, true, 3100),
          QStringLiteral("中间夹带其它按键（Ctrl+C）不触发"));

    detector.reset();
    detector.handleKey(true, true, 4000);
    detector.handleKey(true, false, 4010);
    check(detector.handleKey(true, true, 4100), QStringLiteral("标准双击 Ctrl 触发"));
    detector.handleKey(true, false, 4110);
    check(!detector.handleKey(true, true, 4200), QStringLiteral("连续第三次按下不重复触发"));

    detector.reset();
    detector.handleKey(true, true, 5000);
    detector.handleKey(true, false, 5010);
    detector.handleKey(true, true, 5100);
    check(!detector.handleKey(true, true, 5110), QStringLiteral("按住不放产生的重复 keydown 不触发"));

    // ---- 6.5 插件宿主与组合键 ----
    {
        const HotkeySpec altE = parseHotkey(QStringLiteral("Alt+E"));
        check(altE.valid() && altE.alt && !altE.ctrl && altE.key == Qt::Key_E,
              QStringLiteral("解析组合键 Alt+E：key=%1 alt=%2").arg(altE.key).arg(altE.alt));
        check(normalizeHotkey(QStringLiteral("alt + e")) == QStringLiteral("Alt+E"),
              QStringLiteral("热键写法归一化：%1").arg(normalizeHotkey(QStringLiteral("alt + e"))));
        check(hotkeyMatches(altE, HotkeyModifier::ModAlt, Qt::Key_E)
                  && !hotkeyMatches(altE, HotkeyModifier::ModAlt | HotkeyModifier::ModCtrl, Qt::Key_E)
                  && !hotkeyMatches(altE, HotkeyModifier::ModAlt, Qt::Key_F)
                  && !hotkeyMatches(altE, 0, Qt::Key_E),
              QStringLiteral("组合键命中判定：修饰键严格相等，多按 Ctrl 或多按其它键都不触发"));
        check(!parseHotkey(QStringLiteral("Alt+")).valid()
                  && normalizeHotkey(QStringLiteral("Ctrl+")).isEmpty()
                  && normalizeHotkey(QStringLiteral("Hello")).isEmpty(),
              QStringLiteral("无法识别的热键组合被拒绝"));
        check(AppSettings::isHotkeyDisabled(QStringLiteral("none"))
                  && !AppSettings::isHotkeyDisabled(QString())
                  && !AppSettings::isHotkeyDisabled(QStringLiteral("Alt+E")),
              QStringLiteral("热键设置区分“未设置”与“显式不占用”"));

        PluginHost host;
        const QString pluginDir = QCoreApplication::applicationDirPath()
                                  + QStringLiteral("/plugins");
        QString loadError;
        const int loaded = host.loadFromDirectory(pluginDir, &loadError);
        const QVector<PluginInfo> plugins = host.plugins();
        bool translatorFound = false;
        bool translatorLoaded = false;
        QString translatorHotkey;
        bool translatorConfig = false;
        bool frenchFound = false;
        bool frenchLoaded = false;
        QString frenchHotkey;
        bool frenchConfig = false;
        bool filesearchFound = false;
        bool filesearchLoaded = false;
        QString filesearchHotkey;
        bool screenshotFound = false;
        bool screenshotLoaded = false;
        QString screenshotHotkey;
        bool screenshotActivatable = false;
        for (const PluginInfo &info : plugins) {
            if (info.id == QStringLiteral("com.listery.translator")) {
                translatorFound = true;
                translatorLoaded = info.loaded;
                translatorHotkey = info.defaultHotkey;
                translatorConfig = info.hasConfigUi;
            } else if (info.id == QStringLiteral("com.listery.french")) {
                frenchFound = true;
                frenchLoaded = info.loaded;
                frenchHotkey = info.defaultHotkey;
                frenchConfig = info.hasConfigUi;
            } else if (info.id == QStringLiteral("com.listery.filesearch")) {
                filesearchFound = true;
                filesearchLoaded = info.loaded;
                filesearchHotkey = info.defaultHotkey;
            } else if (info.id == QStringLiteral("com.listery.screenshot")) {
                screenshotFound = true;
                screenshotLoaded = info.loaded;
                screenshotHotkey = info.defaultHotkey;
                screenshotActivatable = info.activatable;
            }
        }
        check(translatorFound,
              QStringLiteral("plugins 目录里发现翻译插件（已加载 %1 个，目录 %2）")
                  .arg(loaded).arg(pluginDir));
        check(translatorLoaded, QStringLiteral("翻译插件初始化成功"));
        check(translatorHotkey.compare(QStringLiteral("Alt+E"), Qt::CaseInsensitive) == 0,
              QStringLiteral("翻译插件默认热键为 Alt+E（实际 %1）").arg(translatorHotkey));
        check(host.pluginForHotkey(QStringLiteral("Alt+E"))
                  == QStringLiteral("com.listery.translator"),
              QStringLiteral("按热键能反查到插件"));
        check(translatorConfig, QStringLiteral("翻译插件提供插件设置（自定义查词链接）"));
        check(frenchFound, QStringLiteral("plugins 目录里发现法汉翻译插件"));
        check(frenchLoaded, QStringLiteral("法汉翻译插件初始化成功"));
        check(frenchHotkey.compare(QStringLiteral("Alt+F"), Qt::CaseInsensitive) == 0,
              QStringLiteral("法汉翻译插件默认热键为 Alt+F（实际 %1）").arg(frenchHotkey));
        check(host.pluginForHotkey(QStringLiteral("Alt+F"))
                  == QStringLiteral("com.listery.french"),
              QStringLiteral("按 Alt+F 能反查到法汉插件"));
        check(frenchConfig, QStringLiteral("法汉插件提供插件设置（自定义查词链接）"));
        check(filesearchFound, QStringLiteral("plugins 目录里发现文件搜索插件"));
        check(filesearchLoaded, QStringLiteral("文件搜索插件初始化成功"));
        check(filesearchHotkey.compare(QStringLiteral("Alt+S"), Qt::CaseInsensitive) == 0,
              QStringLiteral("文件搜索插件默认热键为 Alt+S（实际 %1）").arg(filesearchHotkey));
        check(host.pluginForHotkey(QStringLiteral("Alt+S"))
                  == QStringLiteral("com.listery.filesearch"),
              QStringLiteral("按 Alt+S 能反查到文件搜索插件"));
        check(screenshotFound, QStringLiteral("plugins 目录里发现截图插件"));
        check(screenshotLoaded, QStringLiteral("截图插件初始化成功"));
        check(screenshotHotkey.compare(QStringLiteral("Alt+C"), Qt::CaseInsensitive) == 0,
              QStringLiteral("截图插件默认热键为 Alt+C（实际 %1）").arg(screenshotHotkey));
        check(host.pluginForHotkey(QStringLiteral("Alt+C"))
                  == QStringLiteral("com.listery.screenshot"),
              QStringLiteral("按 Alt+C 能反查到截图插件"));
        check(screenshotActivatable,
              QStringLiteral("截图插件声明了 activate()，可直接拉起界面（API v3）"));
        host.setEnabled(QStringLiteral("com.listery.translator"), false);
        check(host.pluginForHotkey(QStringLiteral("Alt+E")).isEmpty(),
              QStringLiteral("禁用后热键不再命中该插件"));
        check(!host.info(QStringLiteral("com.listery.translator")).initialized,
              QStringLiteral("禁用插件会真正 shutdown（不再占用后台线程）"));
        check(host.pluginForHotkey(QStringLiteral("Alt+F"))
                  == QStringLiteral("com.listery.french"),
              QStringLiteral("禁用一个插件不影响其它插件热键"));
        host.setEnabled(QStringLiteral("com.listery.translator"), true);
        check(host.info(QStringLiteral("com.listery.translator")).initialized,
              QStringLiteral("重新启用插件会惰性 init 成功"));

        // httpGet 失败时必须不回调：旧实现同步回调会让插件二次释放 userData
        bool badUrlCallback = false;
        const int badUrlRc = host.startHttpGet(
            QStringLiteral("not a url"), QString(),
            [](void *userData, int, const char *, unsigned int, const char *) {
                *static_cast<bool *>(userData) = true;
            },
            &badUrlCallback, 1000);
        check(badUrlRc != 0 && !badUrlCallback,
              QStringLiteral("httpGet 无效地址返回失败且不回调"));

        // 真实网络查询：拿不到结果不算失败（离线/CI 无外网时只做记录）。
        // 回调必须绑定本次调用的守卫对象：若挂在 host 上，下一次查询会把结果写进
        // 已经返回的栈变量，Qt 容器赋值会破坏堆（表现为退出时 0xC0000374）
        struct QueryProbe
        {
            quint64 issued = 0;
            bool finished = false;
            QVector<PluginRow> rows;
            QString error;
        };
        auto runPluginQuery = [&host](const QString &pluginId, const QString &text,
                                      int maxRows) {
            QueryProbe probe;
            QObject guard;
            QEventLoop loop;
            QTimer timer;
            timer.setSingleShot(true);
            QObject::connect(&host, &PluginHost::queryFinished, &guard,
                             [&probe](quint64 seq, QString, QString,
                                      QVector<PluginRow> result, QString error) {
                                 if (seq != probe.issued)
                                     return;
                                 probe.rows = result;
                                 probe.error = error;
                                 probe.finished = true;
                             });
            QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
            QObject::connect(&host, &PluginHost::queryFinished, &loop, &QEventLoop::quit);

            probe.issued = host.beginQuery(pluginId, text, maxRows);
            if (probe.issued == 0) {
                probe.finished = true; // 插件没接受请求：直接跳过等待
            } else {
                timer.start(8000);
                loop.exec();
            }
            return probe;
        };

        auto checkQueryResult = [](const QueryProbe &probe, const QString &name) {
            check(probe.issued != 0, QStringLiteral("%1受理了查询请求").arg(name));
            check(probe.finished,
                  QStringLiteral("%1回调 finish 且序号一致（seq=%2）")
                      .arg(name).arg(probe.issued));
            if (!probe.rows.isEmpty()) {
                bool hasTitle = true;
                bool hasCopyAction = true;
                for (const PluginRow &row : probe.rows) {
                    if (row.title.isEmpty())
                        hasTitle = false;
                    if (!row.action.startsWith(QStringLiteral("copy:")))
                        hasCopyAction = false;
                }
                check(hasTitle && hasCopyAction,
                      QStringLiteral("%1返回 %2 条，均带标题与 copy 动作（首条：%3）")
                          .arg(name).arg(probe.rows.size()).arg(probe.rows.first().title));
            } else {
                qInfo().noquote() << QStringLiteral("[INFO] %1本次没有返回结果（%2），"
                                                     "离线或被限流时属正常")
                                         .arg(name)
                                         .arg(probe.error.isEmpty() ? QStringLiteral("无错误信息")
                                                                    : probe.error);
            }
        };

        if (translatorLoaded)
            checkQueryResult(runPluginQuery(QStringLiteral("com.listery.translator"),
                                            QStringLiteral("hello"), 5),
                             QStringLiteral("翻译插件"));
        if (frenchLoaded)
            checkQueryResult(runPluginQuery(QStringLiteral("com.listery.french"),
                                            QStringLiteral("bonjour"), 5),
                             QStringLiteral("法汉插件"));

        // 面板插件模式：进入后提示语改变，Esc 后回到程序模式
        LauncherWindow window(nullptr, 10);
        window.setAttribute(Qt::WA_DontShowOnScreen, true);
        window.setPluginHost(&host);
        window.beginPluginSession(QStringLiteral("com.listery.translator"),
                                  QStringLiteral("英汉翻译"),
                                  QStringLiteral("输入要翻译的内容"));
        check(window.mode() == LauncherMode::Plugin, QStringLiteral("面板进入插件模式"));
        window.endPluginSession();
        check(window.mode() == LauncherMode::Programs, QStringLiteral("退出插件模式回到程序模式"));
    }

    // ---- 7. 全局键盘钩子 ----
#ifdef Q_OS_WIN
    GlobalHotkeys hook;
    hook.setIntervalMs(300);
    hook.start();
    QThread::msleep(500);
    const bool hookRunning = hook.isRunning();
    hook.requestStop();
    hook.wait(2000);
    check(hookRunning, QStringLiteral("WH_KEYBOARD_LL 全局钩子安装成功并保持运行"));
#else
    // 非 Windows 平台：全局钩子分别走 XRecord / CGEventTap，校验“可用性判断”与运行环境一致
    const bool supported = GlobalHotkeys::isSupported();
#  if defined(Q_OS_LINUX)
    const bool expectSupported = !qEnvironmentVariableIsEmpty("DISPLAY")
        && qEnvironmentVariable("XDG_SESSION_TYPE").compare(QStringLiteral("wayland"), Qt::CaseInsensitive) != 0;
    check(supported == expectSupported,
          QStringLiteral("Linux 全局钩子可用性与 DISPLAY/Wayland 判断一致（当前 %1）")
              .arg(supported ? QStringLiteral("可用") : QStringLiteral("不可用")));
#  else
    check(supported, QStringLiteral("macOS 全局钩子可用"));
#  endif
#endif

    // ---- 8. 界面语言 ----
    {
        const QStringList languages = Localization::availableLanguages();
        check(languages.contains(QStringLiteral("en")) && languages.contains(QStringLiteral("fr"))
                  && languages.contains(QStringLiteral("zh_CN"))
                  && languages.contains(QStringLiteral("zh_TW")),
              QStringLiteral("支持简体 / 繁体 / 英文 / 法文四种界面语言"));

        const QString previous = Localization::current();
        check(Localization::install(QStringLiteral("en")),
              QStringLiteral("切换到英文（语言包已嵌入 exe）"));
        check(QCoreApplication::translate("LauncherWindow", "没有结果")
                  == QStringLiteral("No results"),
              QStringLiteral("英文翻译生效：%1")
                  .arg(QCoreApplication::translate("LauncherWindow", "没有结果")));
        check(Localization::pluginText(QStringLiteral("文件搜索"))
                  == QStringLiteral("File Search"),
              QStringLiteral("插件名跟随英文界面：%1")
                  .arg(Localization::pluginText(QStringLiteral("文件搜索"))));
        check(Localization::pluginText(QStringLiteral("截图"))
                  == QStringLiteral("Screenshot"),
              QStringLiteral("截图插件名跟随英文界面：%1")
                  .arg(Localization::pluginText(QStringLiteral("截图"))));
        check(QCoreApplication::translate("AppController", "%1（%2）")
                  == QStringLiteral("%1 (%2)"),
              QStringLiteral("托盘插件菜单的热键格式跟随语言"));

        Localization::install(QStringLiteral("zh_TW"));
        check(QCoreApplication::translate("SettingsDialog", "保存") == QStringLiteral("儲存"),
              QStringLiteral("繁体翻译生效：%1")
                  .arg(QCoreApplication::translate("SettingsDialog", "保存")));
        check(Localization::pluginText(QStringLiteral("英汉翻译"))
                  == QStringLiteral("英漢翻譯"),
              QStringLiteral("插件名跟随繁体界面：%1")
                  .arg(Localization::pluginText(QStringLiteral("英汉翻译"))));

        Localization::install(previous);
        check(Localization::current() == previous,
              QStringLiteral("切回原语言：%1").arg(previous));
    }

    qInfo().noquote() << QStringLiteral("自检结束：%1（失败 %2 项）")
                             .arg(g_failures == 0 ? QStringLiteral("全部通过") : QStringLiteral("存在失败"))
                             .arg(g_failures);
    return g_failures == 0 ? 0 : 1;
}
