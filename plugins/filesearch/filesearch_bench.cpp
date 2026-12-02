/*
 * filesearch_bench：文件搜索索引的开发基准工具。
 *
 * 用法：
 *   filesearch_bench [root ...] [--query 关键字] [--iterations N] [--save 文件] [--load 文件]
 *
 * 不带 root 时扫描当前目录。输出扫描耗时、索引内存占用以及每次检索的耗时。
 */

#include "file_index.h"
#include "file_scanner.h"
#include "platform.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <string>
#include <vector>

namespace {

double elapsedMs(std::chrono::steady_clock::time_point start,
                 std::chrono::steady_clock::time_point end)
{
    return std::chrono::duration<double, std::milli>(end - start).count();
}

size_t indexBytes(const filesearch::Index &index)
{
    return index.files.size() * sizeof(filesearch::FileEntry)
           + index.dirs.size() * sizeof(filesearch::DirEntry)
           + index.names.size() + index.dirNames.size()
           + index.sig.size() * sizeof(uint64_t)
           + index.dirSigs.size() * sizeof(filesearch::Signature256);
}

void printUsage()
{
    std::printf("用法: filesearch_bench [root ...] [--query 关键字] [--iterations N] "
                "[--limit N] [--save 文件] [--load 文件] [--exclude-name 名称] "
                "[--exclude-prefix 路径] [--include-hidden]\n");
}

} // namespace

int main()
{
    filesearch::platform::setupConsoleUtf8();

    const std::vector<std::wstring> args = filesearch::platform::commandLineArguments();

    filesearch::ScanConfig config;
    std::vector<std::string> queries;
    int iterations = 5;
    int limit = 12;
    std::wstring savePath;
    std::wstring loadPath;

    for (size_t i = 1; i < args.size(); ++i) {
        const std::wstring &arg = args[i];
        if (arg == L"--help" || arg == L"-h") {
            printUsage();
            return 0;
        }
        if (arg == L"--query" && i + 1 < args.size()) {
            queries.push_back(filesearch::wideToUtf8(args[++i]));
            continue;
        }
        if (arg == L"--iterations" && i + 1 < args.size()) {
            iterations = static_cast<int>(std::wcstol(args[++i].c_str(), nullptr, 10));
            continue;
        }
        if (arg == L"--limit" && i + 1 < args.size()) {
            limit = static_cast<int>(std::wcstol(args[++i].c_str(), nullptr, 10));
            continue;
        }
        if (arg == L"--save" && i + 1 < args.size()) {
            savePath = args[++i];
            continue;
        }
        if (arg == L"--exclude-name" && i + 1 < args.size()) {
            config.excludeNames.push_back(
                filesearch::platform::lowerWide(args[++i]));
            continue;
        }
        if (arg == L"--exclude-prefix" && i + 1 < args.size()) {
            config.excludePrefixes.push_back(filesearch::platform::lowerWide(
                filesearch::platform::normalizeSeparators(args[++i])));
            continue;
        }
        if (arg == L"--include-hidden") {
            config.includeHidden = true;
            continue;
        }
        if (arg == L"--load" && i + 1 < args.size()) {
            loadPath = args[++i];
            continue;
        }
        if (!arg.empty() && arg[0] == L'-') {
            std::printf("未知参数: %s\n", filesearch::wideToUtf8(arg).c_str());
            printUsage();
            return 2;
        }
        config.roots.push_back(filesearch::platform::normalizeSeparators(arg));
    }

    if (config.roots.empty())
        config.roots.push_back(filesearch::platform::currentDirectory());
    if (queries.empty())
        queries = {"a", "test", "chrome", "setup", "pdf", "src"};

    filesearch::Index index;

    if (!loadPath.empty()) {
        const auto started = std::chrono::steady_clock::now();
        std::wstring error;
        if (!filesearch::loadIndex(loadPath, index, &error)) {
            std::printf("加载索引失败: %s\n", filesearch::wideToUtf8(error).c_str());
            return 1;
        }
        const auto finished = std::chrono::steady_clock::now();
        std::printf("加载快照 %.1f ms\n", elapsedMs(started, finished));
    } else {
        std::atomic<bool> stop{false};
        const auto started = std::chrono::steady_clock::now();
        const auto log = [](const std::string &message) {
            std::printf("  %s\n", message.c_str());
            std::fflush(stdout);
        };
        if (!filesearch::scanFileSystem(config, index, stop, log)) {
            std::printf("扫描失败\n");
            return 1;
        }
        const auto finished = std::chrono::steady_clock::now();
        std::printf("扫描完成 %.1f ms\n", elapsedMs(started, finished));
    }

    std::printf("文件 %zu，目录 %zu，索引约 %.1f MB\n", index.files.size(), index.dirs.size(),
                static_cast<double>(indexBytes(index)) / (1024.0 * 1024.0));

    if (!savePath.empty()) {
        const auto started = std::chrono::steady_clock::now();
        std::wstring error;
        if (!filesearch::saveIndex(savePath, index, &error))
            std::printf("保存失败: %s\n", filesearch::wideToUtf8(error).c_str());
        else
            std::printf("保存快照 %.1f ms\n", elapsedMs(started, std::chrono::steady_clock::now()));
    }

    if (iterations < 1)
        iterations = 1;

    for (const std::string &text : queries) {
        const filesearch::ParsedQuery query = filesearch::parseQuery(text);
        double best = 1e300;
        double total = 0.0;
        std::vector<uint32_t> hits;
        for (int i = 0; i < iterations; ++i) {
            const auto started = std::chrono::steady_clock::now();
            hits = filesearch::searchIndex(index, query, limit, true);
            const double ms = elapsedMs(started, std::chrono::steady_clock::now());
            best = (std::min)(best, ms);
            total += ms;
        }
        std::printf("查询 \"%s\": 最佳 %.2f ms，平均 %.2f ms，%zu 条", text.c_str(), best,
                    total / iterations, hits.size());
        if (!hits.empty()) {
            std::string name;
            if (filesearch::fileNameAt(index, hits.front(), name))
                std::printf("，首条：%s", name.c_str());
        }
        if (std::getenv("FILESEARCH_DEBUG") != nullptr) {
            std::printf("\n");
            for (uint32_t hit : hits) {
                std::string name;
                if (!filesearch::fileNameAt(index, hit, name))
                    continue;
                std::string dir;
                filesearch::buildDirPath(index, index.files[hit].dirId, dir);
                std::printf("    %s%c%s\n", dir.c_str(), filesearch::platform::pathSeparatorChar(),
                            name.c_str());
            }
        }
        std::printf("\n");
    }
    return 0;
}
