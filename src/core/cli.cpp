// 无界面命令行自动化（--record / --shot）实现
// 契约与参数表见 cli.h。本文件不依赖 ImGui / 主窗口 / AppState，
// 自行建立 D3D11 设备 + WGC 会话 + MF 编码 + WASAPI 音频链路，复用既有模块。
//
// 踩坑记录（实现与排查时踩到的，改之前先看）：
// 1) 本程序是 GUI 子系统（/SUBSYSTEM:WINDOWS），默认没有控制台。用
//    AttachConsole(ATTACH_PARENT_PROCESS) 借父进程的控制台；若 stdout 已被
//    重定向（脚本 > out.txt）则直接用继承来的句柄。输出统一转 UTF-8 字节后
//    WriteFile —— wprintf 在「有控制台 / 重定向 / 无控制台」三种情形下行为不一致，
//    而脚本真正依赖的是重定向后的字节流。
// 2) cmd.exe 启动 GUI 子系统进程后**不会等待**它，因此「在 cmd 里直接敲命令看
//    输出」的文字可能晚于提示符出现；脚本里请用 start /wait 或重定向 stdout。
// 3) WGC 的帧回调跑在 free-threaded 池线程，Recorder 的写入内部有锁；但
//    Recorder::Init 会重置这些共享状态，故必须在「首帧到达后、置 recording 前」
//    完成 Init —— 与 GUI 一致：先有帧才知道源尺寸，也才能算裁剪区。
// 4) 时间戳统一 100ns：WGC 帧时间戳与 MFGetSystemTime 同一时钟基准，baseTime
//    归零后**负数一律丢弃**（Init 之前 / 基准切换瞬间的帧），不能钳到 0，
//    否则文件开头会堆一坨重复样本。
// 5) 停止必须两阶段：先停写入（g_recording=false）与音频，再 Recorder::Stop()
//    做 Finalize（可能阻塞数秒）。Finalize 期间不再响应 Ctrl+C，避免把文件写坏。
// 6) 日志：LogInit 的日志名是秒级时间戳，CLI 与 GUI 同秒启动会写进同一份文件。
//    本文件另外开一份 <时间>_cli.txt 记录 CLI 自身流程；但 LogInit **仍必须调用**，
//    否则 capture/recorder/audio 里的 LOG_* 会去写未初始化的临界区（log.cpp 的
//    g_cs 只有 LogInit 里才 InitializeCriticalSection）。
// 7) WinRT：capture.cpp 用 winrt::get_activation_factory，故本线程必须先
//    RoInitialize（winrt::init_apartment(multi_threaded)）。先 CoInitializeEx(MTA)
//    再 init_apartment 是兼容的（后者返回 S_FALSE，不报错）。
// 8) 单实例互斥量必须排在 CLI 分支之后（见 cli.h）：GUI 常驻托盘时再跑一次 CLI，
//    若先抢互斥量会被判成「已有实例」直接退出，命令什么都不做。
#include "cli.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <mfapi.h>
#include <mferror.h>    // MF_E_ALREADY_INITIALIZED
#include <d3d11.h>
#include <d3d11_4.h>    // ID3D11Multithread（SetMultithreadProtected）
#include <wrl/client.h>
#include <share.h>
#include <cstdio>
#include <cerrno>
#include <climits>
#include <cwchar>
#include <cwctype>
#include <cstdarg>
#include <string>
#include <vector>
#include <atomic>
#include <algorithm>

#include "core/log.h"
#include "core/util.h"
#include "core/version.h"
#include "settings/settings.h"
#include "capture/capture.h"
#include "recorder/recorder.h"
#include "audio/audio.h"
#include "audio/mixer.h"
#include "screenshot/screenshot.h"
#include "screenshot/longshot.h"

using Microsoft::WRL::ComPtr;

namespace {

// ---------------------------------------------------------------------------
// 全局运行状态（WGC 帧回调线程 / 音频采集线程读写，故一律原子量）
// ---------------------------------------------------------------------------
std::atomic<bool>      g_abort{ false };          // Ctrl+C / Ctrl+Break
std::atomic<bool>      g_recording{ false };      // 写入开关（Init 完成后才置位）
std::atomic<long long> g_baseTime{ 0 };           // 录制基准时刻（100ns，MF 时钟）
std::atomic<long long> g_writtenFrames{ 0 };      // 已送编码器的视频帧数
std::atomic<long long> g_audioOffset100ns{ 0 };   // 音画偏移（正数 = 音频延后）
std::atomic<float>     g_sysGain{ 1.0f };         // 系统声音增益（音量百分比换算）
std::atomic<float>     g_micGain{ 1.0f };         // 麦克风增益
std::atomic<int>       g_route{ 0 };              // 0=无 1=系统声音直写 2=麦克风直写 3=混音

ScreenCapture g_cap;
Recorder      g_rec;
AudioCapture  g_sysAudio;
AudioCapture  g_micAudio;
AudioMixer    g_mixer;

// 控制台句柄（stdout 只输出结果路径，其余信息走 stderr）
HANDLE g_out = INVALID_HANDLE_VALUE;
HANDLE g_err = INVALID_HANDLE_VALUE;

// CLI 自己的日志文件（<时间>_cli.txt），与 LogInit 的日志并存
FILE*        g_cliLog = nullptr;
std::wstring g_cliLogPath;

// 参数解析错误（CliParse 写入，CliRun 打印并返回 CliExitUsage）
std::wstring g_parseError;

// 帧 / 音频回调（定义在下方，StartCapture 用到帧回调，先前置声明）
void OnCaptureFrameCallback(ID3D11Texture2D* tex, long long ts100ns);
void WriteAudioTrack0(const BYTE* data, UINT32 bytes, long long ts100ns);

// 帧 / 音频回调（定义在下方；StartCapture 需要帧回调，故先前置声明）
void OnCaptureFrameCallback(ID3D11Texture2D* tex, long long ts100ns);
void WriteAudioTrack0(const BYTE* data, UINT32 bytes, long long ts100ns);

// 环境初始化进度（CliEnvShutdown 按已完成的步骤逐项收尾）
struct EnvState
{
    bool com    = false;
    bool winrt  = false;
    bool log    = false;
    bool cliLog = false;
    bool mf     = false;
    bool ctrl   = false;
};
EnvState g_env;

// ---------------------------------------------------------------------------
// 输出（stdout/stderr + CLI 日志）
// ---------------------------------------------------------------------------
void WriteLineTo(HANDLE h, const std::wstring& line)
{
    if (!h || h == INVALID_HANDLE_VALUE)
    {
        OutputDebugStringW((line + L"\n").c_str());
        return;
    }
    int n = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), (int)line.size(),
                                nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        return;
    std::string buf((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, line.c_str(), (int)line.size(),
                        buf.data(), n, nullptr, nullptr);
    buf += "\r\n";
    DWORD written = 0;
    WriteFile(h, buf.data(), (DWORD)buf.size(), &written, nullptr);
}

void CliLogWrite(const wchar_t* fmt, ...)
{
    if (!g_cliLog)
        return;
    wchar_t msg[2048] = {};
    va_list args;
    va_start(args, fmt);
    _vsnwprintf_s(msg, _countof(msg), _TRUNCATE, fmt, args);
    va_end(args);

    SYSTEMTIME st{};
    GetLocalTime(&st);
    fwprintf(g_cliLog, L"[%04u-%02u-%02u %02u:%02u:%02u.%03u] %s\n",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
             st.wMilliseconds, msg);
    fflush(g_cliLog);
}

// stdout：只放「结果路径」，脚本可直接取
void Out(const std::wstring& s)
{
    WriteLineTo(g_out, s);
    CliLogWrite(L"[O] %s", s.c_str());
}

// stderr：进度、统计、错误
void Note(const std::wstring& s)
{
    WriteLineTo(g_err, s);
    CliLogWrite(L"[N] %s", s.c_str());
}

void Err(const std::wstring& s)
{
    WriteLineTo(g_err, L"错误: " + s);
    CliLogWrite(L"[E] %s", s.c_str());
}

// ---------------------------------------------------------------------------
// 控制台 / DPI / 日志 / COM / MF
// ---------------------------------------------------------------------------
void EnsureConsole()
{
    if (GetConsoleWindow() != nullptr)
        SetConsoleOutputCP(CP_UTF8);          // 让控制台按 UTF-8 解释我们的字节流
    else if (AttachConsole(ATTACH_PARENT_PROCESS))
        SetConsoleOutputCP(CP_UTF8);

    g_out = GetStdHandle(STD_OUTPUT_HANDLE);
    g_err = GetStdHandle(STD_ERROR_HANDLE);
    if (!g_out || g_out == INVALID_HANDLE_VALUE)
        g_out = CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_EXISTING, 0, nullptr);
    if (!g_err || g_err == INVALID_HANDLE_VALUE)
        g_err = g_out;
}

void SetDpiAwareness()
{
    // PerMonitorV2（-4）。动态取函数地址：老系统没有该 API，且避免依赖
    // SDK 头里按 _WIN32_WINNT 条件声明的 DPI_AWARENESS_CONTEXT 类型
    using FnSetDpiCtx = BOOL(WINAPI*)(HANDLE);
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32)
    {
        auto fn = reinterpret_cast<FnSetDpiCtx>(
            GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
        if (fn && fn(reinterpret_cast<HANDLE>((INT_PTR)-4)))
            return;
    }
    SetProcessDPIAware();   // 兜底：系统级 DPI 感知
}

void CliLogInit()
{
    // 与 LogInit 同源目录，但文件名带 _cli 后缀：GUI 与 CLI 同秒启动时不会
    // 写进同一份文件（LogInit 的文件名只有秒级时间戳）
    const std::wstring dir = DataSubDir(L"log");
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t name[80] = {};
    swprintf_s(name, L"\\%04u%02u%02u_%02u%02u%02u_cli.txt",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    g_cliLogPath = dir + name;
    g_cliLog = _wfsopen(g_cliLogPath.c_str(), L"a, ccs=UTF-8", _SH_DENYNO);
}

void CliLogShutdown()
{
    if (!g_cliLog)
        return;
    CliLogWrite(L"===== CLI 退出 =====");
    fclose(g_cliLog);
    g_cliLog = nullptr;
}

BOOL WINAPI CtrlHandler(DWORD type)
{
    // 只接 Ctrl+C / Ctrl+Break：置中止标志，由录制循环正常走两阶段停止，
    // 保证 MP4 索引完整。窗口关闭事件不接（交给系统默认处理）
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT)
    {
        g_abort.store(true);
        return TRUE;
    }
    return FALSE;
}

int CliEnvInit()
{
    EnsureConsole();
    SetDpiAwareness();

    // COM：本线程全程 MTA（与 GUI 主线程一致；WGC/WASAPI/WIC 都按 MTA 用）
    if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)))
        g_env.com = true;

    // WinRT 套间：capture.cpp 的 get_activation_factory 依赖它。
    // 上面已按 MTA 初始化 COM 时这里返回 S_FALSE（不报错）；RPC_E_CHANGED_MODE
    // 说明线程已被别处以 STA 初始化，属异常，按失败处理但不致命
    try
    {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        g_env.winrt = true;
    }
    catch (...)
    {
        LOG_WARN(L"CLI: WinRT 套间初始化失败（可能已由其它方式初始化）");
    }

    LogInit();
    g_env.log = true;
    CliLogInit();
    g_env.cliLog = (g_cliLog != nullptr);
    CliLogWrite(L"===== CLI 启动 PID=%u =====", GetCurrentProcessId());
    CliLogWrite(L"命令行模式: %s", g_cliLogPath.c_str());

    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hr) && hr != MF_E_ALREADY_INITIALIZED)
    {
        Err(L"MFStartup 失败 (hr=0x" + std::to_wstring((unsigned)hr) + L")");
        return CliExitInit;
    }
    g_env.mf = (hr != MF_E_ALREADY_INITIALIZED);

    if (!SetConsoleCtrlHandler(CtrlHandler, TRUE))
        LOG_WARN(L"CLI: 注册 Ctrl+C 处理器失败（--duration 仍然有效）");
    else
        g_env.ctrl = true;

    return CliExitOk;
}

void CliEnvShutdown()
{
    if (g_env.ctrl)
        SetConsoleCtrlHandler(CtrlHandler, FALSE);
    if (g_env.mf)
        MFShutdown();
    CliLogShutdown();
    if (g_env.log)
        LogShutdown();
    if (g_env.winrt)
    {
        try { winrt::uninit_apartment(); } catch (...) {}
    }
    if (g_env.com)
        CoUninitialize();
}

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------
std::wstring LowerW(const std::wstring& s)
{
    std::wstring r;
    r.reserve(s.size());
    for (wchar_t c : s)
        r.push_back((wchar_t)towlower(c));
    return r;
}

bool ContainsNoCase(const std::wstring& hay, const std::wstring& needle)
{
    if (needle.empty())
        return false;
    return LowerW(hay).find(LowerW(needle)) != std::wstring::npos;
}

// 含点的小写扩展名（无扩展名返回空）
std::wstring ExtOf(const std::wstring& path)
{
    const size_t slash = path.find_last_of(L"\\/");
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash))
        return std::wstring();
    return LowerW(path.substr(dot));
}

int ShotFormatFromExt(const std::wstring& ext)
{
    for (int i = 0; i < ShotFormatCount; ++i)
    {
        if (ext == LowerW(ShotFormatExt(i)))
            return i;
    }
    // 别名：.jpeg / .tif
    if (ext == L".jpeg") return ShotFormatJpeg;
    if (ext == L".tif")  return ShotFormatTiff;
    return -1;
}

bool HasDirSuffix(const std::wstring& p)
{
    return !p.empty() && (p.back() == L'\\' || p.back() == L'/');
}

// 严格整数解析：整串必须都是数字（可带正负号），不接受 "_wtoi" 那种
// 「解析不了就返回 0」——`--duration abc` 会被当成 0，而 0 的语义是「一直录到
// Ctrl+C」，脚本里一个笔误就会变成永不停止的录制
bool ParseIntStrict(const std::wstring& s, int& out)
{
    if (s.empty())
        return false;
    size_t i = 0;
    if (s[0] == L'+' || s[0] == L'-')
        i = 1;
    if (i >= s.size())
        return false;
    for (size_t k = i; k < s.size(); ++k)
    {
        if (s[k] < L'0' || s[k] > L'9')
            return false;
    }
    errno = 0;
    wchar_t* end = nullptr;
    const long v = wcstol(s.c_str(), &end, 10);
    if (errno != 0 || end == s.c_str() || *end != L'\0' || v > INT_MAX || v < INT_MIN)
        return false;
    out = (int)v;
    return true;
}

std::wstring UniquePath(const std::wstring& dir, const std::wstring& pattern,
                        const wchar_t* ext)
{
    int seq = 1;
    for (int i = 0; i < 1000; ++i)
    {
        const std::wstring p = BuildFilePath(dir, pattern, ext, seq);
        if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES)
            return p;
        ++seq;
    }
    return BuildFilePath(dir, pattern, ext, seq);
}

void PumpMessages()
{
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

// ---------------------------------------------------------------------------
// 参数解析 / 校验
// ---------------------------------------------------------------------------
std::wstring NormalizeSource(const std::wstring& s)
{
    const std::wstring v = LowerW(s);
    if (v.empty() || v == L"monitor" || v == L"screen" || v == L"display")
        return L"monitor";
    if (v == L"window" || v == L"win")
        return L"window";
    if (v == L"region" || v == L"area" || v == L"rect")
        return L"region";
    return std::wstring();   // 非法
}

int ValidateOptions(const CliOptions& o, std::wstring& err)
{
    // 三个动作三选一：同时给两个说明调用方意图不明确，直接拒绝
    const int modes = (o.record ? 1 : 0) + (o.shot ? 1 : 0) + (o.longShot ? 1 : 0);
    if (modes > 1)
    {
        err = L"--record / --shot / --longshot 只能选一个";
        return CliExitUsage;
    }
    if (modes == 0)
    {
        err = L"缺少 --record / --shot / --longshot";
        return CliExitUsage;
    }

    const std::wstring source = NormalizeSource(o.source);
    if (source.empty())
    {
        err = L"--source 只能是 monitor / window / region";
        return CliExitUsage;
    }
    if (source == L"window" && o.title.empty())
    {
        err = L"--source window 需要配合 --title <窗口标题子串>";
        return CliExitUsage;
    }
    if (source != L"window" && !o.title.empty())
    {
        err = L"--title 只能与 --source window 一起使用";
        return CliExitUsage;
    }
    if (source == L"region")
    {
        if (o.region[2] <= 0 || o.region[3] <= 0)
        {
            err = L"--source region 需要 --region x,y,w,h（w/h 必须大于 0）";
            return CliExitUsage;
        }
        if (o.region[0] < 0 || o.region[1] < 0)
        {
            err = L"--region 的 x/y 不能为负数（相对所在显示器左上角）";
            return CliExitUsage;
        }
    }
    else if (o.region[2] > 0 || o.region[3] > 0)
    {
        err = L"指定了 --region 但 --source 不是 region";
        return CliExitUsage;
    }
    if (o.durationSec < 0 || o.durationSec > 86400)
    {
        err = L"--duration 取值范围 0..86400（秒）";
        return CliExitUsage;
    }
    if (o.fps != 0 && (o.fps < 1 || o.fps > 240))
    {
        err = L"--fps 取值范围 1..240（0 = 用 settings.json 的值）";
        return CliExitUsage;
    }
    return CliExitOk;
}

// ---------------------------------------------------------------------------
// D3D11 设备（只建裸设备，不建交换链：CLI 不渲染任何界面）
// ---------------------------------------------------------------------------
bool CreateDevice(ComPtr<ID3D11Device>& dev, ComPtr<ID3D11DeviceContext>& ctx,
                  std::wstring& err)
{
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
    };
    D3D_FEATURE_LEVEL got{};
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                   levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
                                   dev.GetAddressOf(), &got, ctx.GetAddressOf());
    if (FAILED(hr))
    {
        // 系统没装 11.1 运行库时传 11_1 会返回 E_INVALIDARG，去掉特性级别数组重试
        LOG_WARN(L"CLI: D3D11 设备创建失败(hr=0x%08lX), 降低要求重试", (unsigned long)hr);
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                               D3D11_CREATE_DEVICE_BGRA_SUPPORT |
                                   D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                               nullptr, 0, D3D11_SDK_VERSION,
                               dev.GetAddressOf(), &got, ctx.GetAddressOf());
    }
    if (FAILED(hr))
    {
        err = L"D3D11 设备创建失败 (hr=0x" + std::to_wstring((unsigned long)hr) + L")";
        return false;
    }

    // WGC 回调线程 / 音频线程 / 主线程共用同一设备，必须开多线程保护
    ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(ctx.As(&mt)))
        mt->SetMultithreadProtected(TRUE);

    {
        ComPtr<IDXGIDevice1> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC ad{};
        if (SUCCEEDED(dev.As(&dxgi)) &&
            SUCCEEDED(dxgi->GetAdapter(adapter.GetAddressOf())) &&
            SUCCEEDED(adapter->GetDesc(&ad)))
        {
            LOG_INFO(L"CLI: GPU 适配器 %s (专用显存 %u MB)", ad.Description,
                     ad.DedicatedVideoMemory / (1024 * 1024));
        }
    }
    LOG_INFO(L"CLI: D3D11 设备创建成功, 特性级别 0x%04X", (unsigned)got);
    return true;
}

// ---------------------------------------------------------------------------
// 画面来源
// ---------------------------------------------------------------------------
struct SourceTarget
{
    HMONITOR hmon = nullptr;
    HWND     hwnd = nullptr;
    RECT     crop{};          // 相对捕获帧左上角（region 来源），右/下不含
    bool     useCrop = false;
    std::wstring desc;
};

bool FindWindowByTitle(const std::wstring& needle, HWND& out)
{
    std::vector<WindowInfo> wins;
    if (!EnumerateWindows(wins, nullptr))
        return false;
    // 找不到时把候选窗口打到日志：用户写错标题子串时能立刻看到实际标题长什么样
    CliLogWrite(L"窗口枚举: 共 %zu 个可见顶层窗口", wins.size());
    // 先精确匹配（不区分大小写），再退化为子串匹配：标题常带「- 应用名」后缀
    for (const WindowInfo& w : wins)
    {
        if (_wcsicmp(w.title.c_str(), needle.c_str()) == 0)
        {
            out = w.hwnd;
            return true;
        }
    }
    for (const WindowInfo& w : wins)
    {
        if (ContainsNoCase(w.title, needle))
        {
            out = w.hwnd;
            return true;
        }
    }
    // 仍未命中：把候选标题记进日志（最多 10 条），方便用户对照实际标题改 --title
    for (size_t i = 0; i < wins.size() && i < 10; ++i)
        CliLogWrite(L"  候选窗口[%zu]: %s", i, wins[i].title.c_str());
    return false;
}

bool ResolveSource(const CliOptions& o, SourceTarget& s, std::wstring& err)
{
    const std::wstring source = NormalizeSource(o.source);
    if (source == L"window")
    {
        if (!FindWindowByTitle(o.title, s.hwnd))
        {
            err = L"找不到标题包含「" + o.title + L"」的可见窗口";
            return false;
        }
        wchar_t title[256] = {};
        GetWindowTextW(s.hwnd, title, 256);
        s.desc = std::wstring(L"窗口「") + title + L"」";
        return true;
    }

    if (source == L"region")
    {
        // 区域坐标相对「包含该点的显示器」左上角：多屏下用户写哪块屏的坐标都行
        POINT pt{ o.region[0], o.region[1] };
        s.hmon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        if (!GetMonitorInfoW(s.hmon, &mi))
        {
            err = L"取显示器信息失败";
            return false;
        }
        s.crop.left   = o.region[0] - mi.rcMonitor.left;
        s.crop.top    = o.region[1] - mi.rcMonitor.top;
        s.crop.right  = s.crop.left + o.region[2];
        s.crop.bottom = s.crop.top + o.region[3];
        s.useCrop = true;
        wchar_t buf[160] = {};
        swprintf_s(buf, L"显示器区域 %d,%d %dx%d", o.region[0], o.region[1],
                   o.region[2], o.region[3]);
        s.desc = buf;
        return true;
    }

    s.hmon = FindMonitor(L"");   // 空 = 主显示器
    s.desc = L"主显示器";
    return true;
}

// 首帧到达后才能知道帧尺寸，此时把裁剪区夹进画面内
bool ClampCrop(SourceTarget& s, UINT srcW, UINT srcH, std::wstring& err)
{
    if (!s.useCrop)
        return true;
    const LONG x0 = s.crop.left < 0 ? 0 : s.crop.left;
    const LONG y0 = s.crop.top < 0 ? 0 : s.crop.top;
    const LONG x1 = s.crop.right > (LONG)srcW ? (LONG)srcW : s.crop.right;
    const LONG y1 = s.crop.bottom > (LONG)srcH ? (LONG)srcH : s.crop.bottom;
    if (x1 - x0 < 2 || y1 - y0 < 2)
    {
        err = L"--region 区域超出画面范围或小于 2×2 像素（画面 " +
              std::to_wstring(srcW) + L"×" + std::to_wstring(srcH) + L"）";
        return false;
    }
    if (x0 != s.crop.left || y0 != s.crop.top || x1 != s.crop.right || y1 != s.crop.bottom)
    {
        // 夹到画面内是刻意的（多屏/坐标手误时仍能出片），但要说清楚实际录了哪块
        wchar_t warn[224] = {};
        swprintf_s(warn, L"--region 已夹到画面内: %ld,%ld %ldx%ld（画面 %ux%u）",
                   x0, y0, x1 - x0, y1 - y0, srcW, srcH);
        Note(warn);
        LOG_WARN(L"CLI: %s", warn);
    }
    s.crop = { x0, y0, x1, y1 };
    return true;
}

bool WaitFirstFrame(DWORD timeoutMs)
{
    const ULONGLONG t0 = GetTickCount64();
    while (GetTickCount64() - t0 < timeoutMs)
    {
        PumpMessages();
        ComPtr<ID3D11Texture2D> tex;
        UINT w = 0, h = 0;
        g_cap.GetLatestFrame(tex, w, h);
        if (tex && w > 0 && h > 0)
            return true;
        if (!g_cap.IsRunning())
            return false;
        Sleep(10);
    }
    return false;
}

bool StartCapture(const SourceTarget& s, ID3D11Device* device, bool includeCursor,
                  std::wstring& err)
{
    if (s.hwnd)
        return g_cap.StartForWindow(s.hwnd, device, includeCursor, OnCaptureFrameCallback,
                                    err);
    return g_cap.StartForMonitor(s.hmon, device, includeCursor, OnCaptureFrameCallback, err);
}

// ---------------------------------------------------------------------------
// 帧 / 音频回调（跑在 WGC / WASAPI 线程）
// ---------------------------------------------------------------------------
void OnCaptureFrameCallback(ID3D11Texture2D* tex, long long ts100ns)
{
    if (!g_recording.load())
        return;
    const long long t = ts100ns - g_baseTime.load();
    // t <= 0 一律丢弃（而不是钳到 0）：Init 之前与基准切换瞬间的帧没有合法时间轴
    if (t <= 0)
        return;
    g_rec.WriteVideoFrame(tex, t);
    g_writtenFrames.fetch_add(1);
}

void WriteAudioTrack0(const BYTE* data, UINT32 bytes, long long ts100ns)
{
    if (!g_recording.load())
        return;
    const long long t = ts100ns - g_baseTime.load();
    if (t <= 0)
        return;
    g_rec.WriteAudio(data, bytes, t, 0);   // 单音轨模式：混音结果固定写 track 0
}

void OnSysAudio(const BYTE* data, UINT32 bytes, long long ts100ns)
{
    if (g_route.load() == 3)
        g_mixer.Push(0, data, bytes, ts100ns);
    else if (g_route.load() == 1)
    {
        // 单路直通不经过 AudioMixer，增益得在这里补（与 GUI 同源，见 ApplyPcmGain）
        ApplyPcmGain(const_cast<BYTE*>(data), bytes, g_sysGain.load());
        WriteAudioTrack0(data, bytes, ts100ns);
    }
}

void OnMicAudio(const BYTE* data, UINT32 bytes, long long ts100ns)
{
    // 音画偏移只改写入时间戳（与 GUI 同源，只作用于麦克风：USB 麦克风常见固定延迟）
    const long long ts = ts100ns + g_audioOffset100ns.load();
    if (g_route.load() == 3)
        g_mixer.Push(1, data, bytes, ts);
    else if (g_route.load() == 2)
    {
        ApplyPcmGain(const_cast<BYTE*>(data), bytes, g_micGain.load());
        WriteAudioTrack0(data, bytes, ts);
    }
}

void StopAudioAll()
{
    g_sysAudio.Stop();
    g_micAudio.Stop();
    g_route.store(0);
    g_mixer.Reset();
}

// ---------------------------------------------------------------------------
// 输出路径解析
// ---------------------------------------------------------------------------
struct OutTarget
{
    std::wstring path;
    int          shotFormat = ShotFormatPng;
};

bool ResolveOutput(const CliOptions& o, const Settings& cfg, bool record,
                   OutTarget& t, std::wstring& err)
{
    std::wstring dir, pattern, ext;
    if (record)
    {
        dir = cfg.saveDir;
        pattern = cfg.recordPattern;
        ext = L".mp4";
    }
    else
    {
        dir = cfg.shotDir.empty() ? cfg.saveDir : cfg.shotDir;
        pattern = StripImageExtension(cfg.shotPattern);
        t.shotFormat = cfg.shotFormat;
        ext = ShotFormatExt(t.shotFormat);
    }

    if (o.out.empty())
    {
        // 缺省：按 settings.json 的目录与模板自动命名，同名自动加序号
        t.path = UniquePath(dir, pattern, ext.c_str());
        return true;
    }

    std::wstring p = o.out;
    const DWORD attr = GetFileAttributesW(p.c_str());
    const bool isDir = HasDirSuffix(p) ||
                       (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY));
    if (isDir)
    {
        std::wstring d = p;
        while (d.size() > 3 && (d.back() == L'\\' || d.back() == L'/'))
            d.pop_back();
        t.path = UniquePath(d, pattern, ext.c_str());
        return true;
    }

    p = ExpandPattern(p, 1);   // 支持 {date} / {time} / {n}
    const std::wstring curExt = ExtOf(p);
    if (record)
    {
        if (curExt.empty())
            p += L".mp4";
        else if (curExt != L".mp4")
        {
            err = L"--out 的扩展名必须是 .mp4（录制输出固定为 MP4 容器）";
            return false;
        }
    }
    else if (curExt.empty())
    {
        p += ext;
    }
    else
    {
        const int fmt = ShotFormatFromExt(curExt);
        if (fmt < 0)
        {
            err = L"不支持的图片扩展名 " + curExt +
                  L"（可用 .png/.jpg/.jpeg/.bmp/.tif/.tiff/.gif）";
            return false;
        }
        t.shotFormat = fmt;
    }
    t.path = p;
    return true;
}

// ---------------------------------------------------------------------------
// --shot
// ---------------------------------------------------------------------------
int RunShot(const CliOptions& o, const Settings& cfg)
{
    OutTarget t;
    std::wstring err;
    if (!ResolveOutput(o, cfg, false, t, err))
    {
        Err(err);
        return CliExitUsage;
    }
    std::wstring dir, file;
    SplitPath(t.path, dir, file);
    if (!EnsureDir(dir))
    {
        Err(L"输出目录不可用且无法创建: " + dir);
        return CliExitSave;
    }

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (!CreateDevice(dev, ctx, err))
    {
        Err(err);
        return CliExitInit;
    }

    SourceTarget src;
    if (!ResolveSource(o, src, err))
    {
        Err(err);
        return CliExitCapture;
    }
    Note(L"抓取画面: " + src.desc);
    if (!StartCapture(src, dev.Get(), cfg.includeCursor, err))
    {
        Err(err);
        return CliExitCapture;
    }
    if (!WaitFirstFrame(5000))
    {
        Err(L"5 秒内没有收到任何画面（WGC 捕获未产生帧）");
        g_cap.Stop();
        return CliExitCapture;
    }

    ImageBGRA frame;
    if (!GrabLatestFrame(g_cap, frame))
    {
        Err(L"取帧失败（无法把 GPU 纹理读回 CPU）");
        g_cap.Stop();
        return CliExitCapture;
    }
    g_cap.Stop();

    if (!ClampCrop(src, frame.w, frame.h, err))
    {
        Err(err);
        return CliExitUsage;
    }

    ImageBGRA out;
    if (src.useCrop)
    {
        if (!CropImage(frame, src.crop, out))
        {
            Err(L"裁剪区域无效");
            return CliExitUsage;
        }
    }
    else
    {
        out = std::move(frame);
    }

    if (!SaveImage(t.path, out, t.shotFormat))
    {
        Err(L"保存图片失败: " + t.path);
        return CliExitSave;
    }

    wchar_t stats[256] = {};
    swprintf_s(stats, L"已保存 %ux%u %s 截图", out.w, out.h,
               Utf8ToWide(ShotFormatShortName(t.shotFormat)).c_str());
    Note(stats);
    Out(t.path);   // stdout 只给结果路径
    return CliExitOk;
}

// ---------------------------------------------------------------------------
// --longshot
// ---------------------------------------------------------------------------
// 与 --shot 共用「建设备 → 定来源 → 开捕获 → 取首帧 → 裁剪」的前半段，
// 区别是把首帧交给长截屏引擎，由它自己重开捕获会话逐屏滚动拼接。
//
// 注意：同一台显示器不允许两个 WGC 会话同时拍（后开的那个会拿不到帧），
// 故这里取完首帧就 Stop，把屏幕让给引擎。
int RunLongShotCli(const CliOptions& o, const Settings& cfg)
{
    OutTarget t;
    std::wstring err;
    if (!ResolveOutput(o, cfg, false, t, err))
    {
        Err(err);
        return CliExitUsage;
    }
    std::wstring dir, file;
    SplitPath(t.path, dir, file);
    if (!EnsureDir(dir))
    {
        Err(L"输出目录不可用且无法创建: " + dir);
        return CliExitSave;
    }

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (!CreateDevice(dev, ctx, err))
    {
        Err(err);
        return CliExitInit;
    }

    SourceTarget src;
    if (!ResolveSource(o, src, err))
    {
        Err(err);
        return CliExitCapture;
    }
    Note(L"长截屏来源: " + src.desc);
    if (!StartCapture(src, dev.Get(), cfg.includeCursor, err))
    {
        Err(err);
        return CliExitCapture;
    }
    if (!WaitFirstFrame(5000))
    {
        Err(L"5 秒内没有收到任何画面（WGC 捕获未产生帧）");
        g_cap.Stop();
        return CliExitCapture;
    }

    ImageBGRA frame;
    if (!GrabLatestFrame(g_cap, frame))
    {
        Err(L"取帧失败（无法把 GPU 纹理读回 CPU）");
        g_cap.Stop();
        return CliExitCapture;
    }

    // 长截屏要按「屏幕坐标」重新开捕获会话并裁剪，故必须先拿到来源矩形
    RECT srcScreen{};
    if (!g_cap.SourceRect(srcScreen) || srcScreen.right <= srcScreen.left ||
        srcScreen.bottom <= srcScreen.top)
    {
        // 取不到时按主显示器矩形兜底（显示器来源下两者等价）
        MONITORINFO mi{ sizeof(mi) };
        HMONITOR hmon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
        if (GetMonitorInfoW(hmon, &mi))
            srcScreen = mi.rcMonitor;
        else
            srcScreen = RECT{ 0, 0, (LONG)frame.w, (LONG)frame.h };
    }
    g_cap.Stop();

    if (!ClampCrop(src, frame.w, frame.h, err))
    {
        Err(err);
        return CliExitUsage;
    }

    // 选区（屏幕坐标）：--region 给的是相对来源左上角的偏移，加上来源原点即可
    RECT region = srcScreen;
    if (src.useCrop)
    {
        region.left   = srcScreen.left + src.crop.left;
        region.top    = srcScreen.top  + src.crop.top;
        region.right  = srcScreen.left + src.crop.right;
        region.bottom = srcScreen.top  + src.crop.bottom;
    }

    // 首屏 = 首帧里对应选区的那块（引擎拿它兜底，也保证第一屏与用户看到的一致）
    ImageBGRA firstView;
    if (src.useCrop)
    {
        if (!CropImage(frame, src.crop, firstView))
            LOG_WARN(L"长截屏: 首屏裁剪失败，将由捕获首帧代替");
    }
    else
    {
        firstView = frame;
    }
    frame.Clear();

    LongShotOptions opt;
    opt.fillMode    = cfg.longShotFill;
    opt.interactive = false;   // CLI 无界面：自动滚到滚不动为止

    ImageBGRA out;
    std::wstring lsErr;
    const bool okLs = RunLongShot(GetModuleHandleW(nullptr), dev.Get(), firstView,
                                  region, opt, out, lsErr);
    if (!okLs || !out.Valid())
    {
        Err(lsErr.empty() ? L"长截屏失败（未生成图片）" : lsErr);
        return CliExitCapture;
    }
    if (!lsErr.empty())
        Note(lsErr);   // 非致命（例如「画面没有滚动」）：仍输出单屏结果

    if (!SaveImage(t.path, out, t.shotFormat))
    {
        Err(L"保存图片失败: " + t.path);
        return CliExitSave;
    }

    wchar_t stats[256] = {};
    swprintf_s(stats, L"已保存 %ux%u %s 长截屏", out.w, out.h,
               Utf8ToWide(ShotFormatShortName(t.shotFormat)).c_str());
    Note(stats);
    Out(t.path);   // stdout 只给结果路径
    return CliExitOk;
}

// ---------------------------------------------------------------------------
// --record
// ---------------------------------------------------------------------------
int RunRecord(const CliOptions& o, const Settings& cfg)
{
    OutTarget t;
    std::wstring err;
    if (!ResolveOutput(o, cfg, true, t, err))
    {
        Err(err);
        return CliExitUsage;
    }
    std::wstring dir, file;
    SplitPath(t.path, dir, file);
    if (!EnsureDir(dir))
    {
        Err(L"输出目录不可用且无法创建: " + dir);
        return CliExitSave;
    }

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (!CreateDevice(dev, ctx, err))
    {
        Err(err);
        return CliExitInit;
    }

    SourceTarget src;
    if (!ResolveSource(o, src, err))
    {
        Err(err);
        return CliExitCapture;
    }
    Note(L"录制画面: " + src.desc);
    if (!StartCapture(src, dev.Get(), cfg.includeCursor, err))
    {
        Err(err);
        return CliExitCapture;
    }
    if (!WaitFirstFrame(5000))
    {
        Err(L"5 秒内没有收到任何画面（WGC 捕获未产生帧）");
        g_cap.Stop();
        return CliExitCapture;
    }

    UINT srcW = 0, srcH = 0;
    {
        ComPtr<ID3D11Texture2D> tex;
        g_cap.GetLatestFrame(tex, srcW, srcH);
    }
    if (srcW == 0 || srcH == 0)
    {
        Err(L"取不到画面尺寸，无法开始录制");
        g_cap.Stop();
        return CliExitCapture;
    }
    if (!ClampCrop(src, srcW, srcH, err))
    {
        Err(err);
        g_cap.Stop();
        return CliExitUsage;
    }

    // ---- 音频：先探测两路可用性，再决定要不要给 MP4 建音轨（同 GUI 顺序）----
    bool sysOk = false, micOk = false;
    if (o.systemAudio)
    {
        std::wstring aerr;
        sysOk = g_sysAudio.Open(AudioRole::System, cfg.sysAudioDevice, aerr);
        if (!sysOk)
            Note(L"系统声音不可用，该路不录制: " + aerr);
    }
    if (o.mic)
    {
        std::wstring aerr;
        micOk = g_micAudio.Open(AudioRole::Mic, cfg.micDevice, aerr);
        if (!micOk)
            Note(L"麦克风不可用，该路不录制: " + aerr);
    }
    const bool withAudio = sysOk || micOk;

    // ---- 尺寸与码率：区域录制按裁剪区原分辨率（忽略分辨率档位，与 GUI 同源）----
    UINT recW = 0, recH = 0;
    if (src.useCrop)
    {
        recW = (UINT)(src.crop.right - src.crop.left) & ~1u;
        recH = (UINT)(src.crop.bottom - src.crop.top) & ~1u;
        if (recW < 2) recW = 2;
        if (recH < 2) recH = 2;
    }
    else
    {
        RecordOutputSize(srcW, srcH, cfg.recResolution, recW, recH);
    }
    const int fps = o.fps > 0 ? o.fps : cfg.fps;
    const int bitrate = ResolveRecordBitrateMbps(cfg, recW, recH);

    std::wstring rerr;
    if (!g_rec.Init(dev.Get(), t.path.c_str(), srcW, srcH, recW, recH,
                    (UINT)fps, (UINT)bitrate, withAudio, cfg.hwEncode,
                    cfg.audioBitrate, rerr, src.useCrop ? &src.crop : nullptr,
                    cfg.gopSec, /*dualAudio=*/false, cfg.videoCodec,
                    cfg.fragmentedMp4))
    {
        Err(L"录制初始化失败: " + rerr);
        StopAudioAll();
        g_cap.Stop();
        return CliExitRecord;
    }

    // ---- 混音与音频路由（两路都开才混音，单路直写；与 GUI 的路由语义一致）----
    g_mixer.Reset();
    g_mixer.SetChannels(sysOk, micOk);
    // 增益沿用 settings.json（百分比 -> 线性系数），与 GUI 同源
    g_mixer.Configure((float)cfg.sysVolume / 100.0f, (float)cfg.micVolume / 100.0f);
    g_mixer.SetOutput(WriteAudioTrack0);
    // 单路直通不经过混音器，增益要单独作用（否则只开一路时音量配置形同无效）
    g_sysGain.store((float)cfg.sysVolume / 100.0f);
    g_micGain.store((float)cfg.micVolume / 100.0f);
    g_audioOffset100ns.store((long long)cfg.audioOffsetMs * 10000LL);

    g_route.store(0);
    if (sysOk && !g_sysAudio.Start(OnSysAudio))
    {
        Note(L"系统声音采集启动失败，该路不录制");
        sysOk = false;
    }
    if (micOk && !g_micAudio.Start(OnMicAudio))
    {
        Note(L"麦克风采集启动失败，该路不录制");
        micOk = false;
    }
    if (sysOk && micOk)
        g_route.store(3);
    else if (sysOk)
        g_route.store(1);
    else if (micOk)
        g_route.store(2);

    // ---- 开录：Init 已完成，此时才允许回调写样本 ----
    g_writtenFrames.store(0);
    g_baseTime.store(MFGetSystemTime());
    g_recording.store(true);
    const ULONGLONG recStartTick = GetTickCount64();

    {
        wchar_t head[512] = {};
        swprintf_s(head, L"开始录制: %s（源 %ux%u → %ux%u, %d fps, %d Mbps, 音频=%s）",
                   t.path.c_str(), srcW, srcH, recW, recH, fps, bitrate,
                   (sysOk && micOk) ? L"系统声音+麦克风"
                                   : sysOk ? L"系统声音"
                                           : micOk ? L"麦克风" : L"无");
        Note(head);
    }
    if (o.durationSec > 0)
        Note(L"录制 " + std::to_wstring(o.durationSec) + L" 秒后自动停止（Ctrl+C 可提前停止）");
    else
        Note(L"持续录制，按 Ctrl+C 停止");

    // ---- 主循环：消息泵 + 每 10ms 检查时长 / 中止 / 设备状态 ----
    bool aborted = false, broken = false, lost = false, capStopped = false;
    bool audioBroken = false;
    for (;;)
    {
        PumpMessages();
        if (g_abort.load())
        {
            aborted = true;
            break;
        }
        const ULONGLONG elapsed = GetTickCount64() - recStartTick;
        if (o.durationSec > 0 && elapsed >= (ULONGLONG)o.durationSec * 1000ULL)
            break;
        if (g_rec.IsDeviceLost())
        {
            lost = true;
            break;
        }
        if (g_rec.IsSrcSizeBroken())
        {
            broken = true;
            break;
        }
        // 音频采集线程因设备失效退出：音轨已断但仍会继续录制，必须在 stderr 说清楚
        if ((sysOk && g_sysAudio.HasFailed()) || (micOk && g_micAudio.HasFailed()))
        {
            Note(L"警告: 音频采集中断（设备被拔出或被独占），后续音轨将是静音");
            audioBroken = true;
            sysOk = sysOk && !g_sysAudio.HasFailed();
            micOk = micOk && !g_micAudio.HasFailed();
        }
        if (!g_cap.IsRunning())
        {
            capStopped = true;
            break;
        }
        Sleep(10);
    }

    // ---- 两阶段停止：先停写入与音频，再 Finalize ----
    g_recording.store(false);
    StopAudioAll();
    Note(L"停止录制，正在保存（Finalize 可能耗时数秒）…");
    g_rec.Stop();
    g_cap.Stop();

    const ULONGLONG elapsedMs = GetTickCount64() - recStartTick;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    ULONGLONG bytes = 0;
    if (GetFileAttributesExW(t.path.c_str(), GetFileExInfoStandard, &fad))
        bytes = ((ULONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;

    {
        wchar_t stats[384] = {};
        swprintf_s(stats, L"录制结束: %lld 帧, 时长 %.1f 秒, 文件 %.2f MB",
                   (long long)g_writtenFrames.load(), (double)elapsedMs / 1000.0,
                   (double)bytes / (1024.0 * 1024.0));
        Note(stats);
    }

    if (bytes == 0)
    {
        Err(L"录制失败：输出文件为空或不存在: " + t.path);
        return CliExitSave;
    }

    Out(t.path);   // stdout 只给结果路径

    // 音频中途失效不算失败（视频与已录部分都完整），但要留在 stderr 供脚本判断
    if (audioBroken)
        Note(L"警告: 本次录音中途失去音频设备，音轨后半段为静音");

    if (lost)
    {
        Err(L"GPU 设备丢失（TDR / 驱动重置），录制已中止，文件已尽量 Finalize");
        return CliExitDeviceLost;
    }
    if (broken)
    {
        Err(L"画面源尺寸在录制中发生变化，录制已中止（已写入的部分仍可播放）");
        return CliExitRecord;
    }
    if (capStopped)
    {
        Err(L"画面捕获意外停止（窗口关闭 / 会话被系统结束），录制已中止");
        return CliExitCapture;
    }
    if (aborted)
    {
        Note(L"收到中断信号，已停止并保存");
        return CliExitAborted;
    }
    return CliExitOk;
}

}   // namespace

// ---------------------------------------------------------------------------
// 对外接口
// ---------------------------------------------------------------------------
void CliPrintUsage()
{
    EnsureConsole();
    const std::wstring lines[] = {
        L"Capture 命令行自动化",
        L"",
        L"用法:",
        L"  Capture.exe --record [选项]      录制到 MP4",
        L"  Capture.exe --shot   [选项]      抓取一帧保存为图片",
        L"  Capture.exe --longshot [选项]    长截屏：自动滚动并拼接成一整张长图",
        L"",
        L"通用选项:",
        L"  --out <路径>         输出文件；缺省按 settings.json 的目录/模板自动命名",
        L"                       录制给 .mp4；截图按扩展名决定格式（缺省用 settings 的格式）",
        L"                       也接受已存在的目录（自动生成文件名）",
        L"  --source <来源>      monitor（默认）| window | region",
        L"  --title <子串>       --source window 时按标题子串找窗口（不区分大小写）",
        L"  --region x,y,w,h     --source region 的裁剪区域（相对所在显示器左上角的像素）",
        L"  --duration <秒>      录制时长；0（默认）= 直到 Ctrl+C / 进程被终止",
        L"  --fps <帧率>         1..240；缺省用 settings.json 的值。注意这只写进编码器的",
        L"                       帧率声明，捕获仍按屏幕刷新率送帧（与 GUI 行为一致）",
        L"  --system-audio       录制系统声音（扬声器 Loopback）",
        L"  --mic                录制麦克风",
        L"  -h, --help           显示本帮助",
        L"  --version            显示版本",
        L"",
        L"输出约定: stdout 只输出结果文件路径（一行一个），进度与错误写 stderr。",
        L"退出码: 0 成功 / 1 参数错误 / 2 初始化失败 / 3 捕获失败 / 4 录制失败",
        L"        / 5 保存失败 / 6 被中断 / 7 GPU 设备丢失",
    };
    for (const std::wstring& l : lines)
        WriteLineTo(g_out, l);
}

bool CliParse(int argc, wchar_t** argv, CliOptions& o)
{
    g_parseError.clear();
    o = CliOptions{};
    if (argc <= 0 || argv == nullptr)
        return false;

    std::vector<std::wstring> args;
    args.reserve((size_t)argc);
    for (int i = 1; i < argc; ++i)
    {
        if (argv[i] != nullptr)
            args.emplace_back(argv[i]);
    }

    // 第一遍：是否命令行模式。只看动作参数（忽略 --name=value 形式的值部分）
    bool cli = false;
    for (const std::wstring& a : args)
    {
        const size_t eq = a.find(L'=');
        const std::wstring name = (eq == std::wstring::npos) ? a : a.substr(0, eq);
        if (name == L"--record" || name == L"--shot" || name == L"--longshot")
            cli = true;
    }
    if (!cli)
        return false;

    // 第二遍：解析。支持 "--name value" 与 "--name=value" 两种写法
    for (size_t i = 0; i < args.size(); ++i)
    {
        std::wstring a = args[i];
        std::wstring inlineVal;
        bool hasInline = false;
        if (a.rfind(L"--", 0) == 0)
        {
            const size_t eq = a.find(L'=');
            if (eq != std::wstring::npos)
            {
                inlineVal = a.substr(eq + 1);
                a = a.substr(0, eq);
                hasInline = true;
            }
        }

        auto takeValue = [&](std::wstring& dst) -> bool {
            if (hasInline)
            {
                dst = inlineVal;
                return true;
            }
            if (i + 1 >= args.size())
            {
                g_parseError = L"参数 " + a + L" 缺少取值";
                return false;
            }
            dst = args[++i];
            return true;
        };

        if (a == L"--record")
        {
            o.record = true;
        }
        else if (a == L"--shot")
        {
            o.shot = true;
        }
        else if (a == L"--longshot")
        {
            o.longShot = true;
        }
        else if (a == L"--out")
        {
            if (!takeValue(o.out)) return true;
        }
        else if (a == L"--source")
        {
            if (!takeValue(o.source)) return true;
        }
        else if (a == L"--title")
        {
            if (!takeValue(o.title)) return true;
        }
        else if (a == L"--duration")
        {
            std::wstring v;
            if (!takeValue(v)) return true;
            if (!ParseIntStrict(v, o.durationSec))
            {
                g_parseError = L"--duration 需要整数秒（例如 --duration 30）";
                return true;
            }
        }
        else if (a == L"--fps")
        {
            std::wstring v;
            if (!takeValue(v)) return true;
            if (!ParseIntStrict(v, o.fps))
            {
                g_parseError = L"--fps 需要整数（例如 --fps 60）";
                return true;
            }
        }
        else if (a == L"--region")
        {
            std::wstring v;
            if (!takeValue(v)) return true;
            int x = 0, y = 0, w = 0, h = 0;
            // 严格按 "a,b,c,d" 切四段再逐段解析：swscanf_s 的 %d 遇到 "10x20"
            // 会只读到 10 就停下，剩下的段全取到 0，用户看不出是写错了
            {
                std::wstring parts[4];
                int n = 0;
                size_t start = 0;
                for (;;)
                {
                    const size_t comma = v.find(L',', start);
                    if (n >= 4)
                    {
                        n = -1;   // 多于四段
                        break;
                    }
                    parts[n++] = (comma == std::wstring::npos)
                                     ? v.substr(start)
                                     : v.substr(start, comma - start);
                    if (comma == std::wstring::npos)
                        break;
                    start = comma + 1;
                }
                if (n != 4 || !ParseIntStrict(parts[0], x) || !ParseIntStrict(parts[1], y) ||
                    !ParseIntStrict(parts[2], w) || !ParseIntStrict(parts[3], h))
                {
                    g_parseError = L"--region 格式应为 x,y,w,h（例如 --region 0,0,1280,720）";
                    return true;
                }
            }
            o.region[0] = x;
            o.region[1] = y;
            o.region[2] = w;
            o.region[3] = h;
        }
        else if (a == L"--system-audio")
        {
            o.systemAudio = true;
        }
        else if (a == L"--mic")
        {
            o.mic = true;
        }
        else if (a == L"-h" || a == L"--help" || a == L"--version" || a == L"/?")
        {
            // 已在 CliRunFromCommandLine 处理，这里静默跳过
        }
        else
        {
            g_parseError = L"无法识别的参数: " + a;
        }
    }

    if (g_parseError.empty())
    {
        std::wstring verr;
        if (ValidateOptions(o, verr) != CliExitOk)
            g_parseError = verr;
    }
    return true;
}

int CliRun(const CliOptions& o)
{
    if (!g_parseError.empty())
    {
        EnsureConsole();
        Err(L"参数错误: " + g_parseError);
        CliPrintUsage();
        return CliExitUsage;
    }
    std::wstring verr;
    if (ValidateOptions(o, verr) != CliExitOk)
    {
        EnsureConsole();
        Err(L"参数错误: " + verr);
        CliPrintUsage();
        return CliExitUsage;
    }

    const int envRc = CliEnvInit();
    if (envRc != CliExitOk)
    {
        CliEnvShutdown();
        return envRc;
    }

    // 与模式无关的参数给一句提示（不当作错误：批处理脚本常复用同一组参数）
    if (o.shot)
    {
        if (o.durationSec > 0) Note(L"提示: --shot 忽略 --duration");
        if (o.systemAudio || o.mic) Note(L"提示: --shot 忽略 --system-audio / --mic");
    }
    if (o.longShot)
    {
        if (o.durationSec > 0) Note(L"提示: --longshot 忽略 --duration");
        if (o.systemAudio || o.mic) Note(L"提示: --longshot 忽略 --system-audio / --mic");
    }

    int rc = CliExitOk;
    {
        // 读 settings.json 只为拿默认 fps / 码率 / 编码格式 / 输出目录与模板。
        // LoadSettings 在文件缺失时会写一份默认配置（与 GUI 启动行为一致）
        Settings cfg;
        LoadSettings(cfg);
        FillDefaults(cfg);
        CliLogWrite(L"设置: fps=%d, 码率=%d, 分辨率档=%d, 编码=%d, hw=%d, 音频=%d/%d",
                    cfg.fps, cfg.bitrateMbps, cfg.recResolution, cfg.videoCodec,
                    cfg.hwEncode ? 1 : 0, cfg.withSystemAudio ? 1 : 0,
                    cfg.withMic ? 1 : 0);
        rc = o.longShot ? RunLongShotCli(o, cfg)
                        : (o.shot ? RunShot(o, cfg) : RunRecord(o, cfg));
    }

    CliLogWrite(L"CLI 退出码: %d", rc);
    CliEnvShutdown();
    return rc;
}

int CliRunFromCommandLine()
{
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv == nullptr)
        return -1;

    bool wantHelp = false, wantVersion = false;
    for (int i = 1; i < argc; ++i)
    {
        if (argv[i] == nullptr)
            continue;
        if (wcscmp(argv[i], L"-h") == 0 || wcscmp(argv[i], L"--help") == 0 ||
            wcscmp(argv[i], L"/?") == 0)
            wantHelp = true;
        if (wcscmp(argv[i], L"--version") == 0)
            wantVersion = true;
    }

    CliOptions o;
    const bool cliMode = CliParse(argc, argv, o);

    if (!cliMode)
    {
        if (wantHelp)
        {
            CliPrintUsage();
            LocalFree(argv);
            return 0;
        }
        if (wantVersion)
        {
            EnsureConsole();
            WriteLineTo(g_out, L"Capture " + Utf8ToWide(CAPTURE_VERSION_STR) +
                                   L"（命令行: --record / --shot，详见 --help）");
            LocalFree(argv);
            return 0;
        }
        LocalFree(argv);
        return -1;   // 不是命令行模式，交回 GUI
    }

    if (wantHelp)
    {
        CliPrintUsage();
        LocalFree(argv);
        return 0;
    }
    if (wantVersion)
    {
        EnsureConsole();
        WriteLineTo(g_out, L"Capture " + Utf8ToWide(CAPTURE_VERSION_STR));
        LocalFree(argv);
        return 0;
    }

    const int rc = CliRun(o);
    LocalFree(argv);
    return rc;
}
