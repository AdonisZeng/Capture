#include "crash.h"
#include "log.h"       // LOG_INFO / LOG_WARN：只用于正常路径，崩溃处理器内绝不调用
#include "util.h"      // DataSubDir：转储与日志/配置共用同一个数据根

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>   // MiniDumpWriteDump（工程需链接 dbghelp.lib）
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

// 链接器为每个映像提供的基址符号。取模块基址走它而不是 GetModuleHandleW：
// 后者要拿加载器锁，而崩溃很可能正发生在持有该锁的时候（此时再抢就是永久死锁）。
extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace
{
// ---------------------------------------------------------------------------
// 崩溃处理器内部工具
// 纪律：只用栈缓冲；不做堆分配；不加锁；不调 LOG_*；不弹任何 UI。
// ---------------------------------------------------------------------------

// 防重入：多个线程同时崩溃时只有第一个写转储，其余原地挂起，
// 由第一个线程最后的 ExitProcess 统一终止进程（挂起线程不会拖住退出）。
volatile LONG g_crashEntered = 0;

constexpr int kPathMax = 1024;   // 路径缓冲（超长路径的极端情况放弃写盘）
constexpr int kNameMax = 64;     // crash_yyyyMMdd_HHmmss
constexpr int kLineMax = 512;    // 说明文件单行缓冲
constexpr int kTextMax = 8192;   // 说明文件总缓冲

// WriteFile 可能短写，循环补齐；失败即放弃（文本不完整也好过没有）
void WriteAll(HANDLE file, const char* data, DWORD bytes)
{
    DWORD done = 0;
    while (done < bytes)
    {
        DWORD written = 0;
        if (!WriteFile(file, data + done, bytes - done, &written, nullptr) || written == 0)
            return;
        done += written;
    }
}

// 追加纯 ASCII 文本：越界静默截断，绝不写穿缓冲
void AppendAscii(char* buf, int cap, int& len, const char* s)
{
    if (!buf || !s)
        return;
    while (*s && len < cap - 1)
        buf[len++] = *s++;
    buf[len] = '\0';
}

// 追加宽串（转成 UTF-8 字节）：说明文件统一按 UTF-8 落盘，中文路径不会丢。
// 转换失败返回 false，调用方据此放弃写说明文件（宁可没有，也不写半截乱码）。
bool AppendUtf8(char* buf, int cap, int& len, const wchar_t* w)
{
    if (!buf || !w)
        return false;
    if (len >= cap - 1)
        return true;   // 缓冲已满属正常截断，不算失败
    const int room = cap - 1 - len;
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, buf + len, room, nullptr, nullptr);
    if (n <= 0)
        return false;
    if (n > 1)
        len += n - 1;
    buf[len] = '\0';
    return true;
}

// 写一行：先 _vsnwprintf_s 到栈上缓冲（截断安全、保证 NUL 结尾），再转 UTF-8 追加。
// 注意宽字符 printf 的 %s 对应 wchar_t*，参数全是宽串，不存在宽窄混用。
bool AppendLine(char* buf, int cap, int& len, const wchar_t* fmt, ...)
{
    wchar_t line[kLineMax];
    va_list args;
    va_start(args, fmt);
    _vsnwprintf_s(line, kLineMax, _TRUNCATE, fmt, args);
    va_end(args);
    line[kLineMax - 1] = L'\0';

    const bool ok = AppendUtf8(buf, cap, len, line);
    AppendAscii(buf, cap, len, "\r\n");
    return ok;
}

// crash_yyyyMMdd_HHmmss：GetLocalTime 取时间，格式化只写进栈缓冲
void FormatStamp(wchar_t* out, int cap)
{
    SYSTEMTIME st{};
    GetLocalTime(&st);
    swprintf_s(out, static_cast<size_t>(cap), L"crash_%04u%02u%02u_%02u%02u%02u",
               static_cast<unsigned>(st.wYear), static_cast<unsigned>(st.wMonth),
               static_cast<unsigned>(st.wDay), static_cast<unsigned>(st.wHour),
               static_cast<unsigned>(st.wMinute), static_cast<unsigned>(st.wSecond));
}

// 说明文件：异常码、地址、模块、PID/TID、系统版本、转储文件名。
// 全 ASCII 标签 + UTF-8 内容，记事本直接可读；写失败就静默跳过（此时也只剩 dump 一条线索）。
void WriteCrashText(const wchar_t* txtPath, const wchar_t* dmpName, bool dumpOk,
                    const EXCEPTION_POINTERS* info)
{
    char text[kTextMax];
    int len = 0;
    text[0] = '\0';

    SYSTEMTIME st{};
    GetLocalTime(&st);

    wchar_t exePath[kPathMax] = L"";
    if (GetModuleFileNameW(nullptr, exePath, kPathMax) == 0)
        wcscpy_s(exePath, L"(unknown)");

    // 模块基址取链接器的映像基址符号，不调任何需要加载器锁的 API
    const unsigned long long moduleBase =
        static_cast<unsigned long long>(reinterpret_cast<ULONG_PTR>(&__ImageBase));

    const DWORD code = (info && info->ExceptionRecord) ? info->ExceptionRecord->ExceptionCode : 0;
    const unsigned long long addr =
        (info && info->ExceptionRecord)
            ? static_cast<unsigned long long>(
                  reinterpret_cast<ULONG_PTR>(info->ExceptionRecord->ExceptionAddress))
            : 0ULL;

    // 系统版本：GetVersionExW 直接读内核共享数据，不碰加载器锁也不分配内存。
    // 本工程的 app.manifest 声明了 supportedOS，取到的是真实版本而不是兼容值。
    wchar_t osText[128] = L"(unknown)";
    {
        OSVERSIONINFOEXW vi{};
        vi.dwOSVersionInfoSize = sizeof(vi);
#pragma warning(suppress : 4996)
        if (GetVersionExW(reinterpret_cast<OSVERSIONINFOW*>(&vi)) != FALSE)
            swprintf_s(osText, L"%u.%u build %u",
                       static_cast<unsigned>(vi.dwMajorVersion),
                       static_cast<unsigned>(vi.dwMinorVersion),
                       static_cast<unsigned>(vi.dwBuildNumber));
    }

    bool convertOk = true;
    convertOk &= AppendLine(text, kTextMax, len, L"Capture 崩溃报告");
    AppendLine(text, kTextMax, len, L"生成时间: %04u-%02u-%02u %02u:%02u:%02u",
               static_cast<unsigned>(st.wYear), static_cast<unsigned>(st.wMonth),
               static_cast<unsigned>(st.wDay), static_cast<unsigned>(st.wHour),
               static_cast<unsigned>(st.wMinute), static_cast<unsigned>(st.wSecond));
    AppendLine(text, kTextMax, len, L"异常代码: 0x%08X", static_cast<unsigned>(code));
    AppendLine(text, kTextMax, len, L"异常地址: 0x%016llX", addr);
    AppendLine(text, kTextMax, len, L"模块基址: 0x%016llX", moduleBase);
    convertOk &= AppendLine(text, kTextMax, len, L"模块路径: %s", exePath);
    AppendLine(text, kTextMax, len, L"进程 ID : %u", GetCurrentProcessId());
    AppendLine(text, kTextMax, len, L"线程 ID : %u", GetCurrentThreadId());
    convertOk &= AppendLine(text, kTextMax, len, L"系统版本: %s", osText);
    if (dumpOk)
        AppendLine(text, kTextMax, len, L"转储文件: %s", dmpName);
    else
        AppendLine(text, kTextMax, len, L"转储文件: 写入失败，未能生成 %s", dmpName);

    // 宽转 UTF-8 失败（极端情况）就不留这个半截文件
    if (!convertOk)
        return;

    HANDLE file = CreateFileW(txtPath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return;
    WriteAll(file, text, static_cast<DWORD>(len));
    CloseHandle(file);
}

// 顶层未处理异常过滤器。这里的一切都必须是「不会失败、不会阻塞」的操作。
LONG WINAPI CrashFilter(EXCEPTION_POINTERS* info)
{
    if (InterlockedCompareExchange(&g_crashEntered, 1, 0) != 0)
    {
        // 已有线程在处理：本线程什么都不做，挂着等 ExitProcess
        for (;;)
            Sleep(1000);
    }

    const DWORD code = (info && info->ExceptionRecord) ? info->ExceptionRecord->ExceptionCode : 0;

    wchar_t stamp[kNameMax] = L"crash";
    FormatStamp(stamp, kNameMax);

    wchar_t dmpName[kNameMax + 8] = L"";
    swprintf_s(dmpName, L"%s.dmp", stamp);

    wchar_t dmpPath[kPathMax] = L"";
    wchar_t txtPath[kPathMax] = L"";
    bool haveDir = false;

    // 目录必须真实存在才能 CreateFileW，DataSubDir 内部逐级创建。
    // 它有一次少量堆分配（无可避免），任何异常都不许从过滤器里逃出去。
    try
    {
        const std::wstring dir = DataSubDir(L"log");
        if (!dir.empty())
        {
            // 用可截断的 _snwprintf_s 而不是 swprintf_s：后者在缓冲不足时会走
            // 无效参数处理器直接终止进程。路径超长时宁可放弃写盘（返回 <0）
            const int nDmp = _snwprintf_s(dmpPath, kPathMax, _TRUNCATE,
                                          L"%s\\%s", dir.c_str(), dmpName);
            const int nTxt = _snwprintf_s(txtPath, kPathMax, _TRUNCATE,
                                          L"%s\\%s.txt", dir.c_str(), stamp);
            haveDir = (nDmp > 0 && nTxt > 0);
        }
    }
    catch (...)
    {
        haveDir = false;
    }

    bool dumpOk = false;
    if (haveDir)
    {
        HANDLE file = CreateFileW(dmpPath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE)
        {
            MINIDUMP_EXCEPTION_INFORMATION mei{};
            mei.ThreadId = GetCurrentThreadId();
            mei.ExceptionPointers = info;
            mei.ClientPointers = FALSE;

            const MINIDUMP_TYPE type =
                static_cast<MINIDUMP_TYPE>(MiniDumpWithDataSegs | MiniDumpWithThreadInfo);
            if (MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file, type,
                                  info ? &mei : nullptr, nullptr, nullptr) != FALSE)
                dumpOk = true;
            CloseHandle(file);

            // 写失败时删掉半截文件：残留的 dmp 会被下次启动当成「最新转储」反复提示
            if (!dumpOk)
                DeleteFileW(dmpPath);
        }
    }

    // dump 写不出来（目录不可写、dbghelp 缺失等）也要尽量留下文本，
    // 异常码 + 异常地址 + 模块路径足以定位大半问题
    if (haveDir)
        WriteCrashText(txtPath, dmpName, dumpOk, info);

    // 进程就此终止，不返回给系统继续执行（返回也只会再崩一次）。
    // 用 TerminateProcess 而不是 ExitProcess：后者会跑 CRT atexit 与 DLL 析构，
    // 崩溃时刻这些路径极可能在等一个已被破坏的锁，进程会挂在任务管理器里不消失
    // （转储与 txt 此时都已写完，没有数据会丢）
    TerminateProcess(GetCurrentProcess(), code ? code : 1);
    // TerminateProcess 正常情况下不会返回；显式 return 满足编译器的返回值检查
    return EXCEPTION_EXECUTE_HANDLER;
}

// ---------------------------------------------------------------------------
// 转储文件扫描（正常路径，可自由使用 STL 与日志）
// ---------------------------------------------------------------------------

struct CrashEntry
{
    std::wstring stamp;   // 15 位时间戳 yyyyMMdd_HHmmss，字典序即时间序
    std::wstring name;    // 文件名（不含目录）
    std::wstring dmp;     // dmp 完整路径
    std::wstring txt;     // 同名 txt 完整路径（可能不存在）
};

// 认文件名：crash_yyyyMMdd_HHmmss.dmp 或 seen_crash_yyyyMMdd_HHmmss.dmp。
// 只认严格格式，避免把用户手工放进来的其它 dmp 当成自家转储删掉/提示。
bool ParseCrashName(const wchar_t* name, std::wstring& stamp)
{
    if (!name || !*name)
        return false;
    std::wstring s(name);
    if (s.compare(0, 5, L"seen_") == 0)
        s.erase(0, 5);
    if (s.size() != 6 + 15 + 4)          // crash_ + 时间戳 + .dmp
        return false;
    if (s.compare(0, 6, L"crash_") != 0)
        return false;
    if (s.compare(s.size() - 4, 4, L".dmp") != 0)
        return false;
    for (size_t i = 6; i < 21; ++i)
    {
        const wchar_t c = s[i];
        const bool digit = (c >= L'0' && c <= L'9');
        const bool underscore = (i == 14 && c == L'_');   // yyyyMMdd_HHmmss 的分隔符
        if (!digit && !underscore)
            return false;
    }
    stamp = s.substr(6, 15);
    return true;
}

bool FileExists(const std::wstring& path)
{
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

// 收集目录下的转储，不排序。
// includeSeen=true 时连已提示过的 seen_ 前缀一起收（清理用）；
// false 时只收未提示过的（启动提示用，否则同一份转储每次启动都会再提示一遍）。
void CollectCrashDumps(const std::wstring& dir, std::vector<CrashEntry>& out, bool includeSeen)
{
    // 两个模式分开扫：FindFirstFileW 的 "crash_*.dmp" 匹配不到 "seen_crash_*.dmp"
    const wchar_t* const kPatterns[] = { L"\\crash_*.dmp", L"\\seen_crash_*.dmp" };
    const size_t patternCount = includeSeen ? 2 : 1;
    for (size_t p = 0; p < patternCount; ++p)
    {
        const wchar_t* suffix = kPatterns[p];
        WIN32_FIND_DATAW fd{};
        const std::wstring pattern = dir + suffix;
        HANDLE find = FindFirstFileW(pattern.c_str(), &fd);
        if (find == INVALID_HANDLE_VALUE)
            continue;
        do
        {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
                continue;
            CrashEntry entry;
            if (!ParseCrashName(fd.cFileName, entry.stamp))
                continue;
            entry.name = fd.cFileName;
            entry.dmp = dir + L"\\" + entry.name;
            entry.txt = entry.dmp;
            entry.txt.replace(entry.txt.size() - 4, 4, L".txt");
            out.push_back(entry);
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
}

// 时间戳升序（旧 -> 新）
void SortByStamp(std::vector<CrashEntry>& entries)
{
    std::sort(entries.begin(), entries.end(),
              [](const CrashEntry& a, const CrashEntry& b) { return a.stamp < b.stamp; });
}
}   // namespace

// ---------------------------------------------------------------------------
// 对外接口
// ---------------------------------------------------------------------------

void InstallCrashHandler()
{
    // 直接接管顶层未处理异常。项目里此前没有别的过滤器，无需链式调用。
    SetUnhandledExceptionFilter(CrashFilter);
}

bool TakeCrashReport(std::wstring& dmpPath, std::wstring& txtPath)
{
    const std::wstring dir = DataSubDir(L"log");
    std::vector<CrashEntry> entries;
    CollectCrashDumps(dir, entries, /*includeSeen=*/false);
    if (entries.empty())
        return false;

    SortByStamp(entries);
    CrashEntry latest = entries.back();

    // 改名加 seen_ 前缀：下次启动不再重复提示。改名失败不影响本次提示，
    // 出参一律给「改名之后真实存在的路径」，调用方拿到就能直接打开或展示。
    const std::wstring seenDmp = dir + L"\\seen_" + latest.name;
    std::wstring seenTxt = seenDmp;
    seenTxt.replace(seenTxt.size() - 4, 4, L".txt");

    if (FileExists(latest.dmp) &&
        MoveFileExW(latest.dmp.c_str(), seenDmp.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE)
        latest.dmp = seenDmp;
    if (FileExists(latest.txt) &&
        MoveFileExW(latest.txt.c_str(), seenTxt.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE)
        latest.txt = seenTxt;

    dmpPath = latest.dmp;
    txtPath = FileExists(latest.txt) ? latest.txt : std::wstring();

    LOG_WARN(L"发现上次崩溃的转储: %s（说明文件: %s）",
             dmpPath.c_str(), txtPath.empty() ? L"无" : txtPath.c_str());
    return true;
}

void CleanupCrashDumps(int keep)
{
    if (keep <= 0)
        keep = 10;

    const std::wstring dir = DataSubDir(L"log");
    std::vector<CrashEntry> entries;
    CollectCrashDumps(dir, entries, /*includeSeen=*/true);
    if (static_cast<int>(entries.size()) <= keep)
        return;

    SortByStamp(entries);
    const size_t removeCount = entries.size() - static_cast<size_t>(keep);

    unsigned removed = 0;
    for (size_t i = 0; i < removeCount; ++i)
    {
        // dmp 与同名 .txt 一起清；删不掉（被调试器占用等）不影响其余文件
        const bool ok = DeleteFileW(entries[i].dmp.c_str()) != FALSE;
        if (FileExists(entries[i].txt))
            DeleteFileW(entries[i].txt.c_str());
        if (ok)
            ++removed;
    }

    LOG_INFO(L"崩溃转储清理: 删除 %u/%zu 份旧转储, 保留最近 %d 份",
             removed, removeCount, keep);

    // 孤立说明文件：MiniDumpWriteDump 失败时只留下 crash_*.txt（同名 dmp 已被删），
    // 它们扫不到 dmp 条目、也不会被提示，不清就会在 log 目录里无限累积。
    // 这里按同样的时间戳规则单独轮转一遍
    {
        WIN32_FIND_DATAW fd{};
        const std::wstring pattern = dir + L"\\crash_*.txt";
        HANDLE find = FindFirstFileW(pattern.c_str(), &fd);
        if (find != INVALID_HANDLE_VALUE)
        {
            std::vector<std::wstring> orphans;
            do
            {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
                    continue;
                const std::wstring name(fd.cFileName);
                // 只认严格的 crash_yyyyMMdd_HHmmss.txt（与 ParseCrashName 同源规则）
                if (name.size() != 6 + 15 + 4)
                    continue;
                std::wstring stamp;
                std::wstring asDmp = name;
                asDmp.replace(asDmp.size() - 4, 4, L".dmp");
                if (!ParseCrashName(asDmp.c_str(), stamp))
                    continue;
                orphans.push_back(name);
            } while (FindNextFileW(find, &fd));
            FindClose(find);

            if (static_cast<int>(orphans.size()) > keep)
            {
                std::sort(orphans.begin(), orphans.end());   // 字典序即时间序
                const size_t drop = orphans.size() - static_cast<size_t>(keep);
                for (size_t i = 0; i < drop; ++i)
                    DeleteFileW((dir + L"\\" + orphans[i]).c_str());
                LOG_INFO(L"崩溃说明文件清理: 删除 %zu 份孤立 txt", drop);
            }
        }
    }
}
