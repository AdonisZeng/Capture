#include "util.h"
#include <windows.h>
#include <wincrypt.h>
#include <shlobj_core.h>
#include <shellapi.h>
#include <cstdio>
#include <cstring>
#include <vector>

#ifndef CRYPT_STRING_NOCRLF
#define CRYPT_STRING_NOCRLF 0x40000000
#endif

// ---------------------------------------------------------------------------
// 编码转换
// ---------------------------------------------------------------------------
std::string WideToUtf8(const wchar_t* s)
{
    std::string u;
    if (!s || !*s) return u;
    int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    if (n > 0)
    {
        u.resize(n - 1);
        WideCharToMultiByte(CP_UTF8, 0, s, -1, u.data(), n, nullptr, nullptr);
    }
    return u;
}

std::wstring Utf8ToWide(const char* s)
{
    std::wstring w;
    if (!s || !*s) return w;
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n > 0)
    {
        w.resize(n - 1);
        MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
    }
    return w;
}

std::string WideToUtf8Str(const std::wstring& s)
{
    return WideToUtf8(s.c_str());
}

std::string TruncateUtf8(const std::string& s, size_t maxBytes)
{
    if (s.size() <= maxBytes)
        return s;
    // s[maxBytes] 处若是续字节（10xxxxxx），说明把一个字符切成了两半：
    // 回退到该字符的首字节之前
    size_t cut = maxBytes;
    while (cut > 0 && (s[cut] & 0xC0) == 0x80)
        --cut;
    return s.substr(0, cut) + "…";
}

// ---------------------------------------------------------------------------
// DPAPI 敏感字符串保护（链接 crypt32.lib）
// ---------------------------------------------------------------------------
namespace
{

std::wstring BlobToBase64(const BYTE* data, DWORD size)
{
    if (!data || size == 0)
        return L"";
    DWORD chars = 0;
    if (!CryptBinaryToStringA(data, size, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
                              nullptr, &chars) || chars == 0)
        return L"";
    std::string narrow((size_t)chars, '\0');
    if (!CryptBinaryToStringA(data, size, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
                              narrow.data(), &chars))
        return L"";
    narrow.resize((size_t)chars);   // 不含末尾 NUL 或包含后去掉
    while (!narrow.empty() && narrow.back() == '\0')
        narrow.pop_back();
    return std::wstring(narrow.begin(), narrow.end());
}

bool Base64ToBytes(const std::wstring& b64, std::vector<BYTE>& out)
{
    out.clear();
    if (b64.empty())
        return false;
    std::string narrow;
    narrow.reserve(b64.size());
    for (wchar_t c : b64)
    {
        if (c == L'\r' || c == L'\n' || c == L' ' || c == L'\t')
            continue;
        if (c > 0x7F)
            return false;
        narrow.push_back((char)c);
    }
    if (narrow.empty())
        return false;
    DWORD bytes = 0;
    if (!CryptStringToBinaryA(narrow.c_str(), (DWORD)narrow.size(), CRYPT_STRING_BASE64,
                              nullptr, &bytes, nullptr, nullptr) || bytes == 0)
        return false;
    out.resize(bytes);
    if (!CryptStringToBinaryA(narrow.c_str(), (DWORD)narrow.size(), CRYPT_STRING_BASE64,
                              out.data(), &bytes, nullptr, nullptr))
    {
        out.clear();
        return false;
    }
    out.resize(bytes);
    return true;
}

}   // namespace

std::wstring ProtectSecretB64(const std::wstring& plain)
{
    if (plain.empty())
        return L"";
    const wchar_t entropyText[] = L"Capture.Settings.TranslateSecret.v1";
    DATA_BLOB inBlob{ (DWORD)(plain.size() * sizeof(wchar_t)), (BYTE*)plain.data() };
    DATA_BLOB entropy{ (DWORD)(sizeof(entropyText) - sizeof(wchar_t)), (BYTE*)entropyText };
    DATA_BLOB outBlob{ 0, nullptr };
    if (!CryptProtectData(&inBlob, L"Capture", &entropy, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &outBlob) || !outBlob.pbData)
        return L"";
    std::wstring result = BlobToBase64(outBlob.pbData, outBlob.cbData);
    LocalFree(outBlob.pbData);
    return result;
}

std::wstring UnprotectSecretB64(const std::wstring& b64)
{
    std::vector<BYTE> raw;
    if (!Base64ToBytes(b64, raw))
        return L"";
    const wchar_t entropyText[] = L"Capture.Settings.TranslateSecret.v1";
    DATA_BLOB inBlob{ (DWORD)raw.size(), raw.data() };
    DATA_BLOB entropy{ (DWORD)(sizeof(entropyText) - sizeof(wchar_t)), (BYTE*)entropyText };
    DATA_BLOB outBlob{ 0, nullptr };
    if (!CryptUnprotectData(&inBlob, nullptr, &entropy, nullptr, nullptr,
                            CRYPTPROTECT_UI_FORBIDDEN, &outBlob) || !outBlob.pbData)
        return L"";
    std::wstring result;
    if (outBlob.cbData >= sizeof(wchar_t) && outBlob.cbData % sizeof(wchar_t) == 0)
        result.assign((const wchar_t*)outBlob.pbData, outBlob.cbData / sizeof(wchar_t));
    LocalFree(outBlob.pbData);
    return result;
}

// ---------------------------------------------------------------------------
// COM
// ---------------------------------------------------------------------------
ComScope::ComScope()
{
    owned = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
}

ComScope::~ComScope()
{
    if (owned)
        CoUninitialize();
}

// ---------------------------------------------------------------------------
// 系统版本
// ---------------------------------------------------------------------------
unsigned SystemBuildNumber()
{
    // RtlGetVersion：ntdll 导出，Win Vista 起就有，返回真实版本号。
    // 不用 GetVersionEx —— 它受清单 supportedOS 影响，没写 Windows 10 就返回 6.2；
    // 也不用 VerifyVersionInfo —— 参数填错（容易错在字段宽高序）会静默判定为「不支持」。
    // 本地结构体按 RTL_OSVERSIONINFOW 的布局声明，不 include <winternl.h>：
    // 那个头里的 UNICODE_STRING / NTSTATUS 会和 windows.h 打架。
    struct RtlOsVersionInfoW
    {
        ULONG dwOSVersionInfoSize;
        ULONG dwMajorVersion;
        ULONG dwMinorVersion;
        ULONG dwBuildNumber;
        ULONG dwPlatformId;
        WCHAR szCSDVersion[128];
    };
    using RtlGetVersionFn = LONG(WINAPI*)(RtlOsVersionInfoW*);

    static const RtlGetVersionFn fn = reinterpret_cast<RtlGetVersionFn>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
    if (!fn)
        return 0;

    RtlOsVersionInfoW vi{};
    vi.dwOSVersionInfoSize = sizeof(vi);
    if (fn(&vi) != 0)
        return 0;
    // dwPlatformId == 2 (VER_PLATFORM_WIN32_NT)：挡掉 9x/ME 这类老系统
    if (vi.dwPlatformId != 2)
        return 0;
    return vi.dwBuildNumber;
}

// ---------------------------------------------------------------------------
// 目录
// ---------------------------------------------------------------------------
std::wstring ExeDir()
{
    // 动态缓冲：路径超过 MAX_PATH 时翻倍重试，避免长路径安装目录下拿到半截 exe 路径
    std::vector<wchar_t> buf(MAX_PATH);
    for (;;)
    {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(), (DWORD)buf.size());
        if (n == 0)
            return L".";
        if (n < buf.size() - 1)
        {
            std::wstring full(buf.data(), n);
            const size_t pos = full.find_last_of(L"\\/");
            return (pos == std::wstring::npos) ? L"." : full.substr(0, pos);
        }
        buf.resize(buf.size() * 2);
    }
}

bool DirIsWritable(const std::wstring& dir)
{
    if (dir.empty())
        return false;
    // 探针文件带 DELETE_ON_CLOSE，句柄一关就没了，不会给用户目录留垃圾
    const std::wstring probe = dir + L"\\.capture_wtest";
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    CloseHandle(h);
    return true;
}

std::wstring DataRootDir()
{
    // 缓存：只在首次调用时探测可写位置。仅主线程调用（互斥量与更新助手都在
    // 主线程/启动路径上完成），这里不做线程保护。
    static std::wstring cached;
    static bool         resolved = false;
    if (resolved)
        return cached;
    resolved = true;

    const std::wstring exeDir = ExeDir();
    if (DirIsWritable(exeDir))
    {
        cached = exeDir;
        return cached;
    }

    // exe 目录不可写：装在 Program Files 或写保护介质上，配置与日志改放用户目录
    PWSTR known = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &known)))
    {
        std::wstring appData(known);
        CoTaskMemFree(known);
        appData += L"\\Capture";
        EnsureDir(appData);
        if (DirIsWritable(appData))
        {
            cached = appData;
            return cached;
        }
    }

    // 两处都不可写（HOME 指到只读网络盘等极端情况）：仍用 exe 同级，
    // 路径保持确定，后续写入失败各自记日志，不让程序起不来
    cached = exeDir;
    return cached;
}

std::wstring DataSubDir(const wchar_t* name)
{
    std::wstring dir = DataRootDir() + L"\\" + name;
    EnsureDir(dir);
    return dir;
}

std::wstring DesktopDir()
{
    PWSTR known = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &known)))
    {
        std::wstring dir(known);
        CoTaskMemFree(known);
        return dir;
    }
    return L".";
}

bool EnsureDir(const std::wstring& dir)
{
    if (dir.empty())
        return false;
    if (GetFileAttributesW(dir.c_str()) != INVALID_FILE_ATTRIBUTES)
        return true;
    // 从最长前缀开始逐级创建
    std::wstring acc;
    size_t i = 0;
    if (dir.size() >= 2 && dir[1] == L':')
    {
        acc = dir.substr(0, 2);
        i = 2;
    }
    while (i < dir.size())
    {
        size_t next = dir.find_first_of(L"\\/", i);
        if (next == std::wstring::npos)
            next = dir.size();
        acc = dir.substr(0, next);
        if (!acc.empty() && acc != L"\\")
            CreateDirectoryW(acc.c_str(), nullptr);   // 已存在时失败无害
        i = next + 1;
    }
    return GetFileAttributesW(dir.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool RevealInExplorer(const std::wstring& file)
{
    if (file.empty())
        return false;
    std::wstring dir, name;
    SplitPath(file, dir, name);
    if (name.empty())
        return false;
    std::wstring params = L"/select,\"" + file + L"\"";
    HINSTANCE rc = ShellExecuteW(nullptr, L"open", L"explorer.exe", params.c_str(), nullptr, SW_SHOWNORMAL);
    return (INT_PTR)rc > 32;
}

bool GetFreeDiskBytes(const std::wstring& path, ULONGLONG& freeBytes)
{
    if (path.empty())
        return false;
    ULARGE_INTEGER freeAvail{}, total{}, totalFree{};
    if (!GetDiskFreeSpaceExW(path.c_str(), &freeAvail, &total, &totalFree))
        return false;
    freeBytes = freeAvail.QuadPart;
    return true;
}

// ---------------------------------------------------------------------------
// 文件名
// ---------------------------------------------------------------------------
void LocalTimeParts(int& y, int& mo, int& d, int& h, int& mi, int& s)
{
    SYSTEMTIME st{};
    GetLocalTime(&st);
    y = st.wYear; mo = st.wMonth; d = st.wDay;
    h = st.wHour; mi = st.wMinute; s = st.wSecond;
}

namespace {
void ReplaceAll(std::wstring& s, const wchar_t* from, const wchar_t* to)
{
    size_t len = wcslen(from);
    if (len == 0) return;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::wstring::npos)
    {
        s.replace(pos, len, to);
        pos += wcslen(to);
    }
}
}   // namespace

std::wstring ExpandPattern(const std::wstring& pattern, int seq)
{
    int y, mo, d, h, mi, s;
    LocalTimeParts(y, mo, d, h, mi, s);

    wchar_t date[16], time[16], num[24];
    swprintf(date, 16, L"%04d%02d%02d", y, mo, d);
    swprintf(time, 16, L"%02d%02d%02d", h, mi, s);
    swprintf(num, 24, L"%03d", seq);

    std::wstring out = pattern;
    ReplaceAll(out, L"{date}", date);
    ReplaceAll(out, L"{time}", time);
    ReplaceAll(out, L"{n}", num);
    return out;
}

std::wstring BuildFilePath(const std::wstring& dir, const std::wstring& pattern,
                           const wchar_t* ext, int seq)
{
    std::wstring name = ExpandPattern(pattern, seq);
    if (name.empty())
        name = ExpandPattern(L"capture_{date}_{time}", seq);
    if (ext && *ext)
    {
        std::wstring suffix = ext;
        if (name.size() < suffix.size() ||
            _wcsicmp(name.c_str() + name.size() - suffix.size(), suffix.c_str()) != 0)
            name += suffix;
    }
    std::wstring d = dir.empty() ? std::wstring(L".") : dir;
    while (d.size() > 3 && (d.back() == L'\\' || d.back() == L'/'))
        d.pop_back();
    return d + L"\\" + name;
}

void SplitPath(const std::wstring& path, std::wstring& dir, std::wstring& file)
{
    size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos)
    {
        dir = L".";
        file = path;
        return;
    }
    dir = path.substr(0, pos);
    file = path.substr(pos + 1);
    if (dir.empty())
        dir = L"\\";
}

std::wstring EllipsizePath(const std::wstring& path, size_t maxChars)
{
    if (path.size() <= maxChars)
        return path;
    // 优先保留盘符与文件名，目录部分省略
    std::wstring dir, file;
    SplitPath(path, dir, file);
    std::wstring head = dir.substr(0, 3);   // "C:\"
    std::wstring mid = L"…";
    size_t budget = maxChars > (head.size() + mid.size() + 3)
                  ? maxChars - head.size() - mid.size() : 4;
    if (file.size() > budget)
        file = mid + file.substr(file.size() - budget);
    return head + mid + file;
}
