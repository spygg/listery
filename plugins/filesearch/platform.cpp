#include "platform.h"

#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#  define _DARWIN_C_SOURCE 1 // st_birthtime / dirent 等 BSD 扩展
#endif

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <shellapi.h>
#  ifndef FIND_FIRST_EX_LARGE_FETCH
#    define FIND_FIRST_EX_LARGE_FETCH 2
#  endif
#else
#  include <dirent.h>
#  include <sys/resource.h>
#  include <sys/stat.h>
#  include <unistd.h>
#  if defined(__APPLE__)
#    include <crt_externs.h>
#  endif
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <fstream>
#include <iterator>
#include <limits>
#include <thread>

namespace filesearch {
namespace platform {
namespace {

constexpr uint32_t kReplacement = 0xFFFDu;

void appendUtf8(std::string &out, uint32_t codePoint)
{
    if (codePoint > 0x10FFFFu || (codePoint >= 0xD800u && codePoint <= 0xDFFFu))
        codePoint = kReplacement;
    if (codePoint < 0x80u) {
        out.push_back(static_cast<char>(codePoint));
    } else if (codePoint < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (codePoint >> 6)));
        out.push_back(static_cast<char>(0x80u | (codePoint & 0x3Fu)));
    } else if (codePoint < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (codePoint >> 12)));
        out.push_back(static_cast<char>(0x80u | ((codePoint >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (codePoint & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (codePoint >> 18)));
        out.push_back(static_cast<char>(0x80u | ((codePoint >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((codePoint >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (codePoint & 0x3Fu)));
    }
}

void appendWide(std::wstring &out, uint32_t codePoint)
{
    if (codePoint > 0x10FFFFu || (codePoint >= 0xD800u && codePoint <= 0xDFFFu))
        codePoint = kReplacement;
#if defined(_WIN32)
    if (codePoint >= 0x10000u) {
        const uint32_t value = codePoint - 0x10000u;
        out.push_back(static_cast<wchar_t>(0xD800u + (value >> 10)));
        out.push_back(static_cast<wchar_t>(0xDC00u + (value & 0x3FFu)));
    } else {
        out.push_back(static_cast<wchar_t>(codePoint));
    }
#else
    out.push_back(static_cast<wchar_t>(codePoint));
#endif
}

#ifdef _WIN32
uint32_t filetimeToUnix(const FILETIME &time)
{
    const ULONGLONG raw = (static_cast<ULONGLONG>(time.dwHighDateTime) << 32)
                          | static_cast<ULONGLONG>(time.dwLowDateTime);
    constexpr ULONGLONG kEpoch1601To1970 = 116444736000000000ULL;
    if (time.dwHighDateTime == 0 && time.dwLowDateTime == 0)
        return 0;
    if (raw < kEpoch1601To1970)
        return 0;
    const ULONGLONG seconds = (raw - kEpoch1601To1970) / 10000000ULL;
    return seconds > 0xFFFFFFFFULL ? 0xFFFFFFFFu : static_cast<uint32_t>(seconds);
}
#endif

#ifdef _WIN32
/** 绝对路径加 \\?\ 前缀以支持长路径；相对路径原样返回。 */
std::wstring winLongPath(const std::wstring &path)
{
    if (path.rfind(L"\\\\?\\", 0) == 0)
        return path;
    if (path.rfind(L"\\\\", 0) == 0)
        return L"\\\\?\\UNC\\" + path.substr(2);
    if (path.size() >= 2 && path[1] == L':')
        return L"\\\\?\\" + path;
    return path;
}
#else
std::string narrowPath(const std::wstring &path)
{
    return wideToUtf8(path);
}
#endif

#ifndef _WIN32
std::string shellQuote(const std::string &arg)
{
    std::string out;
    out.reserve(arg.size() + 2);
    out.push_back('\'');
    for (char ch : arg) {
        if (ch == '\'')
            out += "'\\''";
        else
            out.push_back(ch);
    }
    out.push_back('\'');
    return out;
}
#endif

bool addUnique(std::vector<std::wstring> &list, const std::wstring &value)
{
    if (value.empty())
        return false;
    const std::wstring key = lowerWide(value);
    for (const std::wstring &item : list) {
        if (lowerWide(item) == key)
            return false;
    }
    list.push_back(value);
    return true;
}

#ifndef _WIN32
uint32_t birthOrChangeTime(const struct stat &info)
{
#if defined(__APPLE__) || defined(__FreeBSD__)
    return static_cast<uint32_t>(info.st_birthtime);
#else
    // Linux 上 st_ctime 是 inode 更改时间，不是创建时间；没有统一接口可取创建时间。
    return static_cast<uint32_t>(info.st_ctime);
#endif
}
#endif

} // namespace

// ---------------------------------------------------------------------------
// 字符串 / 路径
// ---------------------------------------------------------------------------

std::string wideToUtf8(const std::wstring &text)
{
    std::string out;
    out.reserve(text.size());
#if defined(_WIN32)
    for (size_t i = 0; i < text.size(); ++i) {
        uint32_t codePoint = static_cast<uint16_t>(text[i]);
        if (codePoint >= 0xD800u && codePoint <= 0xDBFFu && i + 1 < text.size()) {
            const uint32_t low = static_cast<uint16_t>(text[i + 1]);
            if (low >= 0xDC00u && low <= 0xDFFFu) {
                codePoint = 0x10000u + ((codePoint - 0xD800u) << 10) + (low - 0xDC00u);
                ++i;
            }
        }
        appendUtf8(out, codePoint);
    }
#else
    for (wchar_t ch : text)
        appendUtf8(out, static_cast<uint32_t>(ch));
#endif
    return out;
}

std::wstring utf8ToWide(const std::string &text)
{
    std::wstring out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        const unsigned char lead = static_cast<unsigned char>(text[i]);
        uint32_t codePoint = kReplacement;
        size_t length = 1;
        if (lead < 0x80u) {
            codePoint = lead;
            length = 1;
        } else if ((lead & 0xE0u) == 0xC0u) {
            codePoint = lead & 0x1Fu;
            length = 2;
        } else if ((lead & 0xF0u) == 0xE0u) {
            codePoint = lead & 0x0Fu;
            length = 3;
        } else if ((lead & 0xF8u) == 0xF0u) {
            codePoint = lead & 0x07u;
            length = 4;
        }

        bool valid = length >= 1 && i + length <= text.size();
        if (valid && length > 1) {
            for (size_t j = 1; j < length; ++j) {
                const unsigned char next = static_cast<unsigned char>(text[i + j]);
                if ((next & 0xC0u) != 0x80u) {
                    valid = false;
                    break;
                }
                codePoint = (codePoint << 6) | (next & 0x3Fu);
            }
        }
        uint32_t minimum = 0;
        if (length == 2)
            minimum = 0x80u;
        else if (length == 3)
            minimum = 0x800u;
        else if (length == 4)
            minimum = 0x10000u;
        if (!valid || codePoint < minimum || codePoint > 0x10FFFFu
            || (codePoint >= 0xD800u && codePoint <= 0xDFFFu)) {
            codePoint = kReplacement;
            length = 1; // 非法字节逐个跳过，避免吞掉后面的合法字符
        }
        appendWide(out, codePoint);
        i += length;
    }
    return out;
}

wchar_t lowerWideChar(wchar_t ch)
{
    if (ch >= L'A' && ch <= L'Z')
        return static_cast<wchar_t>(ch + 32);
    return static_cast<wchar_t>(std::towlower(static_cast<wint_t>(ch)));
}

std::wstring lowerWide(const std::wstring &text)
{
    std::wstring out;
    out.reserve(text.size());
    for (wchar_t ch : text)
        out.push_back(lowerWideChar(ch));
    return out;
}

bool isPathSeparator(wchar_t ch)
{
#if defined(_WIN32)
    return ch == L'\\' || ch == L'/';
#else
    return ch == L'/';
#endif
}

char pathSeparatorChar()
{
#if defined(_WIN32)
    return '\\';
#else
    return '/';
#endif
}

std::wstring normalizeSeparators(const std::wstring &path)
{
    std::wstring out = path;
#if defined(_WIN32)
    for (wchar_t &ch : out) {
        if (ch == L'/')
            ch = L'\\';
    }
#else
    for (wchar_t &ch : out) {
        if (ch == L'\\')
            ch = L'/';
    }
#endif
    return out;
}

std::wstring joinPath(const std::wstring &dir, const std::wstring &name)
{
    if (dir.empty())
        return name;
    if (name.empty())
        return dir;
    if (isPathSeparator(dir.back()) || isPathSeparator(name.front()))
        return dir + name;
    return dir + static_cast<wchar_t>(pathSeparatorChar()) + name;
}

std::wstring leafName(const std::wstring &path)
{
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

// ---------------------------------------------------------------------------
// 环境与错误
// ---------------------------------------------------------------------------

std::wstring getEnv(const std::wstring &name)
{
#if defined(_WIN32)
    const DWORD needed = GetEnvironmentVariableW(name.c_str(), nullptr, 0);
    if (needed == 0)
        return std::wstring();
    std::vector<wchar_t> buffer(needed + 1, L'\0');
    const DWORD written = GetEnvironmentVariableW(name.c_str(), buffer.data(), needed);
    if (written == 0 || written >= buffer.size())
        return std::wstring();
    return std::wstring(buffer.data(), written);
#else
    const char *value = std::getenv(narrowPath(name).c_str());
    return value == nullptr ? std::wstring() : utf8ToWide(value);
#endif
}

std::wstring expandEnv(const std::wstring &text)
{
    if (text.empty())
        return text;
#if defined(_WIN32)
    const DWORD needed = ExpandEnvironmentStringsW(text.c_str(), nullptr, 0);
    if (needed == 0)
        return text;
    std::vector<wchar_t> buffer(needed + 1, L'\0');
    const DWORD written = ExpandEnvironmentStringsW(text.c_str(), buffer.data(), needed);
    // 返回值含结尾的 '\0'，不能把它算进字符串长度。
    if (written == 0 || written > needed)
        return text;
    return std::wstring(buffer.data(), written - 1);
#else
    const std::string input = narrowPath(text);
    std::string out;
    out.reserve(input.size());
    size_t i = 0;
    while (i < input.size()) {
        if (input[i] != '$') {
            out.push_back(input[i++]);
            continue;
        }
        size_t nameBegin = 0;
        size_t nameEnd = 0;
        size_t consumed = 0;
        if (i + 1 < input.size() && input[i + 1] == '{') {
            nameBegin = i + 2;
            nameEnd = input.find('}', nameBegin);
            if (nameEnd == std::string::npos) {
                out.push_back(input[i++]);
                continue;
            }
            consumed = nameEnd - i + 1;
        } else {
            nameBegin = i + 1;
            nameEnd = nameBegin;
            while (nameEnd < input.size()) {
                const unsigned char ch = static_cast<unsigned char>(input[nameEnd]);
                if (!std::isalnum(ch) && ch != '_')
                    break;
                ++nameEnd;
            }
            if (nameEnd == nameBegin) {
                out.push_back(input[i++]);
                continue;
            }
            consumed = nameEnd - i;
        }
        const std::string name = input.substr(nameBegin, nameEnd - nameBegin);
        const char *value = std::getenv(name.c_str());
        if (value != nullptr)
            out += value;
        else
            out.append(input, i, consumed); // 未定义变量保持原样，和 Windows 行为一致
        i += consumed;
    }
    return utf8ToWide(out);
#endif
}

std::string systemError(unsigned long code)
{
#if defined(_WIN32)
    wchar_t *buffer = nullptr;
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, static_cast<DWORD>(code), 0, reinterpret_cast<wchar_t *>(&buffer), 0, nullptr);
    std::wstring text;
    if (length > 0 && buffer != nullptr)
        text.assign(buffer, length);
    if (buffer != nullptr)
        LocalFree(buffer);
    while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n'))
        text.pop_back();
    return wideToUtf8(text);
#else
    if (code == 0)
        code = static_cast<unsigned long>(errno);
    return std::strerror(static_cast<int>(code));
#endif
}

std::string lastError()
{
#if defined(_WIN32)
    return systemError(static_cast<unsigned long>(GetLastError()));
#else
    return systemError(static_cast<unsigned long>(errno));
#endif
}

// ---------------------------------------------------------------------------
// 文件与目录
// ---------------------------------------------------------------------------

bool fileExists(const std::wstring &path)
{
    if (path.empty())
        return false;
#if defined(_WIN32)
    const DWORD attrs = GetFileAttributesW(winLongPath(path).c_str());
    return attrs != INVALID_FILE_ATTRIBUTES;
#else
    struct stat info{};
    return stat(narrowPath(path).c_str(), &info) == 0;
#endif
}

bool isDirectory(const std::wstring &path)
{
    if (path.empty())
        return false;
#if defined(_WIN32)
    const DWORD attrs = GetFileAttributesW(winLongPath(path).c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
    struct stat info{};
    return stat(narrowPath(path).c_str(), &info) == 0 && S_ISDIR(info.st_mode);
#endif
}

bool createDirectories(const std::wstring &path)
{
    if (path.empty())
        return false;
    std::wstring full = path;
    while (full.size() > 1 && isPathSeparator(full.back()))
        full.pop_back();
    if (full.empty())
        return true;

    auto makeOne = [](const std::wstring &dir) {
#if defined(_WIN32)
        const std::wstring native = winLongPath(dir);
        if (CreateDirectoryW(native.c_str(), nullptr))
            return true;
        if (GetLastError() != ERROR_ALREADY_EXISTS)
            return false;
        const DWORD attrs = GetFileAttributesW(native.c_str());
        return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
        if (mkdir(narrowPath(dir).c_str(), 0777) == 0)
            return true;
        return errno == EEXIST && isDirectory(dir);
#endif
    };

    size_t begin = 0;
#if defined(_WIN32)
    if (full.rfind(L"\\\\?\\", 0) == 0)
        begin = 4;
    // UNC：\\server\share 本身不需要（也不能）逐级创建
    if (full.rfind(L"\\\\", 0) == 0) {
        size_t slash = full.find(L'\\', 2);
        if (slash != std::wstring::npos)
            slash = full.find(L'\\', slash + 1);
        if (slash == std::wstring::npos)
            return true;
        begin = slash + 1;
    }
#endif

    for (;;) {
#if defined(_WIN32)
        const size_t slash = full.find_first_of(L"\\/", begin);
#else
        const size_t slash = full.find(L'/', begin);
#endif
        const std::wstring prefix = slash == std::wstring::npos ? full : full.substr(0, slash);
        bool meaningful = !prefix.empty();
        if (meaningful && prefix.size() == 2 && prefix[1] == L':')
            meaningful = false; // C: 这种盘符相对路径不是目录
        if (meaningful && isPathSeparator(prefix.back())) {
            bool onlySeparators = true;
            for (wchar_t ch : prefix) {
                if (!isPathSeparator(ch) && ch != L':') {
                    onlySeparators = false;
                    break;
                }
            }
            if (onlySeparators)
                meaningful = false;
        }
        if (meaningful && !makeOne(prefix))
            return false;
        if (slash == std::wstring::npos)
            break;
        begin = slash + 1;
    }
    return true;
}

bool deleteFile(const std::wstring &path)
{
#if defined(_WIN32)
    return DeleteFileW(winLongPath(path).c_str()) != FALSE;
#else
    return std::remove(narrowPath(path).c_str()) == 0;
#endif
}

bool replaceFile(const std::wstring &from, const std::wstring &to, std::string *error)
{
#if defined(_WIN32)
    if (MoveFileExW(winLongPath(from).c_str(), winLongPath(to).c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return true;
#else
    if (std::rename(narrowPath(from).c_str(), narrowPath(to).c_str()) == 0)
        return true;
#endif
    if (error != nullptr)
        *error = lastError();
    return false;
}

struct BinaryFileImpl
{
#if defined(_WIN32)
    HANDLE handle = INVALID_HANDLE_VALUE;
#else
    std::FILE *file = nullptr;
#endif
    uint64_t size = 0;
};

BinaryFile::BinaryFile() = default;

BinaryFile::~BinaryFile()
{
    close();
}

bool BinaryFile::openForRead(const std::wstring &path, std::string *error)
{
    close();
    auto *impl = new BinaryFileImpl();
    m_impl = impl;
#if defined(_WIN32)
    impl->handle = CreateFileW(winLongPath(path).c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
                               nullptr);
    if (impl->handle == INVALID_HANDLE_VALUE) {
        if (error != nullptr)
            *error = lastError();
        close();
        return false;
    }
    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(impl->handle, &fileSize) || fileSize.QuadPart < 0) {
        if (error != nullptr)
            *error = lastError();
        close();
        return false;
    }
    impl->size = static_cast<uint64_t>(fileSize.QuadPart);
#else
    impl->file = std::fopen(narrowPath(path).c_str(), "rb");
    if (impl->file == nullptr) {
        if (error != nullptr)
            *error = lastError();
        close();
        return false;
    }
    struct stat info{};
    if (fstat(fileno(impl->file), &info) == 0 && info.st_size >= 0)
        impl->size = static_cast<uint64_t>(info.st_size);
#endif
    return true;
}

bool BinaryFile::openForWrite(const std::wstring &path, std::string *error)
{
    close();
    auto *impl = new BinaryFileImpl();
    m_impl = impl;
#if defined(_WIN32)
    impl->handle = CreateFileW(winLongPath(path).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (impl->handle == INVALID_HANDLE_VALUE) {
        if (error != nullptr)
            *error = lastError();
        close();
        return false;
    }
#else
    impl->file = std::fopen(narrowPath(path).c_str(), "wb");
    if (impl->file == nullptr) {
        if (error != nullptr)
            *error = lastError();
        close();
        return false;
    }
#endif
    return true;
}

bool BinaryFile::read(void *data, size_t bytes, std::string *error)
{
    auto *impl = static_cast<BinaryFileImpl *>(m_impl);
    if (impl == nullptr || (bytes > 0 && data == nullptr)) {
        if (error != nullptr)
            *error = "文件未打开";
        return false;
    }
    auto *cursor = static_cast<unsigned char *>(data);
    size_t remaining = bytes;
    while (remaining > 0) {
#if defined(_WIN32)
        const DWORD request = static_cast<DWORD>(
            (std::min)(remaining, size_t(0x40000000u)));
        DWORD done = 0;
        if (!ReadFile(impl->handle, cursor, request, &done, nullptr) || done == 0) {
            if (error != nullptr)
                *error = lastError();
            return false;
        }
#else
        const size_t done = std::fread(cursor, 1, remaining, impl->file);
        if (done == 0) {
            if (error != nullptr)
                *error = std::ferror(impl->file) ? systemError(static_cast<unsigned long>(errno))
                                                 : std::string("文件意外结束");
            return false;
        }
#endif
        cursor += done;
        remaining -= done;
    }
    return true;
}

bool BinaryFile::write(const void *data, size_t bytes, std::string *error)
{
    auto *impl = static_cast<BinaryFileImpl *>(m_impl);
    if (impl == nullptr || (bytes > 0 && data == nullptr)) {
        if (error != nullptr)
            *error = "文件未打开";
        return false;
    }
    const auto *cursor = static_cast<const unsigned char *>(data);
    size_t remaining = bytes;
    while (remaining > 0) {
#if defined(_WIN32)
        const DWORD request = static_cast<DWORD>(
            (std::min)(remaining, size_t(0x40000000u)));
        DWORD done = 0;
        if (!WriteFile(impl->handle, cursor, request, &done, nullptr) || done == 0) {
            if (error != nullptr)
                *error = lastError();
            return false;
        }
#else
        const size_t done = std::fwrite(cursor, 1, remaining, impl->file);
        if (done == 0) {
            if (error != nullptr)
                *error = std::ferror(impl->file) ? systemError(static_cast<unsigned long>(errno))
                                                 : std::string("写入文件失败");
            return false;
        }
#endif
        cursor += done;
        remaining -= done;
    }
    return true;
}

uint64_t BinaryFile::size() const
{
    const auto *impl = static_cast<const BinaryFileImpl *>(m_impl);
    return impl == nullptr ? 0 : impl->size;
}

void BinaryFile::close()
{
    if (m_impl == nullptr)
        return;
    auto *impl = static_cast<BinaryFileImpl *>(m_impl);
#if defined(_WIN32)
    if (impl->handle != INVALID_HANDLE_VALUE)
        CloseHandle(impl->handle);
#else
    if (impl->file != nullptr)
        std::fclose(impl->file);
#endif
    delete impl;
    m_impl = nullptr;
}

bool readTextFile(const std::wstring &path, std::string &out, size_t maxBytes, std::string *error)
{
    BinaryFile file;
    if (!file.openForRead(path, error))
        return false;
    if (file.size() > maxBytes) {
        if (error != nullptr)
            *error = "文件过大";
        return false;
    }
    out.resize(static_cast<size_t>(file.size()));
    if (!out.empty() && !file.read(&out[0], out.size(), error)) {
        out.clear();
        return false;
    }
    return true;
}

bool writeTextFile(const std::wstring &path, const std::string &data, std::string *error)
{
    BinaryFile file;
    if (!file.openForWrite(path, error))
        return false;
    if (!file.write(data.data(), data.size(), error))
        return false;
    file.close();
    return true;
}

struct DirectoryIteratorImpl
{
#if defined(_WIN32)
    HANDLE handle = INVALID_HANDLE_VALUE;
    WIN32_FIND_DATAW data{};
    bool first = false;
#else
    DIR *dir = nullptr;
    std::string dirBytes;
#endif
};

DirectoryIterator::DirectoryIterator() = default;

DirectoryIterator::~DirectoryIterator()
{
    close();
}

bool DirectoryIterator::open(const std::wstring &path, std::string *error)
{
    close();
    auto *impl = new DirectoryIteratorImpl();
    m_impl = impl;
#if defined(_WIN32)
    std::wstring pattern = winLongPath(path);
    if (!pattern.empty() && pattern.back() != L'\\' && pattern.back() != L'/')
        pattern.push_back(L'\\');
    pattern.push_back(L'*');
#  if defined(_WIN32_WINNT) && _WIN32_WINNT >= 0x0601
    const FINDEX_INFO_LEVELS infoLevel = FindExInfoBasic;
    const DWORD extraFlags = FIND_FIRST_EX_LARGE_FETCH;
#  else
    const FINDEX_INFO_LEVELS infoLevel = FindExInfoStandard;
    const DWORD extraFlags = 0;
#  endif
    impl->handle = FindFirstFileExW(pattern.c_str(), infoLevel, &impl->data,
                                    FindExSearchNameMatch, nullptr, extraFlags);
    if (impl->handle == INVALID_HANDLE_VALUE) {
        if (error != nullptr)
            *error = systemError(static_cast<unsigned long>(GetLastError()));
        close();
        return false;
    }
    impl->first = true;
#else
    impl->dirBytes = narrowPath(path);
    impl->dir = opendir(impl->dirBytes.c_str());
    if (impl->dir == nullptr) {
        if (error != nullptr)
            *error = lastError();
        close();
        return false;
    }
#endif
    return true;
}

bool DirectoryIterator::next(DirEntryInfo &entry, std::string *error)
{
    auto *impl = static_cast<DirectoryIteratorImpl *>(m_impl);
    if (impl == nullptr) {
        if (error != nullptr)
            *error = "目录未打开";
        return false;
    }
    entry = DirEntryInfo();
#if defined(_WIN32)
    for (;;) {
        if (!impl->first) {
            if (!FindNextFileW(impl->handle, &impl->data)) {
                const DWORD code = GetLastError();
                if (code != ERROR_NO_MORE_FILES && error != nullptr)
                    *error = systemError(static_cast<unsigned long>(code));
                return false;
            }
        }
        impl->first = false;
        if (impl->data.cFileName[0] != L'\0'
            && std::wcscmp(impl->data.cFileName, L".") != 0
            && std::wcscmp(impl->data.cFileName, L"..") != 0)
            break;
    }
    const DWORD attrs = impl->data.dwFileAttributes;
    entry.name.assign(impl->data.cFileName);
    entry.isDirectory = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    entry.hidden = (attrs & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0;
    entry.reparsePoint = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    entry.size = (static_cast<uint64_t>(impl->data.nFileSizeHigh) << 32)
                 | static_cast<uint64_t>(impl->data.nFileSizeLow);
    entry.mtime = filetimeToUnix(impl->data.ftLastWriteTime);
    entry.ctime = filetimeToUnix(impl->data.ftCreationTime);
    return true;
#else
    for (;;) {
        errno = 0; // lstat 可能留下 errno，判断是否真的读失败前必须清掉
        struct dirent *item = readdir(impl->dir);
        if (item == nullptr) {
            if (errno != 0 && error != nullptr)
                *error = systemError(static_cast<unsigned long>(errno));
            return false;
        }
        const char *name = item->d_name;
        if (std::strcmp(name, ".") == 0 || std::strcmp(name, "..") == 0)
            continue;

        const std::string full = impl->dirBytes + "/" + name;
        struct stat info{};
        if (lstat(full.c_str(), &info) != 0)
            continue; // 文件在遍历中消失
        bool reparse = false;
        if (S_ISLNK(info.st_mode)) {
            struct stat target{};
            if (stat(full.c_str(), &target) != 0)
                continue; // 断链
            if (S_ISDIR(target.st_mode)) {
                entry.name = utf8ToWide(name);
                entry.isDirectory = true;
                entry.hidden = name[0] == '.';
                entry.reparsePoint = true; // 不追符号链接目录，避免成环
                return true;
            }
            info = target;
            reparse = true;
        }
        if (S_ISDIR(info.st_mode)) {
            entry.isDirectory = true;
        } else if (!S_ISREG(info.st_mode)) {
            continue; // 设备、FIFO、socket 等不入索引
        }
        entry.name = utf8ToWide(name);
        entry.hidden = name[0] == '.';
        entry.reparsePoint = reparse;
        entry.size = S_ISREG(info.st_mode) ? static_cast<uint64_t>(info.st_size) : 0;
        entry.mtime = static_cast<uint32_t>(info.st_mtime);
        entry.ctime = birthOrChangeTime(info);
        return true;
    }
#endif
}

void DirectoryIterator::close()
{
    if (m_impl == nullptr)
        return;
    auto *impl = static_cast<DirectoryIteratorImpl *>(m_impl);
#if defined(_WIN32)
    if (impl->handle != INVALID_HANDLE_VALUE)
        FindClose(impl->handle);
#else
    if (impl->dir != nullptr)
        closedir(impl->dir);
#endif
    delete impl;
    m_impl = nullptr;
}

// ---------------------------------------------------------------------------
// 进程 / 系统
// ---------------------------------------------------------------------------

std::vector<std::wstring> fixedDriveRoots(bool includeSystemDrive)
{
    std::vector<std::wstring> out;
#if defined(_WIN32)
    wchar_t windowsDir[MAX_PATH] = {};
    wchar_t systemDrive = L'C';
    if (GetWindowsDirectoryW(windowsDir, MAX_PATH) > 0 && windowsDir[0] != L'\0')
        systemDrive = static_cast<wchar_t>(std::towupper(windowsDir[0]));

    const DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if ((drives & (1u << i)) == 0)
            continue;
        const wchar_t letter = static_cast<wchar_t>(L'A' + i);
        if (!includeSystemDrive && letter == systemDrive)
            continue;
        const wchar_t root[4] = {letter, L':', L'\\', L'\0'};
        if (GetDriveTypeW(root) != DRIVE_FIXED)
            continue;
        addUnique(out, root);
    }
#else
    (void)includeSystemDrive;
    // 站在“用户数据”的角度，外接卷比 /sys /proc 之类有意义得多。
    const char *containers[] = {
#  if defined(__APPLE__)
        "/Volumes",
#  endif
        "/media", "/mnt", "/run/media"};
    for (const char *container : containers) {
        DIR *dir = opendir(container);
        if (dir == nullptr)
            continue;
        while (struct dirent *item = readdir(dir)) {
            if (item->d_name[0] == '.' || std::strcmp(item->d_name, "..") == 0)
                continue;
            const std::string path = std::string(container) + "/" + item->d_name;
            if (!isDirectory(utf8ToWide(path)))
                continue;
            addUnique(out, utf8ToWide(path));
        }
        closedir(dir);
    }
#endif
    return out;
}

std::vector<std::wstring> commandLineArguments()
{
    std::vector<std::wstring> args;
#if defined(_WIN32)
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv != nullptr) {
        for (int i = 0; i < argc; ++i)
            args.emplace_back(argv[i]);
        LocalFree(argv);
    }
#elif defined(__APPLE__)
    char **argv = *_NSGetArgv();
    for (int i = 0; argv[i] != nullptr; ++i)
        args.push_back(utf8ToWide(argv[i]));
#else
    std::ifstream input("/proc/self/cmdline", std::ios::binary);
    std::string raw((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    size_t begin = 0;
    while (begin < raw.size()) {
        const size_t end = raw.find('\0', begin);
        args.push_back(utf8ToWide(raw.substr(begin, end == std::string::npos
                                                      ? std::string::npos
                                                      : end - begin)));
        if (end == std::string::npos)
            break;
        begin = end + 1;
    }
#endif
    return args;
}

bool isSelfTestProcess()
{
#if defined(_WIN32)
    const wchar_t *commandLine = GetCommandLineW();
    if (commandLine == nullptr)
        return false;
    static const wchar_t *kSwitches[] = {L"--selftest", L"--render-preview", L"--test-hotkey"};
    for (const wchar_t *item : kSwitches) {
        if (std::wcsstr(commandLine, item) != nullptr)
            return true;
    }
    return false;
#else
    static const char *kSwitches[] = {"--selftest", "--render-preview", "--test-hotkey"};
    for (const std::wstring &arg : commandLineArguments()) {
        const std::string value = wideToUtf8(arg);
        for (const char *item : kSwitches) {
            if (value == item)
                return true;
        }
    }
    return false;
#endif
}

void setupConsoleUtf8()
{
#if defined(_WIN32)
    SetConsoleOutputCP(CP_UTF8);
#endif
}

void lowerThreadPriority()
{
#if defined(_WIN32)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#else
    // 尽力而为：容器/沙箱里可能没权限，失败也不影响正确性。
    (void)setpriority(PRIO_PROCESS, 0, 5);
#endif
}

void sleepMilliseconds(int ms)
{
    if (ms > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

bool openTextEditor(const std::wstring &path)
{
#if defined(_WIN32)
    std::wstring params = L"\"";
    params += path;
    params += L"\"";
    const HINSTANCE result = ShellExecuteW(nullptr, L"open", L"notepad.exe", params.c_str(),
                                           nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(result) > 32;
#else
    const std::string native = narrowPath(path);
    const char *visual = std::getenv("VISUAL");
    const char *editor = std::getenv("EDITOR");
#if defined(__APPLE__)
    const char *kDefaultEditor = "open";
#else
    const char *kDefaultEditor = "xdg-open";
#endif
    std::string command = (visual != nullptr && *visual != '\0')
                              ? visual
                              : (editor != nullptr && *editor != '\0' ? editor : kDefaultEditor);
    command += " ";
    command += shellQuote(native);
    return std::system(command.c_str()) == 0;
#endif
}

bool openWithDefaultApp(const std::wstring &path)
{
#if defined(_WIN32)
    const HINSTANCE result = ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr,
                                           SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(result) > 32;
#else
    const std::string native = narrowPath(path);
    const std::string quoted = shellQuote(native);
#  if defined(__APPLE__)
    const char *first = "open";
    const char *second = "xdg-open";
#  else
    const char *first = "xdg-open";
    const char *second = "open";
#  endif
    const std::string command = std::string(first) + " " + quoted;
    if (std::system(command.c_str()) == 0)
        return true;
    return std::system((std::string(second) + " " + quoted).c_str()) == 0;
#endif
}

std::wstring currentDirectory()
{
#if defined(_WIN32)
    const DWORD needed = GetCurrentDirectoryW(0, nullptr);
    if (needed == 0)
        return std::wstring(L".");
    std::vector<wchar_t> buffer(needed + 1, L'\0');
    const DWORD written = GetCurrentDirectoryW(needed, buffer.data());
    return written > 0 ? std::wstring(buffer.data(), written) : std::wstring(L".");
#else
    std::vector<char> buffer(4096);
    for (;;) {
        if (getcwd(buffer.data(), buffer.size()) != nullptr)
            return utf8ToWide(buffer.data());
        if (errno != ERANGE)
            return std::wstring(L".");
        buffer.resize(buffer.size() * 2);
    }
#endif
}

} // namespace platform
} // namespace filesearch
