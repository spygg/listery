#include "file_scanner.h"
#include "platform.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <string>
#include <vector>

namespace filesearch {
namespace {

bool isUnderOrEqual(const std::wstring &lowerPath, const std::wstring &lowerRoot)
{
    if (lowerRoot.empty() || lowerPath.size() < lowerRoot.size())
        return false;
    if (lowerPath.compare(0, lowerRoot.size(), lowerRoot) != 0)
        return false;
    if (lowerPath.size() == lowerRoot.size())
        return true;
    if (platform::isPathSeparator(lowerRoot.back()))
        return true;
    return platform::isPathSeparator(lowerPath[lowerRoot.size()]);
}

bool isUnderOrEqualNoCase(const std::wstring &path, const std::wstring &lowerRoot)
{
    if (lowerRoot.empty() || path.size() < lowerRoot.size())
        return false;
    for (size_t i = 0; i < lowerRoot.size(); ++i) {
        if (platform::lowerWideChar(path[i]) != lowerRoot[i])
            return false;
    }
    if (path.size() == lowerRoot.size())
        return true;
    if (platform::isPathSeparator(lowerRoot.back()))
        return true;
    return platform::isPathSeparator(path[lowerRoot.size()]);
}

bool isExcludedPath(const std::wstring &path, const std::vector<std::wstring> &prefixes)
{
    if (prefixes.empty())
        return false;
    // 避免为每个目录复制并小写整条路径（几十万次分配）
    for (const std::wstring &prefix : prefixes) {
        if (isUnderOrEqualNoCase(path, prefix))
            return true;
    }
    return false;
}

} // namespace

bool scanFileSystem(const ScanConfig &config, Index &out, std::atomic<bool> &stop,
                    const ScanLog &log)
{
    std::vector<FileEntry> rawFiles;
    std::vector<DirEntry> dirs;
    std::vector<char> dirNames;
    std::vector<Signature256> dirSigs;
    std::vector<char> rawNames;
    rawFiles.reserve(1u << 18);
    rawNames.reserve(1u << 22);
    dirs.reserve(1u << 14);
    dirNames.reserve(1u << 20);
    dirSigs.reserve(1u << 14);

    std::vector<std::wstring> excludeNames = config.excludeNames;
    std::sort(excludeNames.begin(), excludeNames.end());
    excludeNames.erase(std::unique(excludeNames.begin(), excludeNames.end()), excludeNames.end());

    std::vector<std::wstring> excludePrefixes = config.excludePrefixes;
    std::sort(excludePrefixes.begin(), excludePrefixes.end());

    auto addDirectory = [&dirs, &dirNames, &dirSigs](const std::wstring &path, uint32_t parent,
                                                      uint16_t depth) -> uint32_t {
        const std::string utf8 = wideToUtf8(path);
        if (utf8.empty() || utf8.size() > 65535)
            return kInvalidIndex;

        // 子目录只保存叶子名，完整路径由 parent 链拼出来；根目录保存完整根路径。
        std::string leaf;
        if (parent == kInvalidIndex) {
            leaf = utf8;
        } else {
            const std::string wideLeaf = wideToUtf8(platform::leafName(path));
            leaf = wideLeaf.empty() ? utf8 : wideLeaf;
        }
        if (leaf.size() > 65535)
            return kInvalidIndex;

        DirEntry entry;
        entry.nameOff = static_cast<uint32_t>(dirNames.size());
        entry.nameLen = static_cast<uint16_t>(leaf.size());
        entry.depth = depth;
        entry.parent = parent;
        dirNames.insert(dirNames.end(), leaf.begin(), leaf.end());
        dirSigs.push_back(textSignature256(utf8.data(), utf8.size()));
        dirs.push_back(entry);
        return static_cast<uint32_t>(dirs.size() - 1);
    };

    struct Pending
    {
        std::wstring path;
        uint32_t dirId = kInvalidIndex;
        uint16_t depth = 0;
    };
    std::vector<Pending> stack;

    // 去掉互相包含的根目录：D:\ 已经覆盖 D:\Projects，不需要扫两遍。
    std::vector<std::wstring> roots = config.roots;
    std::sort(roots.begin(), roots.end(), [](const std::wstring &a, const std::wstring &b) {
        return a.size() < b.size();
    });
    std::vector<std::wstring> rootKeys;
    std::vector<std::wstring> effectiveRoots;
    for (const std::wstring &root : roots) {
        if (root.empty())
            continue;
        const std::wstring key = platform::lowerWide(platform::normalizeSeparators(root));
        bool covered = false;
        for (const std::wstring &existing : rootKeys) {
            if (isUnderOrEqual(key, existing)) {
                covered = true;
                break;
            }
        }
        if (covered)
            continue;
        rootKeys.push_back(key);
        effectiveRoots.push_back(root);
    }

    // 补充根不参与“被上层根覆盖”的去重：AppData / ~/.local/share 正是被用户目录包含、
    // 却又因为隐藏属性/排除名无法从上往下遍历到的典型。只按完整路径去重。
    std::vector<std::wstring> scanRoots = effectiveRoots;
    std::vector<std::wstring> scanKeys;
    scanKeys.reserve(scanRoots.size());
    for (const std::wstring &root : scanRoots)
        scanKeys.push_back(platform::lowerWide(platform::normalizeSeparators(root)));
    for (const std::wstring &root : config.extraRoots) {
        if (root.empty() || isExcludedPath(root, excludePrefixes))
            continue;
        const std::wstring key = platform::lowerWide(platform::normalizeSeparators(root));
        if (std::find(scanKeys.begin(), scanKeys.end(), key) != scanKeys.end())
            continue;
        scanKeys.push_back(key);
        scanRoots.push_back(root);
    }

    uint64_t scannedFiles = 0;
    uint64_t scannedDirs = 0;
    uint64_t accessErrors = 0;
    auto lastLog = std::chrono::steady_clock::now();

    for (const std::wstring &root : scanRoots) {
        if (stop.load())
            return false;
        if (!platform::isDirectory(root)) {
            ++accessErrors;
            if (log)
                log("跳过不可访问的根目录：" + wideToUtf8(root));
            continue;
        }
        const uint32_t rootId = addDirectory(root, kInvalidIndex, 0);
        if (rootId == kInvalidIndex)
            continue;
        stack.push_back(Pending{root, rootId, 0});
        ++scannedDirs;
    }

    while (!stack.empty()) {
        if (stop.load())
            return false;

        Pending current = std::move(stack.back());
        stack.pop_back();

        platform::DirectoryIterator iterator;
        std::string iteratorError;
        if (!iterator.open(current.path, &iteratorError)) {
            ++accessErrors;
            if (log && !iteratorError.empty())
                log("目录访问失败：" + wideToUtf8(current.path) + "：" + iteratorError);
            continue;
        }

        platform::DirEntryInfo info;
        for (;;) {
            iteratorError.clear();
            if (!iterator.next(info, &iteratorError)) {
                if (!iteratorError.empty()) {
                    ++accessErrors;
                    if (log)
                        log("目录读取失败：" + wideToUtf8(current.path) + "：" + iteratorError);
                }
                break;
            }
            if (info.name.empty())
                continue;
            if (info.isDirectory && info.reparsePoint)
                continue; // junction / symlink 目录可能成环
            if (!config.includeHidden && info.hidden)
                continue;

            if (info.isDirectory) {
                const std::wstring lowerName = platform::lowerWide(info.name);
                if (std::binary_search(excludeNames.begin(), excludeNames.end(), lowerName))
                    continue;

                const std::wstring full = platform::joinPath(current.path, info.name);
                if (isExcludedPath(full, excludePrefixes))
                    continue;

                const uint16_t childDepth = static_cast<uint16_t>(current.depth + 1);
                const uint32_t dirId = addDirectory(full, current.dirId, childDepth);
                if (dirId == kInvalidIndex)
                    continue;
                stack.push_back(Pending{full, dirId, childDepth});
                ++scannedDirs;
            } else {
                const std::string utf8 = wideToUtf8(info.name);
                if (utf8.empty() || utf8.size() > 65535)
                    continue;

                FileEntry entry;
                entry.nameOff = static_cast<uint32_t>(rawNames.size());
                entry.meta = utf8.size() >= 255 ? 255 : static_cast<uint8_t>(utf8.size());
                entry.dirId = current.dirId;
                setFileSize(entry, info.size);
                entry.mtime = info.mtime;
                entry.ctime = info.ctime;
                rawNames.insert(rawNames.end(), utf8.begin(), utf8.end());
                if (utf8.size() >= 255)
                    rawNames.push_back('\0');
                rawFiles.push_back(entry);
                ++scannedFiles;

                if ((scannedFiles & 0x3FFFu) == 0) {
                    const auto now = std::chrono::steady_clock::now();
                    if (now - lastLog > std::chrono::seconds(2)) {
                        lastLog = now;
                        if (log)
                            log("扫描中：" + std::to_string(scannedFiles) + " 个文件，"
                                + std::to_string(scannedDirs) + " 个目录");
                    }
                }
            }

            if ((scannedFiles & 0xFFFFu) == 0 && stop.load())
                break;
        }
        iterator.close();
    }

    if (stop.load())
        return false;

    if (log)
        log("遍历完成：" + std::to_string(scannedFiles) + " 个文件，"
            + std::to_string(scannedDirs) + " 个目录，"
            + std::to_string(accessErrors) + " 个目录访问失败");

    finalizeIndex(out, std::move(rawFiles), std::move(dirs), std::move(rawNames),
                  std::move(dirNames), std::move(dirSigs));
    out.builtAt = static_cast<uint64_t>(std::time(nullptr));
    return true;
}

} // namespace filesearch
