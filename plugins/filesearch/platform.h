#pragma once

/*
 * 文件搜索插件的薄平台层：只依赖 C++ 标准库 + Win32 / POSIX。
 *
 * 宽字符串约定：
 *   - Windows：UTF-16（wchar_t 16 位，代理对表示 Unicode 辅助平面字符）；
 *   - Unix：UTF-32（wchar_t 32 位，一个 wchar_t 就是一个码点）。
 * 索引内部的名字和路径仍然是 UTF-8，只有平台 API 边界使用宽字符串。
 */

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace filesearch {
namespace platform {

// ---------------------------------------------------------------------------
// 字符串 / 路径
// ---------------------------------------------------------------------------

std::string wideToUtf8(const std::wstring &text);
std::wstring utf8ToWide(const std::string &text);
std::wstring lowerWide(const std::wstring &text);
wchar_t lowerWideChar(wchar_t ch);

bool isPathSeparator(wchar_t ch);
char pathSeparatorChar();
/** Windows 把 '/' 变 '\'；Unix 把 '\' 变 '/'。 */
std::wstring normalizeSeparators(const std::wstring &path);
std::wstring joinPath(const std::wstring &dir, const std::wstring &name);
std::wstring leafName(const std::wstring &path);

// ---------------------------------------------------------------------------
// 环境与错误
// ---------------------------------------------------------------------------

std::wstring getEnv(const std::wstring &name);
/** Windows: %VAR%；Unix: $VAR 与 ${VAR}。未定义变量保持原样。 */
std::wstring expandEnv(const std::wstring &text);
/** code 为 Win32 错误码或 Unix errno；返回 UTF-8。 */
std::string systemError(unsigned long code);
std::string lastError();

// ---------------------------------------------------------------------------
// 文件与目录
// ---------------------------------------------------------------------------

bool fileExists(const std::wstring &path);
bool isDirectory(const std::wstring &path);
/** 递归创建目录，已存在目录视为成功。 */
bool createDirectories(const std::wstring &path);
bool deleteFile(const std::wstring &path);
/** 同名目录下的原子替换（Windows: MoveFileExW；Unix: rename）。 */
bool replaceFile(const std::wstring &from, const std::wstring &to, std::string *error);

bool readTextFile(const std::wstring &path, std::string &out, size_t maxBytes,
                  std::string *error);
bool writeTextFile(const std::wstring &path, const std::string &data, std::string *error);

/** 二进制快照的流式读写：读不足 / 写不完整都算失败。 */
class BinaryFile
{
public:
    BinaryFile();
    ~BinaryFile();
    BinaryFile(const BinaryFile &) = delete;
    BinaryFile &operator=(const BinaryFile &) = delete;

    bool openForRead(const std::wstring &path, std::string *error);
    bool openForWrite(const std::wstring &path, std::string *error);
    bool read(void *data, size_t bytes, std::string *error);
    bool write(const void *data, size_t bytes, std::string *error);
    void close();
    bool isOpen() const { return m_impl != nullptr; }
    /** 只读打开时的文件字节数；写入打开时返回 0。 */
    uint64_t size() const;

private:
    void *m_impl = nullptr;
};

struct DirEntryInfo
{
    std::wstring name;
    bool isDirectory = false;
    /** Windows: HIDDEN|SYSTEM；Unix: 名字以 '.' 开头或符号链接。 */
    bool hidden = false;
    /** junction / 符号链接：目录扫描时跳过，避免成环。 */
    bool reparsePoint = false;
    uint64_t size = 0;
    uint32_t mtime = 0; // Unix 秒
    uint32_t ctime = 0; // 创建时间；无创建时间的平台退回 inode 更改时间
};

/** Windows: FindFirstFileExW；Unix: opendir/readdir + lstat/stat。 */
class DirectoryIterator
{
public:
    DirectoryIterator();
    ~DirectoryIterator();
    DirectoryIterator(const DirectoryIterator &) = delete;
    DirectoryIterator &operator=(const DirectoryIterator &) = delete;

    bool open(const std::wstring &path, std::string *error = nullptr);
    /** 返回 false 表示遍历结束或出错；出错时 error 非空。 */
    bool next(DirEntryInfo &entry, std::string *error = nullptr);
    void close();

private:
    void *m_impl = nullptr;
};

// ---------------------------------------------------------------------------
// 进程 / 系统
// ---------------------------------------------------------------------------

/** Windows: 非系统固定盘；Unix: /Volumes、/media、/mnt 等目录下的挂载点。 */
std::vector<std::wstring> fixedDriveRoots(bool includeSystemDrive);
/** 已解码为宽字符串的 argv[0..argc-1]。 */
std::vector<std::wstring> commandLineArguments();
bool isSelfTestProcess();
void setupConsoleUtf8();
/** 扫描/检索线程调用，尽力而为。 */
void lowerThreadPriority();
void sleepMilliseconds(int ms);

bool openTextEditor(const std::wstring &path);
bool openWithDefaultApp(const std::wstring &path);
std::wstring currentDirectory();

} // namespace platform
} // namespace filesearch
