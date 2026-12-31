// Capture - 屏幕截取 / 录制工具
// Win32 + DX11 + ImGui UI + WGC 捕获 + MF(H.264/AAC) 编码 + WASAPI Loopback 音频
// UI 层已拆分至 src/ui/，本文件只负责：窗口/设备初始化、消息分发、录制状态机、动作执行
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commdlg.h>        // GetSaveFileNameW（另存为）
#include <mfapi.h>
#include <shellapi.h>
#include <wtsapi32.h>       // WTSRegisterSessionNotification / WM_WTSSESSION_CHANGE（解锁/远控切换自愈）
#include <wrl/client.h>
#include <string>
#include <vector>
#include <algorithm>   // std::max：另存为对话框的文件名缓冲
#include <cstdio>
#include <thread>

#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"
#include "app_state.h"
#include "graphics/graphics.h"
#include "capture/capture.h"
#include "recorder/recorder.h"
#include "recorder/gif_export.h"
#include "audio/audio.h"
#include "audio/mixer.h"
#include "audio/audio_fx.h"
#include "screenshot/screenshot.h"
#include "screenshot/snipping.h"
#include "screenshot/annotate.h"
#include "settings/settings.h"
#include "core/log.h"
#include "core/util.h"
#include "core/hotkey.h"
#include "core/autostart.h"
#include "core/trayicon.h"
#include "core/appicon.h"
#include "core/update.h"
#include "core/crash.h"
#include "core/cli.h"
#include "core/share.h"
#include "ocr/ocr.h"
#include "translate/translate.h"
#include "ui/ocr_window.h"
#include "ui/pin_window.h"
#include "ui/overlay_bar.h"
#include "ui/live_annot.h"
#include "ui/ui_app.h"
#include "ui/ui_theme.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg,
                                                             WPARAM wParam, LPARAM lParam);

// 热键 ID 来自 core/hotkey.h
// 预览刷新间隔（20fps；录制写帧仍为捕获满帧，不受影响）
constexpr DWORD kPreviewIntervalMs = 50;
// 界面左上角标识用的图标像素尺寸（ico 内含 64x64 档位，绘制时缩放到 32px）
constexpr UINT kNavIconPx = 64;

// 主窗口类名：单实例检测要先 FindWindow 才能把已有实例唤起来，故提到文件作用域
const wchar_t kMainWndClass[] = L"CaptureWndClass";
// 第二个实例发给已有实例的唤醒消息（收到后恢复并显示主窗口）
#define WM_CAPTURE_WAKE (WM_APP + 111)

// 区域录制的两阶段流程与录制入口互相调用（RequestStartRecording 在选完区域后
// 调 StartRecording，StartRecording 前的守卫又可能先进区域阶段），这里前置声明
static void RestoreWindowAfterRegion();
static bool PickRecordRegion();
static void StartRecording();

// ---------------------------------------------------------------------------
// 全局对象
// ---------------------------------------------------------------------------
static Graphics    g_gfx;
static ScreenCapture g_cap;
static Recorder    g_rec;
static AudioCapture g_sysAudio;   // 系统声音（扬声器回放 Loopback）
static AudioCapture g_micAudio;   // 麦克风（录音设备采集）
static AudioMixer  g_mixer;       // 两路同时开启时把两路合成一条 48kHz 立体声流
static AudioFx     g_micFx;       // 麦克风增强链：降噪 / AGC / 回声抑制（只处理麦克风）
static TrayIcon    g_tray;
static HotkeyManager g_hotkey;
static UiApp       g_ui;
static Settings    g_cfg;
static AppState    g_st;
static HWND        g_hwnd = nullptr;
// 资源管理器重启广播（"TaskbarCreated"），注册一次供 WndProc 比对
static UINT        g_taskbarCreatedMsg = 0;

// 截图两阶段：先隐藏主窗口等新帧（否则冻结帧里会有本程序窗口），再进框选
enum class ShotPhase
{
    None,       // 空闲
    WaitFrame,  // 已隐藏主窗口，等待 WGC 送来不含本窗口的新帧
};

// 区域录制两阶段：与截图同理，等帧期间主循环照常转圈
enum class RecPhase
{
    None,            // 空闲
    WaitRegionFrame, // 已隐藏主窗口，等新帧后再弹区域框选遮罩
};

static ULONGLONG g_lastPreviewTick = 0;   // 预览节流
static ULONGLONG g_overlayPreviewUntil = 0;  // 空闲预览悬浮控制条的到期时刻
static int       g_recSeq = 0;            // 同名文件序号
static int       g_shotSeq = 0;
static bool      g_quitPending = false;    // 录制中请求退出：等录制收尾后再销毁窗口
static bool      g_deviceLost = false;     // GPU 设备已丢失：保存已录内容后退出
static ShotPhase g_shotPhase = ShotPhase::None;
static ULONGLONG g_shotHideTick = 0;       // 隐藏主窗口的时刻
static long long g_shotFrameMark = 0;      // 隐藏时的帧计数，用于判断新帧是否到达
static bool      g_shotRestoreWin = false; // 框选结束后是否需要恢复主窗口
// 本次截图是否为「长截屏」入口（热键/按钮）。长截屏仍需框选选区域，
// 区别只在框选里预先选中「长截屏」动作，省去用户再点一次操作栏按钮
static bool      g_shotLongShot = false;
static bool      g_shotTranslate = false;   // 本次截图是否为「截图翻译」热键/按钮入口
// 本次截图已为「等帧超时 / 纯黑底图」重建过几次 WGC 会话（防无限重试，BeginShot 时清零）
static int       g_shotRetry = 0;
constexpr int    kShotMaxCaptureRetries = 3;
// 系统显示/会话/电源事件触发的预览捕获自愈请求（主循环防抖消费，不走 wantCaptureRestart 的提示文案）
static bool      g_captureAutoHealPending = false;
static ULONGLONG g_captureAutoHealTick = 0;
static ULONGLONG g_lastAutoHealDoneTick = 0;
// 「上次截图」缩略图的最长边上限。D3D11 纹理单边上限 16384，而长截屏结果
// 很容易超过它（一张 800×30000 的长图），必须先降采样再建 SRV。
// 取 4096：界面预览最大也就几百像素，4096 足够清晰且 VRAM 占用可控
constexpr UINT   kShotThumbMaxDim = 4096;

// 异步保存：Finalize 阻塞数秒，扔到工作线程，主循环轮询完成
static std::thread     g_saveThread;
static bool            g_saveLaunched = false;  // 本轮 saving 是否已起线程
static std::atomic<bool> g_saveDone { false };
static std::wstring    g_lastRecPath;           // 本次录制文件（保存完成提示/历史/录后动作用）
// 截图异步保存：GIF 量化大图在弱 CPU 上可达十几秒，同步写盘会让界面整段卡死
// （AGENTS.md 里「截完屏没反应」的头号嫌疑）。工作线程只做 SaveImage；
// 剪贴板与提示回到主线程做——剪贴板必须在有消息队列的 UI 线程上操作
struct ShotSaveJob
{
    std::thread       th;
    std::atomic<bool> done { false };
    bool              running  = false;   // 仅主线程读写
    bool              ok       = false;   // 工作线程写，主线程 join 后读
    // 工作线程独占的像素副本：DoShot 的 img 随后会被 move 进 g_st.lastShot，
    // 直接引用它会让工作线程读到已被搬空的缓冲，故这里持有自己的副本
    ImageBGRA         img;
    std::wstring      path;
    int               fmt      = 0;
    bool              wantCopy = false;   // 保存成功后是否顺手进剪贴板（shotAutoCopy）
    // 上一张还没写完时用户又点了保存：只保留最新一张的意图，等前一张收尾后自动接手。
    // 不能像早前那样把「线程忙」当成失败退回同步保存 —— 那会让界面卡死十几秒
    ImageBGRA         pendingImg;
    std::wstring      pendingPath;
    int               pendingFmt  = 0;
    bool              pendingCopy = false;
    bool              hasPending  = false;
};
static ShotSaveJob g_shotSave;

// 麦克风试音（空闲时）：打开设备 5 秒采电平，不写文件
static bool      g_micTestActive = false;
static ULONGLONG g_micTestUntil = 0;
// 区域录制裁剪区（源像素坐标，RunSnipping 返回的帧坐标即源坐标）
static RECT g_recCrop{};
static bool g_recCropValid = false;
static RecPhase g_recPhase = RecPhase::None;
static long long g_recRegionMark = 0;    // 隐藏时的帧计数，用于判断新帧是否到达
static ULONGLONG g_recRegionHideTick = 0; // 隐藏主窗口的时刻
static bool g_recRegionRestoreWin = false; // 框选结束后是否需要恢复主窗口

// ---- 分段录制 ----
// 到点（或画面尺寸变化）时结束当前分片、按同一模板开下一片。
// 每片都是独立可播的 MP4：崩溃/断电最多损失当前这一片，长录制也不会因为
// 一个损坏的索引丢掉整段。分片文件名在模板后追加 _2、_3…（第一片不带后缀）
static int         g_segIndex     = 0;      // 当前分片序号（1 起）
static ULONGLONG   g_segStartTick = 0;      // 当前分片开始时刻
// 本分片内的累计暂停时长：分片到点判据要扣掉它。不能用全局 pausedMsTotal——
// 那是跨分片累计的，切片后会把上一片的暂停时长一起多扣，分片反而变长
static long long   g_segPausedMs  = 0;
static std::wstring g_segPattern;           // 本轮录制的文件名模板（不含分片后缀）
static std::vector<std::wstring> g_segPaths; // 本轮已写出的分片（按顺序）
// 正在切分片：写入回调在此期间丢弃样本。不用 g_st.recording 表达，
// 否则界面与悬浮条会在每次切分时闪一下「未在录制」
static std::atomic<bool> g_rotating { false };
// 麦克风静音（悬浮条按钮 / 热键切换）：采集线程据此把该路替换成静音，
// 而不是直接丢块——丢块会在音轨上留下空洞，播放器会一路追不上
// 麦克风静音状态放在 AppState 里（录屏页按钮与悬浮条都要读写它）
// 本次录制的两路音频可用性（切分片重建编码器时要沿用同一路由）
static bool g_recSysOk = false;
static bool g_recMicOk = false;
// 双音轨下某一路采集启动失败时，那条音轨会一帧数据都没有。
// MF 对「建了流却零样本」的音轨并不保证 Finalize 正常，故由另一路写入时
// 顺带给它补等长静音块（值为该轨索引，-1 = 不需要补）
static std::atomic<int> g_dualFillTrack { -1 };

// ---------------------------------------------------------------------------
// 捕获 / 音频回调（WGC 工作线程 / 音频采集线程）
// ---------------------------------------------------------------------------
static void OnCaptureFrame(ID3D11Texture2D* tex, long long ts100ns)
{
    g_st.frameCount++;
    if (g_st.recording && !g_st.paused && !g_rotating.load())
    {
        const long long t = ts100ns - g_st.baseTime;
        // 与音频同理：切分片时在途的帧算出负数，直接丢，不要钳到 0
        if (t > 0)
            g_rec.WriteVideoFrame(tex, t);
    }
}

// 音频路由：只有一路可用时该路直接写入编码器；两路都可用则先经混音器合成。
// 由 UI 线程在开始/停止录制时切换，采集线程只读，故用原子量传递
enum class AudioRoute
{
    Off,        // 无音频
    SysDirect,  // 仅系统声音，直通
    MicDirect,  // 仅麦克风，直通
    Mix,        // 两路混音（写一条音轨）
    Dual        // 两路各写一条音轨（MP4 双音轨，后期可单独调音量）
};

static std::atomic<int> g_route { (int)AudioRoute::Off };

static void WriteAudioToRecorder(const BYTE* data, UINT32 bytes, long long ts100ns,
                                 int track = 0)
{
    if (!g_st.recording || g_st.paused || g_rotating.load())
        return;
    const long long t = ts100ns - g_st.baseTime;
    // t <= 0 一律丢弃（而不是钳到 0）：分片切换会把时间基准前移，
    // 切换瞬间在途的块算出来是负数，钳到 0 会在新文件开头堆一坨重复样本
    if (t <= 0)
        return;
    g_rec.WriteAudio(data, bytes, t, track);
    // 空音轨补静音：只在该轨确实没数据时发生（见 g_dualFillTrack 的注释）
    const int fill = g_dualFillTrack.load();
    if (fill >= 0 && fill != track)
    {
        static thread_local std::vector<BYTE> silent;
        if (silent.size() < bytes)
            silent.resize(bytes, 0);
        else
            memset(silent.data(), 0, bytes);
        g_rec.WriteAudio(silent.data(), bytes, t, fill);
    }
}

// 混音器的输出签名没有 track 参数（混音结果固定写第一条音轨）
static void WriteMixedAudioToRecorder(const BYTE* data, UINT32 bytes, long long ts100ns)
{
    WriteAudioToRecorder(data, bytes, ts100ns, 0);
}

// 把一路数据替换成全零（麦克风静音用）：保留块长度与时间戳，
// 音轨时间轴因此保持连续，只是内容变成静音。
// channel >= 0 走混音器（混音路由）；channel < 0 直写编码器，此时必须显式给出
// 目标音轨 track——双音轨下麦克风是 track 1，写错成 0 会把静音混进系统声音那条轨
static void PushMuted(int channel, int track, const BYTE* data, UINT32 bytes,
                      long long ts100ns)
{
    static thread_local std::vector<BYTE> zeros;
    if (zeros.size() < bytes)
        zeros.resize(bytes, 0);
    else
        memset(zeros.data(), 0, bytes);
    if (channel < 0)
        WriteAudioToRecorder(zeros.data(), bytes, ts100ns, track);
    else
        g_mixer.Push(channel, zeros.data(), bytes, ts100ns);
}

// 单路直通/双音轨时的音量增益：混音路由由 AudioMixer 内部应用，其余路由
// 没有任何地方乘过增益——音量滑块因此完全没作用（录出来恒为原音量）。
// 这里把 PCM 就地乘一遍；data 是采集线程自己的缓冲，可以原地改写
static void ApplyRouteGain(int channel, BYTE* data, UINT32 bytes)
{
    const int vol = (channel == 0) ? g_cfg.sysVolume : g_cfg.micVolume;
    const float gain = (float)vol / 100.0f;
    if (gain != 1.0f)
        ApplyPcmGain(data, bytes, gain);
}

static void OnSysAudioData(const BYTE* data, UINT32 bytes, long long ts100ns)
{
    // 系统声音只作为回声抑制的侧链参考（能量快照），不参与加工
    if (g_cfg.micEchoSuppress)
        g_micFx.PushSystemRef(data, bytes);
    const AudioRoute route = (AudioRoute)g_route.load();
    switch (route)
    {
    case AudioRoute::Mix:       g_mixer.Push(0, data, bytes, ts100ns); break;
    case AudioRoute::SysDirect:
    case AudioRoute::Dual:
        // 混音路由不给增益：AudioMixer::Configure 已经按同一份配置乘过了
        ApplyRouteGain(0, const_cast<BYTE*>(data), bytes);
        WriteAudioToRecorder(data, bytes, ts100ns, 0);
        break;
    default: break;
    }
}

static void OnMicAudioData(const BYTE* data, UINT32 bytes, long long ts100ns)
{
    const bool muted = g_st.micMuted.load();
    if (muted)
    {
        // 静音：把这一块替换成等长全零再走原路由。不能直接丢块——
        // 丢块会在音轨上留空洞，播放器会一路追不上（见 PushMuted 的注释）
        switch ((AudioRoute)g_route.load())
        {
        case AudioRoute::Mix:      PushMuted(1, 0, data, bytes, ts100ns); break;
        case AudioRoute::MicDirect: PushMuted(-1, 0, data, bytes, ts100ns); break;
        case AudioRoute::Dual:      PushMuted(-1, 1, data, bytes, ts100ns); break;
        default: break;
        }
        return;
    }

    // 增益与增强链都是就地处理（不改变字节数与时间戳）。顺序：先乘用户音量，
    // 再走增强链——AGC 会把结果收敛到目标电平，放在 AGC 之后才会生效
    const AudioRoute route = (AudioRoute)g_route.load();
    const bool fxOn = g_cfg.micAgc || g_cfg.micDenoise || g_cfg.micEchoSuppress;
    if (route != AudioRoute::Mix)
        ApplyRouteGain(1, const_cast<BYTE*>(data), bytes);

    // 增强链：缓冲区是采集线程自己的，可原地改写；混音/直写都在其后进行，
    // 故静音判断必须排在处理之前，否则静音块会被 AGC 重新放大成噪声
    if (fxOn)
        g_micFx.ProcessMic(const_cast<BYTE*>(data), bytes);

    // 音画偏移：正数 = 音频延后（USB 麦克风常见固定延迟）。只改写入时间戳，
    // 不动采集时间轴——两条轨各自单调递增，偏移是常量不会造成倒退
    const long long ts = ts100ns + (long long)g_cfg.audioOffsetMs * 10000LL;

    switch (route)
    {
    case AudioRoute::Mix:      g_mixer.Push(1, data, bytes, ts); break;
    case AudioRoute::MicDirect: WriteAudioToRecorder(data, bytes, ts, 0); break;
    case AudioRoute::Dual:      WriteAudioToRecorder(data, bytes, ts, 1); break;
    default: break;
    }
}

// 停止全部音频采集：先停采集线程，再复位路由，避免线程还在推数据时改路由
static void StopAudio()
{
    g_sysAudio.Stop();
    g_micAudio.Stop();
    g_route = (int)AudioRoute::Off;
    g_mixer.Reset();
    g_micFx.Reset();   // 增强链状态跟着一次录制一起复位
}

// ---------------------------------------------------------------------------
// 路径生成（同名文件自动追加序号，避免覆盖已有录制）
// ---------------------------------------------------------------------------
static std::wstring UniquePath(const std::wstring& dir, const std::wstring& pattern,
                               const wchar_t* ext, int& seq)
{
    for (int i = 0; i < 1000; ++i)
    {
        std::wstring path = BuildFilePath(dir, pattern, ext, seq);
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
            return path;
        ++seq;
    }
    return BuildFilePath(dir, pattern, ext, seq);
}

// ---------------------------------------------------------------------------
// 预览（节流到 20fps：录制写帧仍为捕获满帧，不受影响）
// ---------------------------------------------------------------------------
static void UpdatePreview()
{
    ULONGLONG now = GetTickCount64();
    if (now - g_lastPreviewTick < kPreviewIntervalMs)
        return;
    g_lastPreviewTick = now;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    UINT w = 0, h = 0;
    g_cap.GetLatestFrame(tex, w, h);

    if (tex && (tex.Get() != g_st.previewTex || w != g_st.previewW || h != g_st.previewH))
    {
        g_st.previewSRV.Reset();
        if (FAILED(g_gfx.Device()->CreateShaderResourceView(tex.Get(), nullptr,
                       g_st.previewSRV.ReleaseAndGetAddressOf())))
            return;
        g_st.previewTex = tex.Get();
        g_st.previewW = w;
        g_st.previewH = h;
    }

    // 电平表刷新（~20fps，供录屏页电平条与麦克风试音用）
    g_st.sysLevel.store(g_sysAudio.Level());
    g_st.micLevel.store(g_micAudio.Level());
}

// ---------------------------------------------------------------------------
// 截屏
// ---------------------------------------------------------------------------
static void DoShot(bool longShot = false, bool translate = false);   // 定义在下方；主循环 WaitFrame 等帧完成后调用
// 预览捕获启动（定义在 DoShot 之后）：长截屏要独占显示器，跑完靠它恢复预览
static bool StartPreviewCapture(std::wstring& err);
// 预览/截图捕获异常时的原地自愈重启（重解析当前显示器 HMONITOR 并新建 WGC 会话；录制中拒绝执行）
static bool RestartPreviewCaptureForRecovery(const wchar_t* reason);

// 输入桌面是否为普通用户桌面（锁屏/UAC 安全桌面下为 Winlogon 等，此时 WGC 不出帧属正常）
static bool IsDefaultInputDesktop()
{
    HDESK hDesk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!hDesk)
        return false;
    wchar_t name[64] = {};
    DWORD needed = 0;
    const bool ok = GetUserObjectInformationW(hDesk, UOI_NAME, name, sizeof(name), &needed) != FALSE
                    && _wcsicmp(name, L"Default") == 0;
    CloseDesktop(hDesk);
    return ok;
}

// 截图失败反馈：主窗口可见走界面内弹窗，托盘隐藏态用置顶系统框，保证用户一定看得见原因
static void ReportShotFailure(const std::wstring& msg)
{
    LOG_ERR(L"截图失败: %s", msg.c_str());
    g_st.SetToast(msg);
    if (IsWindowVisible(g_hwnd))
        g_st.errPopup = WideToUtf8Str(msg);
    else
        MessageBoxW(nullptr, msg.c_str(), L"Capture - 截图失败",
                    MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
}

// 框选结束后恢复主窗口：只有截图前确实可见（非最小化到托盘）才需要恢复
static void RestoreWindowAfterShot()
{
    if (!g_shotRestoreWin)
        return;
    g_shotRestoreWin = false;
    ShowWindow(g_hwnd, SW_SHOW);
    SetForegroundWindow(g_hwnd);
}

// 发起一次截图：主窗口可见时先隐藏，统一进 WaitFrame 等两帧新画面再进框选。
// 托盘隐藏态同样等新鲜帧：长驻预览会话在锁屏/远控切换显示器拓扑后可能只剩残影或纯黑帧，
// 直接读 latestTex_ 会把陈旧帧/黑帧当成冻结帧铺给用户。
static void BeginShot()
{
    // 输出去向完全由快捷操作栏决定，不再有「两种输出都关」的死局，故无需拦截
    if (g_shotPhase != ShotPhase::None)
        return;   // 上一次框选还没结束（理论上不会，框选是模态的）

    // 识别/翻译结果窗也是置顶窗口：进框选前必须收起来，否则会出现在冻结帧里
    CloseOcrResultWindow();
    CloseTranslateResultWindow();

    // 托盘/最小化状态下窗口本就不可见，画面里没有本程序窗口，可直接截
    g_shotRestoreWin = IsWindowVisible(g_hwnd) && !IsIconic(g_hwnd);
    if (g_shotRestoreWin)
        ShowWindow(g_hwnd, SW_HIDE);

    g_shotRetry = 0;
    const bool windowMinimized = (g_cfg.captureSource == CapWindow && IsIconic(g_st.capWindow));
    if (!g_st.IsBusy() && g_recPhase == RecPhase::None &&
        (!g_cap.IsRunning() || g_cap.IsItemClosed() ||
         (!windowMinimized && g_cap.LastFrameAgeMs() > 1500)))
    {
        if (RestartPreviewCaptureForRecovery(L"截图前发现会话未运行/被关闭/断流"))
            ++g_shotRetry;
    }

    g_shotFrameMark = g_st.frameCount.load();
    g_shotHideTick = GetTickCount64();
    g_shotPhase = ShotPhase::WaitFrame;
}

// 截图输出目录：截屏页单独设置过就用它，否则跟随录屏的输出目录
static std::wstring ShotOutputDir()
{
    return g_cfg.shotDir.empty() ? g_cfg.saveDir : g_cfg.shotDir;
}

// 按设置里的模板生成一个「不覆盖已有文件」的完整路径
static std::wstring NextShotPath(const std::wstring& dir, int fmt)
{
    // 模板里手打的扩展名要先去掉，否则与所选格式冲突（如 JPEG + "截图.png"）
    return UniquePath(dir, StripImageExtension(g_cfg.shotPattern),
                      ShotFormatExt(fmt), g_shotSeq);
}

// 另存为：弹系统「保存文件」对话框，用户选定路径后才写盘。
// 返回 false = 用户取消。format 既是输入（初始筛选器/默认扩展名）也是输出
// （最终按文件扩展名确定的编码格式），这样用户能在对话框里直接换格式。
//
// 用经典的 GetSaveFileNameW 而不是 IFileSaveDialog：后者实测在本进程（主线程
// CoInitializeEx 为 COINIT_MULTITHREADED，MTA）上 Show() 后永久不返回，
// 事件查看器记录 AppHangB1（0x80000001）。COM 版文件对话框在 MTA 下需要
// 独立 STA 线程才能可靠工作，而本程序线程模型都是 MTA，改造面太大；
// GetSaveFileNameW 不碰 COM，任何 apartment 都安全。
static bool PromptShotSavePath(std::wstring& path, int& format)
{
    if (format < 0 || format >= ShotFormatCount)
        format = ShotFormatPng;

    // 筛选器由格式表派生（扩展名/文案同源），新增格式时这里不用改。
    // 结尾必须是"双 NUL"结束，故用 vector 持有并在最后补一个 0
    std::wstring filter;
    std::wstring labels[ShotFormatCount];
    for (int i = 0; i < ShotFormatCount; ++i)
    {
        labels[i] = Utf8ToWide(ShotFormatLabel(i));
        filter += labels[i];
        filter.push_back(L'\0');
        filter += std::wstring(L"*") + ShotFormatExt(i);
        filter.push_back(L'\0');
    }
    filter.push_back(L'\0');

    // 默认文件名与「保存」按钮同一套模板（序号固定 1，只做预览）。
    // 不能借 BuildFilePath 拼：它会把空目录补成 "."，得到 ".\截图.png" 这种
    // 带路径的"文件名"，对话框里会显示成一整条相对路径
    const wchar_t* ext = ShotFormatExt(format);
    std::wstring defName = ExpandPattern(StripImageExtension(g_cfg.shotPattern), 1);
    if (defName.empty())
        defName = ExpandPattern(L"截图_{date}_{time}", 1);
    defName += ext;

    // 初始目录取截图输出目录：用户上次存到哪里，这次就从哪里开始
    const std::wstring dir = ShotOutputDir();
    std::wstring initial = dir.empty() ? defName : (dir + L"\\" + defName);
    std::vector<wchar_t> nameBuf(initial.begin(), initial.end());
    nameBuf.resize(std::max<size_t>(nameBuf.size() + 1, MAX_PATH * 2), 0);

    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = g_hwnd;
    ofn.lpstrFilter = filter.c_str();
    ofn.nFilterIndex = (DWORD)format + 1;   // 接口索引从 1 开始
    ofn.lpstrFile   = nameBuf.data();
    ofn.nMaxFile    = (DWORD)nameBuf.size();
    ofn.lpstrDefExt = ext + 1;              // 不带点
    ofn.lpstrTitle  = L"另存截图";
    ofn.Flags = OFN_EXPLORER | OFN_PATHMUSTEXIST | OFN_OVERWRITEPROMPT |
                OFN_NOCHANGEDIR;

    if (!GetSaveFileNameW(&ofn))
        return false;   // 用户取消，或对话框打开失败，两种都按"不保存"处理

    path.assign(nameBuf.data());
    if (path.empty())
        return false;

    // 编码格式按最终扩展名定：用户在对话框里把文件名改成 .jpg 就该存 JPEG，
    // 不能沿用筛选器的 PNG（否则扩展名与实际编码不一致）。认不出的扩展名
    // 退回筛选器选择的格式，并补上该格式的标准扩展名
    std::wstring chosen;
    for (int i = 0; i < ShotFormatCount; ++i)
    {
        const size_t n = wcslen(ShotFormatExt(i));
        if (path.size() > n &&
            _wcsicmp(path.c_str() + path.size() - n, ShotFormatExt(i)) == 0)
        {
            chosen = ShotFormatExt(i);
            format = i;
            break;
        }
    }
    if (chosen.empty())
    {
        path += ShotFormatExt(format);
        LOG_INFO(L"另存为: 扩展名无法识别, 已按所选格式补为 %s", path.c_str());
    }
    return true;
}

// ---------------------------------------------------------------------------
// 动态 GIF 导出（纯 WIC + MF）：后台线程跑编码，主循环非阻塞收尾
// 与截图异步保存同理：工作线程绝不碰 toast / errPopup（非原子字符串），只写原子进度与结果
// ---------------------------------------------------------------------------
namespace
{

struct GifExportJob
{
    std::thread       th;
    std::atomic<bool> done { false };
    bool              running = false;   // 仅主线程读写
    bool              ok = false;        // 工作线程写，主线程在 done 置位并 join 后读
    bool              cancelled = false;
    std::wstring      src;
    std::wstring      dst;
    std::wstring      err;
};
GifExportJob g_gifJob;

// 选择要导出的 MP4。与截图另存为同理：用 GetOpenFileNameW 而非 COM 的 IFileOpenDialog，
// 后者在 MTA 主线程 Show() 可能永久挂死（见 PromptShotSavePath 注释的 AppHang 记录）
bool PromptGifOpenPath(std::wstring& outMp4)
{
    std::wstring filter = L"MP4 视频 (*.mp4)";
    filter.push_back(L'\0');
    filter += L"*.mp4";
    filter.push_back(L'\0');
    filter += L"所有文件 (*.*)";
    filter.push_back(L'\0');
    filter += L"*.*";
    filter.push_back(L'\0');
    filter.push_back(L'\0');

    std::vector<wchar_t> nameBuf(MAX_PATH * 2, L'\0');
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = g_hwnd;
    ofn.lpstrFilter = filter.c_str();
    ofn.nFilterIndex = 1;
    ofn.lpstrFile   = nameBuf.data();
    ofn.nMaxFile    = (DWORD)nameBuf.size();
    ofn.lpstrDefExt = L"mp4";
    ofn.lpstrTitle  = L"选择要导出为 GIF 的 MP4";
    ofn.lpstrInitialDir = g_cfg.saveDir.empty() ? nullptr : g_cfg.saveDir.c_str();
    ofn.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn))
        return false;
    outMp4.assign(nameBuf.data());
    return !outMp4.empty();
}

// 为指定 MP4 选择 GIF 保存位置，默认预填同目录同名 .gif。用户取消返回 false
bool PromptGifSavePath(const std::wstring& srcMp4, std::wstring& outGif)
{
    std::wstring base = srcMp4;
    const size_t slash = base.find_last_of(L"\\/");
    const size_t dirEnd = (slash == std::wstring::npos) ? 0 : slash + 1;
    if (slash != std::wstring::npos)
        base = base.substr(slash + 1);
    const size_t dot = base.find_last_of(L'.');
    if (dot != std::wstring::npos)
        base.erase(dot);
    if (base.empty())
        base = L"动图";
    base += L".gif";

    std::wstring initial = (dirEnd > 0 ? srcMp4.substr(0, dirEnd) : (g_cfg.saveDir + L"\\")) + base;
    std::vector<wchar_t> nameBuf(initial.begin(), initial.end());
    nameBuf.resize(std::max<size_t>(nameBuf.size() + 1, MAX_PATH * 2), 0);

    const wchar_t* filter = L"GIF 动图 (*.gif)\0*.gif\0所有文件 (*.*)\0*.*\0";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = g_hwnd;
    ofn.lpstrFilter = filter;
    ofn.nFilterIndex = 1;
    ofn.lpstrFile   = nameBuf.data();
    ofn.nMaxFile    = (DWORD)nameBuf.size();
    ofn.lpstrDefExt = L"gif";
    ofn.lpstrTitle  = L"保存 GIF 动图";
    ofn.Flags = OFN_EXPLORER | OFN_PATHMUSTEXIST | OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR;
    if (!GetSaveFileNameW(&ofn))
        return false;

    outGif.assign(nameBuf.data());
    if (outGif.empty())
        return false;
    if (outGif.size() < 4 || _wcsicmp(outGif.c_str() + outGif.size() - 4, L".gif") != 0)
        outGif += L".gif";
    return true;
}

// 主循环内调用：弹另存为确认目标路径后启动后台导出线程
void TryStartGifExport(const std::wstring& srcPath)
{
    if (srcPath.empty())
        return;
    if (g_gifJob.running || g_st.gifExporting.load())
    {
        g_st.SetToast(L"已有 GIF 正在导出，请等待完成或先取消");
        return;
    }

    std::wstring dst;
    if (!PromptGifSavePath(srcPath, dst))
    {
        LOG_INFO(L"GIF 导出: 用户取消选择保存位置");
        g_st.SetToast(L"已取消选择 GIF 保存位置");
        return;
    }

    GifExportOptions opt;
    opt.widthPx = g_cfg.gifWidth;
    opt.frameDelayCs = GifFpsPresetDelayCs(g_cfg.gifFpsPreset);
    opt.maxSeconds = g_cfg.gifMaxSeconds;

    g_gifJob.src = srcPath;
    g_gifJob.dst = dst;
    g_gifJob.err.clear();
    g_gifJob.ok = false;
    g_gifJob.cancelled = false;
    g_gifJob.done.store(false);
    g_st.gifExportPercent.store(0);
    g_st.gifExportCancel.store(false);
    g_st.gifExporting.store(true);
    g_st.SetToast(L"正在后台导出 GIF…");

    try
    {
        g_gifJob.th = std::thread([src = g_gifJob.src, dst = g_gifJob.dst, opt]() {
            bool cancelled = false;
            std::wstring err;
            const bool ok = ExportMp4ToGif(src, dst, opt,
                                           &g_st.gifExportPercent, &g_st.gifExportCancel,
                                           cancelled, err);
            // 先写普通结果字段，再置 done（seq_cst 保证 happens-before），主线程 join 后读取
            g_gifJob.ok = ok;
            g_gifJob.cancelled = cancelled;
            g_gifJob.err = err;
            g_gifJob.done.store(true);
        });
        g_gifJob.running = true;
        LOG_INFO(L"GIF 导出线程已启动: %s -> %s", srcPath.c_str(), dst.c_str());
    }
    catch (...)
    {
        g_st.gifExporting.store(false);
        g_gifJob.th = std::thread();
        g_st.SetToast(L"启动 GIF 导出失败");
        g_st.errPopup = "无法创建 GIF 导出线程（系统资源不足）";
        LOG_ERR(L"GIF 导出线程创建失败");
    }
}

// 主循环每帧调用：结算已完成的导出任务，并消费 UI 的导出请求（非阻塞）
void PollGifExport()
{
    if (g_gifJob.running && g_gifJob.done.load())
    {
        if (g_gifJob.th.joinable())
            g_gifJob.th.join();
        g_gifJob.running = false;
        g_st.gifExporting.store(false);

        if (g_gifJob.cancelled)
        {
            g_st.SetToast(L"已取消 GIF 导出（未写入文件）");
        }
        else if (!g_gifJob.ok)
        {
            g_st.errPopup = std::string("导出 GIF 失败：") + WideToUtf8Str(g_gifJob.err);
            LOG_ERR(L"GIF 导出失败: %s", g_gifJob.err.c_str());
        }
        else
        {
            g_st.gifLastPath = g_gifJob.dst;
            std::wstring name = g_gifJob.dst;
            const size_t pos = name.find_last_of(L"\\/");
            if (pos != std::wstring::npos)
                name = name.substr(pos + 1);
            if (g_cfg.openFolderAfterRec)
            {
                if (RevealInExplorer(g_gifJob.dst))
                    g_st.SetToast(L"GIF 已导出：" + name);
                else
                    g_st.SetToast(L"GIF 已导出，但打开文件位置失败");
            }
            else
            {
                g_st.SetToast(L"GIF 已导出：" + name);
            }
            LOG_INFO(L"GIF 导出成功: %s", g_gifJob.dst.c_str());
        }
    }

    // 消费动作请求（从「最近录制」点「转 GIF」或点「选择 MP4 导出 GIF…」）
    std::wstring pendingSrc;
    if (!g_st.wantExportGifSrc.empty())
    {
        pendingSrc = g_st.wantExportGifSrc;
        g_st.wantExportGifSrc.clear();
    }
    else if (g_st.wantExportGifPick)
    {
        g_st.wantExportGifPick = false;
        if (g_gifJob.running || g_st.gifExporting.load())
        {
            g_st.SetToast(L"已有 GIF 正在导出，请稍候");
        }
        else
        {
            std::wstring mp4;
            if (PromptGifOpenPath(mp4))
                pendingSrc = mp4;
        }
    }
    if (!pendingSrc.empty())
        TryStartGifExport(pendingSrc);
}

}   // namespace

// ---------------------------------------------------------------------------
// 截图异步保存
// 只把「编码写盘」放进工作线程（这是唯一会卡住 UI 的部分）；剪贴板、Toast、
// 缩略图、历史都留在主线程的 PollShotSave 里做——剪贴板要求在带消息队列的
// UI 线程操作，工作线程上 OpenClipboard 会被别的进程抢失败。
// ---------------------------------------------------------------------------

// 收尾一次已完成的截图保存（提示 / 自动复制 / 历史）。仅主线程调用。
// 抽出成函数是为了让 BeginShotSave 在「上一次还没收尾」时也能先把它结算掉，
// 而不是把「线程忙」当成失败退回同步保存（那会让界面卡死十几秒）
// 收尾一次已完成的截图保存（提示 / 自动复制 / 历史）。仅主线程调用。
// wait=true：等待工作线程写完（BeginShotSave 受理新任务前用；此时上一张通常早已写完）
// wait=false：只在 done 已置位时收尾，绝不阻塞——主循环每帧调用，一旦这里 join
//           一个还在量化大图的 GIF，整段 UI 会冻住十几秒，正是异步化要避免的
static void FinishShotSave(bool wait)
{
    if (!g_shotSave.running)
        return;
    if (!wait && !g_shotSave.done.load())
        return;

    if (g_shotSave.th.joinable())
        g_shotSave.th.join();
    g_shotSave.running = false;

    const bool ok = g_shotSave.ok;
    const std::wstring path = g_shotSave.path;
    const int  fmt      = g_shotSave.fmt;
    const bool wantCopy = g_shotSave.wantCopy;
    g_shotSave.path.clear();

    // 复制用工作线程那份像素副本（就是刚写盘的那张）：保存期间用户可能已经截了
    // 下一张，g_st.lastShot 已经被换掉，用它复制会得到「文件是旧的、剪贴板是新的」
    ImageBGRA savedImg = std::move(g_shotSave.img);

    const std::wstring fmtName = Utf8ToWide(ShotFormatShortName(fmt));
    if (!ok)
    {
        // errPopup 是 UTF-8 的 std::string（与 ImGui 文本一致），不要走 Utf8ToWide
        g_st.errPopup = std::string("保存 ") + ShotFormatShortName(fmt) +
                        " 失败，请检查目录权限";
        // DoShot 在受理时就写下了 shotPath（异步期间界面要能显示目标文件），
        // 失败时必须撤回，否则「最近截图」里会留一条并不存在的路径
        g_st.shotPath.clear();
        LOG_ERR(L"截图保存失败: %s", path.c_str());
        return;
    }

    // 剪贴板内容必须与刚写盘的那张图一致：保存期间用户可能已经截了下一张，
    // 此时 g_st.lastShot 已经被换掉，用它复制会得到「文件是旧的、剪贴板是新的」
    bool copied = false;
    if (wantCopy)
        copied = CopyToClipboard(savedImg);

    g_st.shotPath = path;
    PushRecent(g_st.recentShots, path);
    g_st.shotCopied = copied;

    if (copied)
        g_st.SetToast(L"已保存 " + fmtName + L" 并复制到剪贴板");
    else
        g_st.SetToast(L"已保存 " + fmtName + L": " + EllipsizePath(path, 40));

    LOG_INFO(L"截图保存完成: %s (格式=%hs, 剪贴板=%d)",
             path.c_str(), ShotFormatShortName(fmt), copied ? 1 : 0);
}

// 主循环每帧调用：保存线程完成时收尾（非阻塞），并接手排队的下一张
static bool LaunchShotSaveThread();   // 定义在下方

static void PollShotSave()
{
    const bool hadPending = g_shotSave.hasPending;
    FinishShotSave(false);
    if (!hadPending || g_shotSave.running || !g_shotSave.hasPending)
        return;
    // 上一张已收尾且有排队任务：现在起线程（非阻塞）
    g_shotSave.hasPending = false;
    g_shotSave.img      = std::move(g_shotSave.pendingImg);
    g_shotSave.path     = std::move(g_shotSave.pendingPath);
    g_shotSave.fmt      = g_shotSave.pendingFmt;
    g_shotSave.wantCopy = g_shotSave.pendingCopy;
    g_shotSave.pendingImg = ImageBGRA{};
    g_shotSave.pendingPath.clear();
    if (!LaunchShotSaveThread())
    {
        g_st.errPopup = std::string("保存 ") + ShotFormatShortName(g_shotSave.fmt) +
                        " 失败（保存线程无法创建）";
        g_st.shotPath.clear();
    }
    else
    {
        // 受理阶段已写过 pendingPath；真正写盘期间界面应显示这一张的目标路径
        g_st.shotPath = g_shotSave.path;
    }
}

// 真正起工作线程（调用方已确保 g_shotSave 空闲且字段就绪）
static bool LaunchShotSaveThread()
{
    g_shotSave.ok = false;
    g_shotSave.done.store(false);
    try
    {
        g_shotSave.th = std::thread([]() {
            g_shotSave.ok = SaveImage(g_shotSave.path, g_shotSave.img, g_shotSave.fmt);
            g_shotSave.done.store(true);
        });
    }
    catch (...)
    {
        // std::thread 构造失败（资源耗尽）会抛 std::system_error，不接住就整个进程 terminate
        LOG_ERR(L"截图保存线程创建失败, 退回同步保存");
        g_shotSave.th = std::thread();
        g_shotSave.running = false;
        return false;
    }
    g_shotSave.running = true;
    return true;
}

static bool BeginShotSave(const ImageBGRA& img, const std::wstring& path, int fmt,
                          bool copyAfterSave)
{
    // 上一张若已写完，先把它的提示/历史结算掉（同一份 g_shotSave 只能有一个线程）。
    // 这里可以等待：用户是又截了一张图才开始保存，等待发生在他主动操作之后；
    // 若上一张仍在写盘，则不等，直接排队，避免这次操作卡住界面
    if (g_shotSave.running && g_shotSave.done.load())
        FinishShotSave(true);
    if (g_shotSave.running)
    {
        // 上一张还在写：排队（新图覆盖待处理槽，只保留最新一张的意图）
        g_shotSave.pendingImg  = img;
        g_shotSave.pendingPath = path;
        g_shotSave.pendingFmt  = fmt;
        g_shotSave.pendingCopy = copyAfterSave;
        g_shotSave.hasPending  = true;
        LOG_INFO(L"截图保存: 上一张仍在写盘，已排队 %s", path.c_str());
        return true;
    }

    g_shotSave.img      = img;      // 拷贝一份给工作线程独占（见 ShotSaveJob 注释）
    g_shotSave.path     = path;
    g_shotSave.fmt      = fmt;
    g_shotSave.wantCopy = copyAfterSave;
    return LaunchShotSaveThread();
}

// 真正执行：抓帧 -> 框选（含快捷操作栏与标注/长截屏）-> 按所选动作输出
// longShot = true 时框选一确认就直接进长截屏（热键/按钮入口），否则等用户点操作栏
static void DoShot(bool longShot, bool translate)
{
    g_shotPhase = ShotPhase::None;

    ImageBGRA img;
    if (!GrabLatestFrame(g_cap, img))
    {
        RestoreWindowAfterShot();
        ReportShotFailure(L"尚未捕获到画面，无法截图");
        return;
    }

    // 僵尸 WGC 会话（如远控软件切换虚拟屏/物理屏重枚举后）仍持续回调，但画面全是纯黑。
    // 非录制态下自动重建会话并重新等两帧新画面，不把整块黑遮罩甩给用户；
    // 重试后仍全黑则明确报错（远控隐私屏等外部拦截无法靠重启会话绕过）。
    // 只对非窗口来源做全黑判定：窗口来源本身截一个纯黑窗口在理论上合法。
    if (g_cfg.captureSource != CapWindow && IsBlackImage(img) && !g_st.IsBusy())
    {
        if (g_shotRetry < kShotMaxCaptureRetries &&
            RestartPreviewCaptureForRecovery(L"截图底图纯黑"))
        {
            ++g_shotRetry;
            LOG_WARN(L"截图底图为纯黑: 已重建 WGC 会话，重新等新帧 (%d/%d)",
                     g_shotRetry, kShotMaxCaptureRetries);
            g_shotFrameMark = g_st.frameCount.load();
            g_shotHideTick = GetTickCount64();
            g_shotLongShot = longShot;   // 主循环下一轮 DoShot 从这里取回长截屏/翻译意图
            g_shotTranslate = translate;
            g_shotPhase = ShotPhase::WaitFrame;
            return;
        }
        RestoreWindowAfterShot();
        ReportShotFailure(L"画面捕获持续为纯黑（已自动重建捕获会话重试）。\n"
                          L"若开启了远控软件（如网易UU远程 GameViewer）的「隐私屏/黑屏保护」，"
                          L"请先关闭该功能或退出远控软件后重试。");
        return;
    }

    // 标注编辑器在框选模态内部启动（标注完成会重新显示操作栏，让用户再选去向），
    // 故这里只负责把上次的样式传进去、结束后回写
    AnnotateStyle style{ g_cfg.shotAnnotTool, g_cfg.shotAnnotColor, g_cfg.shotAnnotWidth };
    SnipSelection sel;
    RECT srcRect{};
    const bool hasSrcRect = g_cap.SourceRect(srcRect);
    const bool ok = RunSnipping(GetModuleHandleW(nullptr), img, sel, true, true, &style,
                                hasSrcRect ? &srcRect : nullptr,
                                g_gfx.Device(), g_cfg.longShotFill, longShot,
                                // 长截屏要独占显示器：先停预览，跑完立刻恢复。
                                // 停掉后主界面预览会黑着，但此时主窗口是隐藏的，
                                // 用户看不到；恢复失败也不阻断截图结果
                                [] { g_cap.Stop(); },
                                [] {
                                    std::wstring err;
                                    if (!StartPreviewCapture(err))
                                        LOG_WARN(L"长截屏后恢复预览捕获失败: %ls", err.c_str());
                                }, translate);
    if (!ok)
    {
        // 取消是用户主动选择，给一次可见反馈，否则会以为程序没反应
        RestoreWindowAfterShot();
        g_st.SetToast(L"已取消截图");
        return;
    }

    const bool styleChanged = style.tool  != g_cfg.shotAnnotTool
                           || style.color != g_cfg.shotAnnotColor
                           || style.width != g_cfg.shotAnnotWidth;
    g_cfg.shotAnnotTool  = style.tool;
    g_cfg.shotAnnotColor = style.color;
    g_cfg.shotAnnotWidth = style.width;
    if (styleChanged)
        SaveSettings(g_cfg);

    if (sel.annotated)
    {
        // 标注图已在框选里按选区裁剪好，尺寸与 px 一致，直接用
        img = std::move(sel.edited);
    }
    else
    {
        ImageBGRA cropped;
        if (!CropImage(img, sel.px, cropped))
        {
            RestoreWindowAfterShot();
            g_st.errPopup = "截图区域无效，请重新框选";
            LOG_ERR(L"截图失败: 裁剪区域无效");
            return;
        }
        img = std::move(cropped);
    }

    RestoreWindowAfterShot();

    const SnipAction action = sel.action;
    int fmt = g_cfg.shotFormat;
    if (fmt < 0 || fmt >= ShotFormatCount)
        fmt = ShotFormatPng;

    bool saved = false, copied = false, saveFailed = false;
    bool savePending = false;   // 已交给工作线程写盘，结果由 PollShotSave 收尾
    std::wstring path;

    // ---- 保存类动作：写盘，再按「保存后自动复制」开关决定是否顺手进剪贴板 ----
    if (action == SnipAction::Save || action == SnipAction::SaveAs)
    {
        if (action == SnipAction::Save)
        {
            path = NextShotPath(ShotOutputDir(), fmt);
        }
        else if (!PromptShotSavePath(path, fmt))
        {
            // 另存为取消：什么都没发生，不能把「上次截图」也改掉
            g_st.SetToast(L"已取消另存为");
            LOG_INFO(L"截图: 另存为被取消");
            return;
        }

        // 写盘扔工作线程：GIF 量化大图在弱 CPU 上可达十几秒，同步做会让界面
        // 整段无响应（「截完屏没反应」）。结果、Toast 与自动复制由 PollShotSave 收尾
        savePending = BeginShotSave(img, path, fmt, g_cfg.shotAutoCopy);
        if (savePending)
        {
            saved = true;              // 视为已受理，真正的成败稍后判定
            g_st.shotPath = path;
        }
        else if (SaveImage(path, img, fmt))   // 线程创建失败：退回同步保存
        {
            saved = true;
            g_st.shotPath = path;
            PushRecent(g_st.recentShots, path);
        }
        else
        {
            saveFailed = true;
        }
    }

    // 复制：点「复制」「分享」时必须复制（功能本身以剪贴板为载体）；
    // 保存类动作不在这里复制——异步保存完成后由 PollShotSave 按开关处理
    const bool wantCopyNow = action == SnipAction::Copy ||
                             action == SnipAction::ShareWeChat ||
                             action == SnipAction::ShareQQ;
    if (wantCopyNow)
        copied = CopyToClipboard(img);

    // errPopup 是 UTF-8 的 std::string（与 ImGui 文本一致），不要走 Utf8ToWide
    const std::string saveError = std::string("保存 ") + ShotFormatShortName(fmt) +
                                  " 失败，请检查目录权限";
    const std::wstring fmtName = Utf8ToWide(ShotFormatShortName(fmt));

    // 保留像素供"再次复制"、缩略图显示与文字识别
    g_st.lastShot = std::move(img);
    g_st.shotW = g_st.lastShot.w;
    g_st.shotH = g_st.lastShot.h;
    g_st.shotCopied = copied;
    g_st.shotTick = GetTickCount64();
    // 长截屏结果可达数万像素高，而 D3D11 纹理单边上限 16384，直接建 SRV 会
    // 失败（界面上「上次截图」一片空白）。缩略图降到 4096 以内再建，
    // g_st.lastShot 仍保留原图供「再次复制」/文字识别用
    {
        ImageBGRA thumb;
        const ImageBGRA& src = MakeThumbnail(g_st.lastShot, kShotThumbMaxDim, thumb)
                                   ? thumb : g_st.lastShot;
        g_st.shotSRV = g_gfx.CreateMemorySRV(src.pixels.data(), src.w, src.h);
    }
    if (!saved)
        g_st.shotPath.clear();

    if (action == SnipAction::Copy || action == SnipAction::None)
    {
        // None 只是防御性分支（截图流程恒开操作栏，不会走到）：按最常用的复制处理
        if (copied)
            g_st.SetToast(L"已复制到剪贴板");
        else
            g_st.errPopup = "复制到剪贴板失败";
    }
    else if (action == SnipAction::Save || action == SnipAction::SaveAs)
    {
        if (savePending)
        {
            // 保存线程在跑：先给可见反馈，最终结果由 PollShotSave 用 Toast/弹窗补上
            g_st.SetToast(L"正在保存 " + fmtName + L"…");
        }
        else if (saveFailed)
        {
            g_st.errPopup = saveError;
        }
        else if (copied)
        {
            g_st.SetToast(L"已保存 " + fmtName + L" 并复制到剪贴板");
        }
        else
        {
            g_st.SetToast(L"已保存 " + fmtName + L": " + EllipsizePath(g_st.shotPath, 40));
        }
    }
    else if (action == SnipAction::Pin)
    {
        // 贴图：把选区做成一个置顶小窗浮在桌面上（不落盘、不动剪贴板）
        if (CreatePinWindow(GetModuleHandleW(nullptr), g_st.lastShot))
            g_st.SetToast(L"已贴图到桌面（滚轮缩放，双击关闭）");
        else
            g_st.errPopup = "创建贴图窗口失败，请查看日志";
    }
    else if (action == SnipAction::Ocr)
    {
        // 文字识别只识别、不落盘（图片去向由用户单独点复制/保存决定）
        if (OcrBusy())
        {
            g_st.SetToast(L"上一次文字识别还在进行，请稍候");
        }
        else
        {
            // 先出结果窗并显示进度，识别完成后由主循环回填；按设置页选择的 OCR 识别语言识别
            ShowOcrResultWindow(g_hwnd, L"正在识别文字…", true, false);
            if (!StartOcr(g_st.lastShot, g_cfg.ocrLangTag))
            {
                SetOcrResultWindowText(L"启动文字识别失败，请查看日志", false, false);
                LOG_ERR(L"文字识别: 启动失败");
            }
        }
    }
    else if (action == SnipAction::Translate)
    {
        // 截图翻译：OCR + 云端翻译在工作线程串行执行，结果窗展示进度与译文
        std::wstring cfgErr;
        if (!ValidateTranslateConfig(g_cfg, cfgErr))
        {
            ShowTranslateResultError(g_hwnd, cfgErr);
        }
        else if (TranslateBusy())
        {
            ShowTranslateResultError(g_hwnd, L"上一次翻译还在进行中，请稍候再试。");
        }
        else
        {
            ShowTranslateResultWindow(g_hwnd, L"正在识别文字…");
            if (!StartTranslate(g_st.lastShot, g_cfg))
            {
                SetTranslateResultOutcome(false, L"", L"启动翻译任务失败，请查看日志");
                LOG_ERR(L"翻译: 启动任务失败");
            }
        }
    }
    else if (action == SnipAction::ShareWeChat || action == SnipAction::ShareQQ)
    {
        const bool weChat = (action == SnipAction::ShareWeChat);
        const wchar_t* appName = weChat ? L"微信" : L"QQ";
        if (!copied)
        {
            g_st.errPopup = "复制到剪贴板失败，无法分享";
        }
        else if (ActivateShareApp(weChat ? ShareApp::WeChat : ShareApp::QQ))
        {
            wchar_t msg[200];
            swprintf_s(msg, L"图片已复制，请在%s中按 Ctrl+V 发送", appName);
            g_st.SetToast(msg);
        }
        else
        {
            wchar_t msg[240];
            swprintf_s(msg, L"图片已复制，但未能唤起%s，请手动打开后粘贴", appName);
            g_st.SetToast(msg);
        }
    }

    LOG_INFO(L"截图完成: %ux%u, 格式=%hs, 存盘=%d, 剪贴板=%d, 动作=%d",
             g_st.lastShot.w, g_st.lastShot.h, ShotFormatShortName(fmt),
             saved ? 1 : 0, copied ? 1 : 0, (int)action);
}

// ---------------------------------------------------------------------------
// 预览捕获（按设置里的画面来源启动，区域录制用主显示器会话）
// ---------------------------------------------------------------------------
static bool StartPreviewCapture(std::wstring& err)
{
    if (g_cfg.captureSource == CapWindow)
    {
        if (IsWindow(g_st.capWindow))
            return g_cap.StartForWindow(g_st.capWindow, g_gfx.Device(),
                                        g_cfg.includeCursor, OnCaptureFrame, err);
        LOG_WARN(L"所选窗口已不可用，预览回退到主显示器");
        g_st.capWindow = nullptr;
        g_st.capWindowTitle.clear();
        // 来源一并复位：否则界面仍显示「窗口 / 尚未选择」，而预览已是主显示器，
        // 下次开始录制还会直接报错，用户对不上状态
        g_cfg.captureSource = CapMonitor;
        SaveSettings(g_cfg);
    }
    HMONITOR hmon = FindMonitor(g_cfg.captureMonitorDevice);
    return g_cap.StartForMonitor(hmon, g_gfx.Device(),
                                g_cfg.includeCursor, OnCaptureFrame, err);
}

static bool RestartPreviewCaptureForRecovery(const wchar_t* reason)
{
    // 录制/保存中严禁重启 g_cap：它是编码器的视频帧来源，掐断会让录制断帧或中止。
    // 区域框选进行中也不抢它的捕获会话。
    if (g_st.IsBusy() || g_recPhase != RecPhase::None || g_rotating.load())
        return false;
    LOG_INFO(L"预览捕获自愈重启 (%s)", reason ? reason : L"");
    std::wstring err;
    if (!StartPreviewCapture(err))
    {
        LOG_ERR(L"预览捕获自愈重启失败: %s", err.c_str());
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// 区域录制：与截图同构的两阶段
// 先隐藏主窗口（WaitRegionFrame，等新帧把本窗口摘干净），再在冻结帧上框选。
// 等帧放在主循环里轮询而非 Sleep 阻塞：与截图链路一致，且不会让窗口进入「未响应」
// ---------------------------------------------------------------------------

// 框选结束后恢复主窗口：只有框选前窗口确实可见才需要恢复
static void RestoreWindowAfterRegion()
{
    if (!g_recRegionRestoreWin)
        return;
    g_recRegionRestoreWin = false;
    ShowWindow(g_hwnd, SW_SHOW);
    SetForegroundWindow(g_hwnd);
}

// 弹出遮罩框选并把结果写入 g_recCrop。返回 false = 用户取消或无帧
static bool PickRecordRegion()
{
    ImageBGRA img;
    if (!GrabLatestFrame(g_cap, img))
    {
        LOG_ERR(L"区域录制: 无可用帧");
        RestoreWindowAfterRegion();
        g_st.SetToast(L"尚未捕获到画面，无法选择录制区域");
        return false;
    }
    SnipSelection sel;
    RECT srcRect{};
    const bool hasSrcRect = g_cap.SourceRect(srcRect);
    const bool ok = RunSnipping(GetModuleHandleW(nullptr), img, sel, false, false, nullptr,
                                hasSrcRect ? &srcRect : nullptr);
    RestoreWindowAfterRegion();
    if (!ok)
    {
        g_st.SetToast(L"已取消选择录制区域");
        return false;
    }
    // 单击 = 整屏，此时等价于整屏录制，不启用裁剪
    g_recCropValid = !sel.fullScreen;
    if (g_recCropValid)
        g_recCrop = sel.px;
    return true;
}

// 请求开始录制：区域来源且主窗口可见时先进入等帧阶段，否则直接开录
static void RequestStartRecording()
{
    g_recCropValid = false;
    // 区域框选同样会隐藏主窗口并抓冻结帧：先收起识别结果窗，避免它被拍进去
    if (g_cfg.captureSource == CapRegion)
    {
        CloseOcrResultWindow();
        CloseTranslateResultWindow();
    }
    if (g_cfg.captureSource == CapRegion &&
        IsWindowVisible(g_hwnd) && !IsIconic(g_hwnd))
    {
        g_recRegionMark = g_st.frameCount.load();
        g_recRegionHideTick = GetTickCount64();
        g_recRegionRestoreWin = true;
        ShowWindow(g_hwnd, SW_HIDE);
        g_recPhase = RecPhase::WaitRegionFrame;
        return;
    }
    // 窗口本就不可见（托盘/最小化）：画面里没有本程序窗口，直接框选
    if (g_cfg.captureSource == CapRegion)
    {
        if (!PickRecordRegion())
            return;
    }
    StartRecording();
}

// 等帧阶段推进：帧到齐（或超时）后弹遮罩，成功则继续开录
static void AdvanceRegionPhase()
{
    const ULONGLONG waited = GetTickCount64() - g_recRegionHideTick;
    if (g_st.frameCount.load() < g_recRegionMark + 2 && waited < 400)
        return;
    g_recPhase = RecPhase::None;
    if (!PickRecordRegion())
        return;
    StartRecording();
}

// ---------------------------------------------------------------------------
// 分段录制：把「打开一个分片」与「到点/尺寸变化时切下一片」抽出来，
// 让首片与后续分片走完全同一条初始化路径（否则两边的参数很容易悄悄跑偏）
// ---------------------------------------------------------------------------

// 按当前设置与画面源尺寸算出实际编码尺寸（分辨率档位 / 区域裁剪）
// 尺寸变化导致的切分片：旧的分区裁剪矩形是按旧画面算的，对新尺寸已无意义，
// 这一片改为录整帧（比把裁剪区夹成一个窄条更可预期）
static bool g_segNoCrop = false;

static void ComputeRecordSize(UINT srcW, UINT srcH, UINT& recW, UINT& recH)
{
    RecordOutputSize(srcW, srcH, g_cfg.recResolution, recW, recH);
    if (recW == 0 || recH == 0)
    {
        recW = srcW & ~1u;
        recH = srcH & ~1u;
    }
    if (g_recCropValid && !g_segNoCrop)
    {
        // 区域录制按裁剪区原分辨率录，忽略分辨率档位（与 Recorder::Init 同源）
        recW = ((UINT)(g_recCrop.right - g_recCrop.left)) & ~1u;
        recH = ((UINT)(g_recCrop.bottom - g_recCrop.top)) & ~1u;
        if (recW < 2) recW = 2;
        if (recH < 2) recH = 2;
    }
}

// 打开（或重新打开）编码器写一个分片。双音轨只在两路都真的可用时才请求，
// Recorder 内部若建不起来会自动回退单音轨，调用方用 HasDualAudio() 取实际值。
// 注意：本函数会被分段切换的工作线程调用，故绝不能碰 g_st 的 UI 字段
// （toast/errPopup 都是非原子的 std::string/std::wstring，与 UI 线程并发写是 UB）。
// fellBack 出参交给主线程在 PollSegmentRotation 里转成提示
static bool OpenRecorderSegment(const std::wstring& path, UINT srcW, UINT srcH,
                                UINT recW, UINT recH, int bitrate, bool withAudio,
                                std::wstring& err, bool* fellBack = nullptr)
{
    if (fellBack)
        *fellBack = false;
    const bool wantDual = g_cfg.dualAudio && g_recSysOk && g_recMicOk;
    // 编码格式：所选格式在本机没有可用编码器时回退 H.264 并记一条日志，
    // 不能直接失败——用户换机器后不该因为旧配置里的 HEVC 而完全录不了
    int codec = g_cfg.videoCodec;
    if (codec < 0 || codec >= RecCodecCount)
        codec = RecCodecH264;
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        std::wstring initErr;
        const bool ok = g_rec.Init(g_gfx.Device(), path.c_str(), srcW, srcH, recW, recH,
                                   (UINT)g_cfg.fps, (UINT)bitrate, withAudio,
                                   g_cfg.hwEncode, g_cfg.audioBitrate, initErr,
                                   (g_recCropValid && !g_segNoCrop) ? &g_recCrop : nullptr,
                                   g_cfg.gopSec, wantDual, codec, g_cfg.fragmentedMp4);
        if (ok)
        {
            err.clear();
            return true;
        }
        if (codec == RecCodecH264)
        {
            err = initErr;
            return false;
        }
        // 非 H.264 失败：回退一次 H.264（只回退一次，避免来回重试）
        LOG_WARN(L"编码格式 %d 初始化失败(%s), 回退 H.264", codec, initErr.c_str());
        if (fellBack)
            *fellBack = true;   // 提示交给主线程（本函数可能跑在工作线程上）
        codec = RecCodecH264;
    }
    err = L"编码器初始化失败";
    return false;
}

// 第 index 片（1 起）的文件名模板：第一片用原模板，之后追加 _2、_3…
// 追加在模板末尾而不是替换 {n}：{n} 是「同名去重序号」，语义不同，
// 混用会让用户看到 录制_x_001_2.mp4 这种两层序号
static std::wstring SegmentPattern(int index)
{
    if (index <= 1)
        return g_segPattern;
    wchar_t suffix[24];
    swprintf_s(suffix, L"_%d", index);
    return g_segPattern + suffix;
}

// 切换分片的工作线程：Finalize 旧片 + 初始化新片都可能阻塞数秒（编码器 flush），
// 放在 UI 线程会整段卡死，故与停止录制同样丢到后台线程，主循环轮询收尾
static std::thread     g_rotThread;
static std::atomic<bool> g_rotateDone { false };
static bool            g_rotateOk = false;          // 工作线程写，join 后读
static bool            g_rotateFellBack = false;    // 同上：编码格式回退过 H.264
static std::wstring    g_rotatePath;                // 新分片路径
static std::wstring    g_rotateErr;
static UINT            g_rotateSrcW = 0, g_rotateSrcH = 0;

// 启动一次切分片。srcW/srcH 为当前画面源尺寸（尺寸变化后传新值）
static void BeginSegmentRotation(UINT srcW, UINT srcH)
{
    if (g_rotating.load() || !g_st.recording)
        return;
    // 先算好下一片的路径与尺寸：工作线程里不要碰 g_recSeq/g_cfg 这些主线程状态
    const std::wstring pattern = SegmentPattern(g_segIndex + 1);
    const std::wstring path = UniquePath(g_cfg.saveDir, pattern, L".mp4", g_recSeq);
    UINT recW = 0, recH = 0;
    ComputeRecordSize(srcW, srcH, recW, recH);
    const int bitrate = ResolveRecordBitrateMbps(g_cfg, recW, recH);
    const bool withAudio = g_recSysOk || g_recMicOk;

    g_rotateSrcW  = srcW;
    g_rotateSrcH  = srcH;
    g_rotatePath  = path;
    g_rotateErr.clear();
    g_rotateOk    = false;
    g_rotateFellBack = false;
    g_rotateDone.store(false);
    g_rotating = true;   // 写入回调从这里开始丢样本，避免两片之间串数据

    try
    {
        g_rotThread = std::thread([path, srcW, srcH, recW, recH, bitrate, withAudio]() {
            g_rec.Stop();   // Finalize 旧片（可能阻塞数秒）
            std::wstring err;
            bool fellBack = false;
            g_rotateOk = OpenRecorderSegment(path, srcW, srcH, recW, recH,
                                             bitrate, withAudio, err, &fellBack);
            g_rotateFellBack = fellBack;
            if (!g_rotateOk)
                g_rotateErr = err;
            g_rotateDone.store(true);
        });
    }
    catch (...)
    {
        // 线程创建失败（资源耗尽）：退回同步切换，最多多冻几秒，不能整个进程 terminate
        LOG_ERR(L"分段: 切换线程创建失败, 退回同步切换");
        g_rec.Stop();
        std::wstring err;
        bool fellBack = false;
        g_rotateOk = OpenRecorderSegment(path, srcW, srcH, recW, recH,
                                         bitrate, withAudio, err, &fellBack);
        g_rotateFellBack = fellBack;
        if (!g_rotateOk)
            g_rotateErr = err;
        g_rotateDone.store(true);
    }
    LOG_INFO(L"分段: 开始切第 %d 片 -> %s (源 %ux%u)",
             g_segIndex + 1, path.c_str(), srcW, srcH);
}

// 主循环轮询：切分片完成后的收尾（换基准时间、记账、提示）
static void PollSegmentRotation()
{
    if (!g_rotating.load() || !g_rotateDone.load())
        return;
    if (g_rotThread.joinable())
        g_rotThread.join();
    g_rotateDone.store(false);

    if (!g_rotateOk)
    {
        // 新片建不起来：不能再往旧片写（已 Finalize），只能走标准停止流程
        g_rotating = false;
        g_st.wantStopRecord = true;
        g_st.errPopup = "切换录制分片失败，本次录制已停止：" + WideToUtf8Str(g_rotateErr);
        LOG_ERR(L"分段: 第 %d 片初始化失败: %s", g_segIndex + 1, g_rotateErr.c_str());
        return;
    }

    ++g_segIndex;
    g_lastRecPath = g_rotatePath;
    g_segPaths.push_back(g_rotatePath);
    g_segStartTick = GetTickCount64();
    g_segPausedMs = 0;   // 新分片的暂停累计从零开始（见 g_segPausedMs 注释）
    // 新分片时间轴从零开始：baseTime 取「此刻」，在途样本算出负数会被丢弃
    g_st.baseTime = MFGetSystemTime();
    // 切分片期间用户可能正处于暂停态：此时 pauseStartTs 早于新 baseTime，
    // 恢复时 baseTime += (now - pauseStartTs) 会多前移一段，导致新分片开头
    // 若干秒的样本全部算成负数被丢弃（界面仍显示在正常录制）
    if (g_st.paused)
        g_st.pauseStartTs = g_st.baseTime;
    // 新分片可能没建出双音轨（编码器/驱动状态变了会回退单音轨）。此时必须把路由
    // 切回混音，否则麦克风那条 track 1 会被 Recorder 静默丢弃——表现为「麦克风没了」
    if ((AudioRoute)g_route.load() == AudioRoute::Dual && !g_rec.HasDualAudio())
    {
        g_mixer.Reset();
        g_route = (int)AudioRoute::Mix;
        LOG_WARN(L"分段: 新分片未能建立双音轨，已回退为混音单音轨");
    }
    // 空音轨补静音的目标同样要按新分片重算：沿用旧值会给已不存在的音轨补数据
    // （多音轨收紧后还可能把静音串到真正在写的那条轨上）
    g_dualFillTrack = -1;
    if (g_rec.HasDualAudio() && g_recSysOk != g_recMicOk)
        g_dualFillTrack = g_recSysOk ? 1 : 0;
    g_rotating = false;
    LOG_INFO(L"分段: 已切到第 %d 片 %s（共 %d 片）",
             g_segIndex, g_rotatePath.c_str(), (int)g_segPaths.size());
    // 编码格式回退的提示只能在这里发：OpenRecorderSegment 跑在工作线程上，
    // 直接写 g_st.toast 会与 UI 线程渲染并发访问 std::wstring（UB）
    if (g_rotateFellBack)
        g_st.SetToast(L"所选编码格式不可用，本段录制已回退 H.264");
    else
        g_st.SetToast(L"已开始第 " + std::to_wstring(g_segIndex) + L" 段录制");
}

// 悬浮控制条当前应显示的内容（录制计时扣掉暂停段，与界面同源）
static OverlayState CurrentOverlayState()
{
    OverlayState s;
    s.paused       = g_st.paused;
    s.saving       = g_st.saving;
    // 空闲预览时不许算计时：recordStartTick 只在开始录制时赋值、从不复位，
    // 空闲态下 now - 0 等于系统开机时长，条上会显示「3:00:00」这类假进度
    s.elapsedSec   = g_st.recording ? RecElapsedSec(g_st) : 0;
    s.micAvailable = g_recMicOk;
    s.micMuted     = g_st.micMuted.load();
    return s;
}

// 悬浮条按钮回调：只改状态，真正的动作仍交给主循环的动作请求（与界面按钮同一条路）
static void OnOverlayAction(OverlayAction act)
{
    switch (act)
    {
    case OverlayAction::Pause:  g_st.wantPause = true;  break;
    case OverlayAction::Resume: g_st.wantResume = true; break;
    case OverlayAction::Stop:   g_st.wantStopRecord = true; break;
    case OverlayAction::ToggleMicMute:
        if (!g_recMicOk)
            break;
        g_st.wantMicMuteToggle = true;   // 真正改状态在主循环，与录屏页按钮同一条路
        break;
    default:
        break;
    }
    if (g_cfg.showOverlayBar)
        OverlayBarShow(CurrentOverlayState());
}

// 实时标注层回调：样式持久化 + 退出处理。工具/颜色只在用户改动时写配置，
// 退出动作只隐藏窗口（不清笔画：下次开启从头开始，但样式沿用）
static void OnLiveAnnotAction(LiveAnnotAction act)
{
    switch (act)
    {
    case LiveAnnotAction::ToolChanged:
    {
        const LiveAnnotState s = LiveAnnotCurrent();
        if (s.tool != (LiveAnnotTool)g_cfg.liveAnnotTool || s.color != g_cfg.liveAnnotColor)
        {
            g_cfg.liveAnnotTool  = (int)s.tool;
            g_cfg.liveAnnotColor = s.color;
            SaveSettings(g_cfg);
        }
        break;
    }
    case LiveAnnotAction::Clear:
        break;   // 清理由 LiveAnnot 内部完成
    case LiveAnnotAction::Exit:
        LiveAnnotHide();
        g_st.SetToast(L"实时标注已关闭");
        LOG_INFO(L"实时标注: 用户退出");
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------------------
// 录制控制（主循环线程调用）
// ---------------------------------------------------------------------------
static void StartRecording()
{
    if (g_st.IsBusy())
        return;
    // 识别/翻译结果窗是置顶窗口，录屏会把它一起录进去；开始录制前统一收起
    CloseOcrResultWindow();
    CloseTranslateResultWindow();
    LOG_INFO(L"用户请求开始录制");

    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    UINT w = 0, h = 0;
    g_cap.GetLatestFrame(tex, w, h);
    if (!tex)
    {
        g_st.errPopup = "尚未捕获到任何画面，无法开始录制";
        LOG_ERR(L"开始录制失败: 尚未捕获到任何画面");
        return;
    }
    if (g_cfg.saveDir.empty() || g_cfg.recordPattern.empty())
    {
        g_st.errPopup = "请先在录屏页设置输出目录与文件名";
        return;
    }
    // 目录可能已被删除或手输错误。先建好再去初始化编码器，
    // 否则失败时只有一句"创建 SinkWriter 失败"，真正原因不明
    if (!EnsureDir(g_cfg.saveDir))
    {
        LOG_ERR(L"开始录制失败: 输出目录不可用 %s", g_cfg.saveDir.c_str());
        g_st.errPopup = "输出目录不可用且无法创建：" + WideToUtf8Str(g_cfg.saveDir);
        return;
    }

    // 指针设置在本次录制生效
    g_cap.SetCursorCapture(g_cfg.includeCursor);

    // 新一轮录制：清暂停/倒计时/试音状态（试音占着麦克风，先停掉再 Open）
    g_st.paused = false;
    g_st.pauseStartTs = 0;
    g_st.pauseStartTick = 0;
    g_st.pausedMsTotal = 0;
    g_st.countdownActive = false;
    if (g_micTestActive)
    {
        g_micTestActive = false;
        g_micAudio.Stop();
    }
    g_st.micLevel.store(0);

    // ---- 画面来源：窗口须有效；区域已在 RequestStartRecording/AdvanceRegionPhase 中框选 ----
    if (g_cfg.captureSource == CapWindow && !IsWindow(g_st.capWindow))
    {
        g_st.errPopup = "所选窗口已关闭，请在录屏页重新选择窗口";
        LOG_ERR(L"开始录制失败: 窗口句柄无效");
        return;
    }

    // ---- 音频：先探测两路可用性，再决定要不要给 MP4 建音轨 ----
    // 只在开启时打开设备，避免生成空的 AAC 轨；两路各自失败互不影响
    g_st.audioSysInfo.clear();
    g_st.audioMicInfo.clear();
    bool sysOk = false, micOk = false;
    {
        std::wstring err;
        if (g_cfg.withSystemAudio)
        {
            sysOk = g_sysAudio.Open(AudioRole::System, g_cfg.sysAudioDevice, err);
            if (!sysOk)
            {
                g_st.audioSysInfo = err;
                LOG_WARN(L"系统声音不可用, 该路不录制: %s", err.c_str());
            }
        }
        if (g_cfg.withMic)
        {
            err.clear();
            micOk = g_micAudio.Open(AudioRole::Mic, g_cfg.micDevice, err);
            if (!micOk)
            {
                g_st.audioMicInfo = err;
                LOG_WARN(L"麦克风不可用, 该路不录制: %s", err.c_str());
            }
        }
    }
    const bool withAudio = sysOk || micOk;
    // 记住两路可用性：切分片重建编码器时要沿用同一路由；双音轨也只在
    // 两路都真的打开时才成立（只有一路时它本来就该是那条轨）
    g_recSysOk = sysOk;
    g_recMicOk = micOk;

    // 分辨率档位 -> 实际编码尺寸（等比缩放、只缩不放）；码率取手动值或按分辨率自动
    // 区域录制按裁剪区原分辨率录（忽略档位，Recorder::Init 内同样处理）
    // 尺寸与码率推导与分段切换共用同一份实现（两处各写一套必然跑偏）
    UINT recW = 0, recH = 0;
    ComputeRecordSize(w, h, recW, recH);
    const int bitrate = ResolveRecordBitrateMbps(g_cfg, recW, recH);

    // 磁盘预检：4K/48Mbps 一小时约 21GB，写爆盘只会得到 0 字节残文件。
    // 未知录制时长，按“至少能录 2 分钟”估算；<100MB 直接拒绝，<500MB 放行但警告
    {
        ULONGLONG freeBytes = 0;
        if (GetFreeDiskBytes(g_cfg.saveDir, freeBytes))
        {
            const ULONGLONG perMin =
                ((ULONGLONG)(UINT)bitrate * 1000000ULL / 8 +
                 (ULONGLONG)(UINT)(g_cfg.audioBitrate > 0 ? g_cfg.audioBitrate : 192) * 1000ULL / 8) * 60ULL;
            const ULONGLONG kAbort = 100ULL * 1024 * 1024;
            const ULONGLONG kNeed2Min = perMin * 2;
            if (freeBytes < kAbort)
            {
                StopAudio();
                LOG_ERR(L"开始录制失败: 磁盘剩余空间不足(%llu MB)", freeBytes / 1024 / 1024);
                char msg[128];
                snprintf(msg, sizeof(msg), "输出盘剩余空间不足（仅剩 %llu MB），无法开始录制",
                         freeBytes / 1024 / 1024);
                g_st.errPopup = msg;
                return;
            }
            if (freeBytes < kNeed2Min || freeBytes < 500ULL * 1024 * 1024)
            {
                LOG_WARN(L"磁盘空间偏低: 剩余 %llu MB, 2 分钟预估需要 %llu MB",
                         freeBytes / 1024 / 1024, kNeed2Min / 1024 / 1024);
                char msg[160];
                snprintf(msg, sizeof(msg), "磁盘剩余空间不多（%llu MB），长时间录制可能中途耗尽",
                         freeBytes / 1024 / 1024);
                g_st.SetToast(Utf8ToWide(msg));
            }
        }
        else
        {
            LOG_WARN(L"磁盘剩余空间查询失败，跳过预检: %s", g_cfg.saveDir.c_str());
        }
    }

    // 分段录制：第一片用原始模板，之后每片在模板后追加 _2、_3…
    g_segIndex = 1;
    g_segPattern = g_cfg.recordPattern;
    g_segPaths.clear();
    g_st.micMuted = false;
    // 静音按钮可用性：这里先按「不可用」清掉上一轮的残留，真正的值在音频采集流
    // 启动之后（Start 也成功）才写入。此处绝不能写成无条件 false 覆盖探测结果，
    // 那会让录屏页的静音按钮永久置灰（悬浮条读的是 g_recMicOk，不受影响）
    g_st.audioMicOk = false;
    g_dualFillTrack = -1;
    g_segNoCrop = false;
    g_rotating = false;

    std::wstring path = UniquePath(g_cfg.saveDir, g_segPattern, L".mp4", g_recSeq);
    g_lastRecPath = path;
    std::wstring err;
    bool fellBack = false;
    if (!OpenRecorderSegment(path, w, h, recW, recH, bitrate, withAudio, err, &fellBack))
    {
        StopAudio();
        LOG_ERR(L"开始录制失败: %s", err.c_str());
        g_st.errPopup = WideToUtf8Str(err);
        return;
    }
    // 首片在主线程初始化，回退提示可以直接发（后续分片由 PollSegmentRotation 发）
    if (fellBack)
        g_st.SetToast(L"所选编码格式不可用，本次录制已回退 H.264");

    g_st.baseTime = MFGetSystemTime();
    g_st.recordStartTick = GetTickCount64();

    // 麦克风增强链：每次录制前复位滤波器/增益状态，并按设置开关
    g_micFx.Configure(48000, 2);
    g_micFx.SetEnabled(g_cfg.micAgc, g_cfg.micDenoise, g_cfg.micEchoSuppress);

    // 混音器：每次录制前复位时间轴；界面百分比换成线性增益系数
    g_mixer.Reset();
    g_mixer.SetChannels(sysOk, micOk);
    g_mixer.Configure((float)g_cfg.sysVolume / 100.0f, (float)g_cfg.micVolume / 100.0f);
    // 混音结果固定写第一条音轨（双音轨模式下两路各自直写，不走混音器）
    g_mixer.SetOutput(WriteMixedAudioToRecorder);

    // 采集线程一起跑就会回调，路由必须先于 Start 定下来（默认先关，启动后再定）
    g_route = (int)AudioRoute::Off;
    if (sysOk && !g_sysAudio.Start(OnSysAudioData))
    {
        sysOk = false;
        g_st.audioSysInfo = L"音频流启动失败";
    }
    if (micOk && !g_micAudio.Start(OnMicAudioData))
    {
        micOk = false;
        g_st.audioMicInfo = L"麦克风音频流启动失败";
    }
    // 采集流真正跑起来之后再定最终可用性（Open 成功但 Start 失败也要算不可用），
    // 录屏页静音按钮读的是它：必须在 Open/Start 全部完成之后写，且此后不再清零
    g_st.audioMicOk = micOk;
    // 双音轨只在「两路都开 + 用户选了双音轨 + 编码器真的建出了两条轨」时成立。
    // 最后一环必须问 HasDualAudio()：Recorder 建双音轨失败会内部回退单音轨，
    // 此时若仍按双音轨路由，麦克风那条 track 1 会被静默丢弃（录音整条消失）
    const bool dual = sysOk && micOk && g_rec.HasDualAudio();
    // 编码器建了两条轨、但其中一路采集没启动起来：那条轨会一帧数据都没有。
    // 让在写的那一路顺带补等长静音，避免出现「空音轨」这种 MF 不保证能正常收尾的形态
    g_dualFillTrack = -1;
    if (g_rec.HasDualAudio() && sysOk != micOk)
        g_dualFillTrack = sysOk ? 1 : 0;
    if (dual)
        g_route = (int)AudioRoute::Dual;
    else if (sysOk && micOk)
        g_route = (int)AudioRoute::Mix;
    else if (sysOk)
        g_route = (int)AudioRoute::SysDirect;
    else if (micOk)
        g_route = (int)AudioRoute::MicDirect;
    else
        g_route = (int)AudioRoute::Off;

    g_st.recording = true;
    g_segStartTick = g_st.recordStartTick;
    g_segPausedMs = 0;
    g_segPaths.push_back(path);
    const wchar_t* audioMode = !sysOk && !micOk ? L"无"
                         : dual                     ? L"系统声音+麦克风（双音轨）"
                         : (sysOk && micOk)          ? L"系统声音+麦克风（混音）"
                         : sysOk                     ? L"系统声音"
                                                    : L"麦克风";
    g_st.SetToast(L"开始录制: " + EllipsizePath(path, 36));
    LOG_INFO(L"录制开始: 文件=%s, 输出分辨率=%ux%u(源%ux%u), fps=%d, 码率=%dMbps, 音频=%ls, GOP=%ds, 分段=%dmin",
             path.c_str(), recW, recH, w, h, g_cfg.fps, bitrate, audioMode,
             g_cfg.gopSec, g_cfg.segmentMin);
    // 悬浮控制条：录制开始才创建/显示，停止后隐藏（它不属于主窗口，必须显式管理）
    if (g_cfg.showOverlayBar)
    {
        OverlayBarShow(CurrentOverlayState());
        // 日志是排查「录制时没看到悬浮条」的唯一线索：能区分「没显示」与
        // 「显示了但被全屏程序盖住/拖到屏幕外」两种情况
        LOG_INFO(L"悬浮控制条: 已请求显示（设置开关=开，位置=主显示器右上角）");
    }
    else
    {
        LOG_INFO(L"悬浮控制条: 未显示（录屏页「录制中显示悬浮控制条」为关闭状态）");
    }
}

static void StopRecordingPhase1()   // 快速路径：停止写入，UI 本帧显示"正在保存"
{
    if (!g_st.recording)
        return;
    LOG_INFO(L"用户请求停止录制, 停止写入进入保存阶段");
    g_st.recording = false;
    // 悬浮条在停止后立即隐藏：保存期间它留在屏幕上只会显示「正在保存」并挡住内容
    OverlayBarHide();
    // 实时标注层同理必须收起：它是全屏置顶分层窗口，空像素 alpha=1（否则鼠标会
    // 透传给下层），留着会拦截整屏鼠标、盖住主界面与错误弹窗；而此时热键只走
    // 「仅录制中可用」分支，用户没法用热键关掉，只能 Esc/右键
    LiveAnnotHide();
    // 正在切分片时不能直接 Stop：工作线程可能正持有编码器做 Finalize/Init
    // （Recorder 内部有锁，但主线程 join 会让 UI 卡住数秒）。先等它收尾再走停止
    if (g_rotating.load())
    {
        if (g_rotThread.joinable())
            g_rotThread.join();
        g_rotateDone.store(false);
        g_rotating = false;
        // join 出来的结果必须记账：切成功时新分片已经是一个完整的可播文件，
        // 不记进 g_segPaths 会让它从历史里消失、「打开文件位置」也指向上一片；
        // 切失败时 g_rotateErr 被吞，用户只看到「录制已保存」而不知道有一片没开成
        if (g_rotateOk)
        {
            ++g_segIndex;
            g_lastRecPath = g_rotatePath;
            g_segPaths.push_back(g_rotatePath);
            if (g_rotateFellBack)
                g_st.SetToast(L"所选编码格式不可用，本段录制已回退 H.264");
            LOG_INFO(L"分段: 停止时收尾第 %d 片 %s", g_segIndex, g_rotatePath.c_str());
        }
        else if (!g_rotateErr.empty())
        {
            LOG_ERR(L"分段: 第 %d 片初始化失败: %s", g_segIndex + 1, g_rotateErr.c_str());
            g_st.SetToast(L"切换录制分片失败，已保存此前的分片");
        }
        g_rotateOk = false;
        g_rotateErr.clear();
    }
    StopAudio();
    g_st.saving = true;
}

static void StopRecordingPhase2()    // 帧末执行：首帧起线程 Finalize，完成后收尾
{
    if (!g_saveLaunched)
    {
        g_saveLaunched = true;
        g_saveDone.store(false);
        // Finalize（编码器 flush）可能阻塞数秒，扔后台线程，主循环继续转圈
        try
        {
            g_saveThread = std::thread([]() {
                g_rec.Stop();
                g_saveDone.store(true);
            });
        }
        catch (...)
        {
            // std::thread 构造失败（资源耗尽）会抛 std::system_error，不接住就整个
            // 进程 terminate。退回同步收尾：这里最多多冻几秒，下一轮主循环照常结算
            LOG_ERR(L"保存线程创建失败, 退回同步保存");
            g_rec.Stop();
            g_saveDone.store(true);
        }
        return;
    }
    if (!g_saveDone.load())
        return;
    if (g_saveThread.joinable())
        g_saveThread.join();
    g_saveLaunched = false;
    g_st.saving = false;
    OverlayBarHide();
    // 分段录制：历史里按时间顺序记下全部片段（最近的在最前）。
    // PushRecent 是头插，故必须正序遍历——倒序遍历再头插会把最早那片顶到最前，
    // 录屏页只显示前 4 条，末尾（最新）的分片反而看不到
    if (g_segPaths.size() > 1)
    {
        for (const std::wstring& p : g_segPaths)
            PushRecent(g_st.recentRecs, p);
        const std::wstring msg = L"录制已保存，共 " +
                                 std::to_wstring((int)g_segPaths.size()) + L" 个分段文件";
        g_st.SetToast(msg);
        LOG_INFO(L"录制保存完成: 共 %d 个分段, 最后一片 %s",
                 (int)g_segPaths.size(), g_lastRecPath.c_str());
        g_segPaths.clear();
        return;
    }
    g_segPaths.clear();
    PushRecent(g_st.recentRecs, g_lastRecPath);
    if (g_cfg.openFolderAfterRec && !g_lastRecPath.empty())
    {
        if (!RevealInExplorer(g_lastRecPath))
            g_st.errPopup = "无法定位录制文件，可能已被移动或删除";
        else
            g_st.SetToast(L"录制已保存并打开文件位置");
    }
    else
    {
        g_st.SetToast(L"录制已保存");
    }
    LOG_INFO(L"录制保存完成: %s", g_lastRecPath.c_str());
}

static void PauseRecording()
{
    if (!g_st.recording || g_st.paused)
        return;
    g_st.pauseStartTs = MFGetSystemTime();
    g_st.pauseStartTick = GetTickCount64();
    g_st.paused = true;
    g_st.SetToast(L"录制已暂停");
    LOG_INFO(L"录制暂停");
    if (g_cfg.showOverlayBar)
        OverlayBarShow(CurrentOverlayState());
}

static void ResumeRecording()
{
    if (!g_st.recording || !g_st.paused)
        return;
    // 时间轴前移暂停时长：暂停段被剪掉，音视频继续无缝
    const long long pausedDur = MFGetSystemTime() - g_st.pauseStartTs;
    if (pausedDur > 0)
        g_st.baseTime += pausedDur;
    g_st.pausedMsTotal += (long long)(GetTickCount64() - g_st.pauseStartTick);
    // 分片内的暂停累计（切分片时清零）：分片到点判据扣的是它，不是全局累计。
    // 暂停若跨过了切分片（尺寸变化切片时用户正好按着暂停），只把落在本片内的那段计入
    {
        const ULONGLONG nowTick = GetTickCount64();
        long long segPause = (long long)(nowTick - g_st.pauseStartTick);
        if (g_segStartTick != 0 && g_st.pauseStartTick < g_segStartTick)
            segPause -= (long long)(g_segStartTick - g_st.pauseStartTick);
        if (segPause > 0)
            g_segPausedMs += segPause;
    }
    g_st.pauseStartTick = 0;
    g_st.paused = false;
    g_st.SetToast(L"录制已继续");
    LOG_INFO(L"录制继续: 暂停时长 %lld/100ns", pausedDur);
    if (g_cfg.showOverlayBar)
        OverlayBarShow(CurrentOverlayState());
}

// 空闲时麦克风试音：只采电平不写文件，5 秒自动停
static void OnMicTestData(const BYTE*, UINT32, long long) {}
static void StartMicTest()
{
    if (g_st.IsBusy() || g_micTestActive)
        return;
    std::wstring err;
    if (!g_micAudio.Open(AudioRole::Mic, g_cfg.micDevice, err))
    {
        g_st.errPopup = "麦克风不可用：" + WideToUtf8Str(err);
        return;
    }
    if (!g_micAudio.Start(OnMicTestData))
    {
        // Open 已把设备句柄挂到 AudioCapture 上，只有 Stop 会释放；此处不收手的话
        // g_micTestActive 仍是 false，超时回收与 StartRecording 的「先停掉试音」都不会来
        g_micAudio.Stop();
        g_st.errPopup = "麦克风试音启动失败";
        return;
    }
    g_micTestActive = true;
    g_micTestUntil = GetTickCount64() + 5000;
    g_st.SetToast(L"正在试音（5 秒），对着麦克风说话…");
}
static void StopMicTest(bool quiet)
{
    if (!g_micTestActive)
        return;
    g_micTestActive = false;
    g_micAudio.Stop();
    g_st.micLevel.store(0);
    if (!quiet)
        g_st.SetToast(L"试音结束");
}

// ---------------------------------------------------------------------------
// 窗口显示 / 托盘
// ---------------------------------------------------------------------------
static void ShowMainWindow()
{
    ShowWindow(g_hwnd, SW_SHOWNORMAL);
    SetForegroundWindow(g_hwnd);
    // 从托盘恢复时让任务栏按钮闪一下，帮助用户定位窗口
    FLASHWINFO fi = { sizeof(fi), g_hwnd, FLASHW_TRAY | FLASHW_TIMERNOFG, 0, 0 };
    FlashWindowEx(&fi);
}

// 命令行里是否存在独立的一个 token（开机自启动带 --minimized 时只驻留托盘）。
// 按独立 token 匹配，避免 exe 路径里的片段误命中
static bool HasStartupToken(const wchar_t* token)
{
    const std::wstring cmd = GetCommandLineW();
    const size_t n = wcslen(token);
    size_t pos = 0;
    while ((pos = cmd.find(token, pos)) != std::wstring::npos)
    {
        const bool leftOk = (pos == 0) || cmd[pos - 1] == L' ' || cmd[pos - 1] == L'\t' ||
                            cmd[pos - 1] == L'"';
        const wchar_t rc = (pos + n < cmd.size()) ? cmd[pos + n] : L'\0';
        const bool rightOk = rc == L'\0' || rc == L' ' || rc == L'\t' || rc == L'"';
        if (leftOk && rightOk)
            return true;
        pos += n;
    }
    return false;
}

static void UpdateTray()
{
    if (!g_tray.Valid())
        return;
    g_tray.SetPaused(g_st.paused);
    wchar_t buf[128] = {};
    if (g_st.State() == RunState::Recording)
    {
        const long long sec = RecElapsedSec(g_st);
        if (g_st.paused)
            swprintf(buf, 128, L"Capture - 已暂停 %lld:%02lld:%02lld",
                     sec / 3600, (sec / 60) % 60, sec % 60);
        else
            swprintf(buf, 128, L"Capture - 录制中 %lld:%02lld:%02lld",
                     sec / 3600, (sec / 60) % 60, sec % 60);
    }
    else if (g_st.State() == RunState::Saving)
    {
        wcscpy_s(buf, L"Capture - 正在保存文件…");
    }
    else
    {
        std::string last = g_st.shotPath.empty() ? std::string()
                                                 : WideToUtf8Str(EllipsizePath(g_st.shotPath, 24));
        if (!last.empty())
            swprintf(buf, 128, L"Capture - 就绪（上次截图 %ls）", Utf8ToWide(last.c_str()).c_str());
        else
            wcscpy_s(buf, L"Capture - 就绪");
    }
    g_tray.Update(buf, g_st.State() == RunState::Recording);
}

static void ApplyHotkeys()
{
    g_hotkey.Apply(g_hwnd, g_cfg);
    g_ui.SetHotkeyText(g_cfg.hotkeyCapture, g_cfg.hotkeyRecord, g_cfg.hotkeyShow,
                       g_cfg.hotkeyPause, g_cfg.hotkeyAnnot, g_cfg.hotkeyLongShot,
                       g_cfg.hotkeyTranslate);
    SaveSettings(g_cfg);
}

// ---------------------------------------------------------------------------
// GPU 设备丢失后的进程内恢复
// ---------------------------------------------------------------------------
// 旧设备已死（TDR / 驱动重置），但窗口/托盘/热键/ImGui 上下文（含字体图集）
// 都与设备无关，可以保留。按依赖顺序重建：WGC 停止 -> ImGui DX11 后端 ->
// UI 纹理 -> 旧设备释放 -> 新设备/交换链 -> 后端重绑 -> UI 纹理重建 -> WGC 重启。
// 返回 false = 恢复失败，此时只能退出程序。
static bool RecoverFromDeviceLost()
{
    LOG_INFO(L"GPU 设备恢复: 开始重建设备链");

    // 1. 先停 WGC：帧回调线程引用的纹理全部属于旧设备，避免恢复期间继续报错
    g_cap.Stop();

    // 2. 释放 ImGui DX11 后端与所有旧设备上的 UI 纹理（字体图集在 ImGui
    //    上下文里，随重新 Init 自动重建，LoadThemeFonts 不需要重跑）
    ImGui_ImplDX11_Shutdown();
    g_st.previewSRV.Reset();
    g_st.previewTex = nullptr;
    g_st.previewW = g_st.previewH = 0;
    g_st.appIconSRV.Reset();
    g_st.shotSRV.Reset();

    // 3. 释放 Recorder 缓存的旧设备资源（暂存/缩放/着色器等）
    g_rec.ReleaseDeviceResources();

    // 4. 旧设备/交换链彻底释放后重建设备
    g_gfx.Shutdown();
    RECT rc{};
    GetClientRect(g_hwnd, &rc);
    LONG w = rc.right - rc.left, h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0)   // 最小化/异常态兜底
    {
        w = g_cfg.windowW;
        h = g_cfg.windowH;
    }
    if (!g_gfx.Init(g_hwnd, (int)w, (int)h))
    {
        LOG_ERR(L"GPU 设备恢复: 设备/交换链重建失败");
        return false;
    }

    // 5. ImGui 后端重新绑定新设备
    if (!ImGui_ImplDX11_Init(g_gfx.Device(), g_gfx.Context()))
    {
        LOG_ERR(L"GPU 设备恢复: ImGui 后端初始化失败");
        return false;
    }

    // 6. UI 图像纹理按需重建（导航图标、截图缩略图）
    {
        std::vector<BYTE> iconPx;
        if (AppIcon::LoadBGRA(kNavIconPx, iconPx))
            g_st.appIconSRV = g_gfx.CreateMemorySRV(iconPx.data(), kNavIconPx, kNavIconPx);
        if (g_st.lastShot.w > 0 && g_st.lastShot.h > 0 && !g_st.lastShot.pixels.empty())
        {
            ImageBGRA thumb;
            const ImageBGRA& src = MakeThumbnail(g_st.lastShot, kShotThumbMaxDim, thumb)
                                       ? thumb : g_st.lastShot;
            g_st.shotSRV = g_gfx.CreateMemorySRV(src.pixels.data(), src.w, src.h);
        }
    }

    // 7. WGC 用新设备重启（预览恢复常开，按当前画面来源）；失败不阻断程序，仅提示
    {
        std::wstring err;
        g_recPhase = RecPhase::None;   // 恢复期间作废任何半途的区域框选
        // 连同隐藏的主窗口一起放回来：其余作废 g_recPhase 的地方都配了这一次恢复，
        // 漏掉会让主窗口一直停在 SW_HIDE（用户看不到界面，只能走托盘唤回）
        RestoreWindowAfterRegion();
        if (!StartPreviewCapture(err))
        {
            LOG_ERR(L"GPU 设备恢复: WGC 捕获重启失败: %s", err.c_str());
            g_st.errPopup = "图形设备已恢复，但屏幕捕获重启失败：" + WideToUtf8Str(err);
        }
    }

    LOG_INFO(L"GPU 设备恢复: 完成");
    return true;
}

// ---------------------------------------------------------------------------
// 窗口过程
// ---------------------------------------------------------------------------
static LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
        return true;

    // 资源管理器崩溃/重启后会广播 TaskbarCreated：之前的托盘图标随之失效，
    // 必须重新加回，否则驻留后台的图标凭空消失（用户会以为程序已经退出）
    if (msg == g_taskbarCreatedMsg && g_taskbarCreatedMsg != 0)
    {
        if (!g_tray.ReAdd())
            LOG_WARN(L"资源管理器重启后托盘图标重建失败");
        return 0;
    }

    switch (msg)
    {
    case WM_SIZE:
        if (g_gfx.Device() != nullptr && wParam != SIZE_MINIMIZED)
            g_gfx.Resize(LOWORD(lParam), HIWORD(lParam));
        return 0;

    case WM_DISPLAYCHANGE:
        // 分辨率/显示器拓扑变化（含远控软件虚拟屏插拔切换）：防抖后在空闲态重建预览捕获
        g_captureAutoHealPending = true;
        g_captureAutoHealTick = GetTickCount64();
        break;

    case WM_POWERBROADCAST:
        if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND)
        {
            g_captureAutoHealPending = true;
            g_captureAutoHealTick = GetTickCount64();
        }
        break;

    case WM_WTSSESSION_CHANGE:
        // 解锁 / 远控接入或切回本地都会改变底层显示路径（GameViewer 等远控软件尤其明显），
        // WGC 会话容易留下僵尸黑帧。锁屏事件本身不处理（锁屏下重启 WGC 也不产帧）。
        if (wParam == WTS_SESSION_UNLOCK || wParam == WTS_SESSION_LOGON ||
            wParam == WTS_SESSION_REMOTE_CONTROL || wParam == WTS_REMOTE_CONNECT ||
            wParam == WTS_CONSOLE_CONNECT)
        {
            g_captureAutoHealPending = true;
            g_captureAutoHealTick = GetTickCount64();
        }
        break;

    case WM_EXITSIZEMOVE:
        // 记住窗口外框尺寸供下次启动还原（与 settings 的钳制范围一致）。
        // 最大化时跳过：双击标题栏最大化同样会走一次 EXITSIZEMOVE，
        // 那时取到的是整屏尺寸，会把下次启动的还原尺寸变成「几乎全屏」
        if (!IsIconic(hWnd) && !IsZoomed(hWnd))
        {
            RECT wr{};
            if (GetWindowRect(hWnd, &wr))
            {
                const int ww = (int)(wr.right - wr.left);
                const int wh = (int)(wr.bottom - wr.top);
                if (ww >= 900 && ww <= 3840 && wh >= 600 && wh <= 2160 &&
                    (ww != g_cfg.windowW || wh != g_cfg.windowH))
                {
                    g_cfg.windowW = ww;
                    g_cfg.windowH = wh;
                    SaveSettings(g_cfg);
                }
            }
        }
        return 0;

    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU)
            return 0;   // 屏蔽 Alt 菜单键闪烁
        break;

    case WM_HOTKEY:
    {
        // 设置页正在捕获按键：原样吞掉，避免按到旧组合误触截图/录制
        // （捕获行只管录入文本，真正的注册走「自动应用」流程）
        if (g_ui.IsCapturingHotkey())
            return 0;
        // 长按连发已在注册侧用 MOD_NOREPEAT 屏蔽（原先这里判 lParam bit15 想过滤
        // 连发，但 WM_HOTKEY 的 lParam 低 16 位是修饰键掩码、bit15 恒为 0，从未生效）
        switch ((UINT)wParam)
        {
        case HK_CAPTURE_ID:
            g_st.wantShot = true;   // 进入全屏框选（单击 = 整屏）
            break;
        case HK_LONGSHOT_ID:
            // 长截屏：同样先框选选区域，确认后自动进长截屏
            g_st.wantLongShot = true;
            break;
        case HK_TRANSLATE_ID:
            // 截图翻译：框选确认后直接自动 OCR + 翻译
            g_st.wantTranslate = true;
            break;
        case HK_RECORD_ID:
            if (g_st.saving)
                break;
            if (g_st.recording && g_st.paused)  g_st.wantResume = true;
            else if (g_st.recording)            g_st.wantStopRecord = true;
            else                                g_st.wantStartRecord = true;
            break;
        case HK_PAUSE_ID:
            // 暂停/继续：只在录制中有效（空闲与保存阶段按了没有任何副作用）
            if (g_st.recording && !g_st.saving)
            {
                if (g_st.paused) g_st.wantResume = true;
                else             g_st.wantPause = true;
            }
            break;
        case HK_ANNOT_ID:
            // 实时标注层：录制中才允许开启（空闲时没有画面可标注，且会挡住操作）。
            // 但「关闭」必须无条件允许：标注层是全屏置顶且拦截鼠标的，一旦它在
            // 非录制态还开着（停止录制的瞬间、切换分片、设备丢失等），热键若也
            // 拒绝关闭，用户就只能靠 Esc/右键退出
            if (LiveAnnotVisible())
            {
                LiveAnnotHide();
                g_st.SetToast(L"实时标注已关闭");
                LOG_INFO(L"实时标注: 关闭");
                break;
            }
            if (!(g_st.recording && !g_st.saving && !g_rotating.load()))
            {
                g_st.SetToast(L"实时标注仅在录制中可用");
                break;
            }
            {
                const int toolIdx =
                    (g_cfg.liveAnnotTool < 0 || g_cfg.liveAnnotTool >= (int)LiveAnnotTool::Count)
                        ? 0 : g_cfg.liveAnnotTool;
                const bool on = LiveAnnotToggle((LiveAnnotTool)toolIdx, g_cfg.liveAnnotColor);
                g_st.SetToast(on ? L"实时标注已开启（Esc 退出）" : L"实时标注已关闭");
                LOG_INFO(L"实时标注: %s", on ? L"开启" : L"关闭");
            }
            break;
        case HK_SHOW_ID:
            g_st.wantShowWindow = true;
            break;
        default:
            break;
        }
        return 0;
    }

    case WM_CAPTURE_WAKE:
        g_st.wantShowWindow = true;   // 第二个实例请求把本机主窗口唤到前台
        return 0;

    case WM_TRAYICON:
    {
        TrayAction act = TrayAction::None;
        if (g_tray.OnMessage(wParam, lParam, act))
        {
            switch (act)
            {
            case TrayAction::Show:     g_st.wantShowWindow = true;  break;
            case TrayAction::Capture:  g_st.wantShot = true;         break;
            case TrayAction::Record:
                if (g_st.saving)
                    break;
                if (g_st.recording && g_st.paused)  g_st.wantResume = true;
                else if (g_st.recording)            g_st.wantStopRecord = true;
                else                                g_st.wantStartRecord = true;
                break;
            case TrayAction::Pause:
                if (g_st.recording && !g_st.paused) g_st.wantPause = true;
                else if (g_st.recording)            g_st.wantResume = true;
                break;
            case TrayAction::OpenDir:
                if (!g_cfg.saveDir.empty())
                {
                    if (GetFileAttributesW(g_cfg.saveDir.c_str()) == INVALID_FILE_ATTRIBUTES)
                        g_st.errPopup = "输出目录不存在：" + WideToUtf8Str(g_cfg.saveDir);
                    else
                        ShellExecuteW(nullptr, L"open", g_cfg.saveDir.c_str(),
                                      nullptr, nullptr, SW_SHOWNORMAL);
                }
                break;
            case TrayAction::Settings:  g_st.wantSettingsPage = true; break;
            case TrayAction::CheckUpdate:
                // 跳到设置页并立即查一次：用户是从托盘点的「检查更新…」，
                // 期待的是马上看到结果，而不是还要自己再点一次按钮
                g_st.wantSettingsPage = true;
                ArmUpdateFailurePopup();   // 与设置页按钮一致：手动失败可弹框
                Update::CheckNow();
                break;
            case TrayAction::Quit:      g_st.wantQuit = true;        break;
            default: break;
            }
            return 0;
        }
        break;
    }

    case WM_CLOSE:
        // 有托盘时不退出，改为最小化到托盘
        if (g_tray.Valid())
        {
            // 关闭窗口 = 收进托盘，且刻意不弹气泡：用户关主界面时不该再被提示
            // 「程序仍在后台运行」。托盘图标常驻 + 托盘菜单「显示主窗口」已足够说明。
            ShowWindow(hWnd, SW_HIDE);
            LOG_INFO(L"主窗口已收进托盘（不弹气泡提示）");
            return 0;
        }
        break;

    case WM_DESTROY:
        LOG_INFO(L"收到 WM_DESTROY, 窗口销毁");
        WTSUnRegisterSessionNotification(hWnd);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

// ---------------------------------------------------------------------------
// 入口
// ---------------------------------------------------------------------------
int WINAPI wWinMain(
    _In_ HINSTANCE hInstance,
    _In_opt_ HINSTANCE hPrevInstance,
    _In_ LPWSTR lpCmdLine,
    _In_ int nShowCmd)
{
    (void)hPrevInstance; (void)lpCmdLine;

    // ---- 更新助手模式 ----
    // 必须排在单实例互斥量之前：本 exe 的第二个实例会被互斥量判定为「已有实例」
    // 直接退出，助手就永远等不到该做的换文件动作
    if (Update::RunApplyHelper())
        return 0;

    // ---- 命令行自动化（--record / --shot）----
    // 必须排在单实例互斥量之前：CI/批处理可能同时拉起多个实例，
    // 而 CLI 模式不建主窗口、不注册热键，与 GUI 实例互不干扰。
    // 返回 -1 = 不是命令行模式，继续走 GUI 流程
    {
        const int cliCode = CliRunFromCommandLine();
        if (cliCode >= 0)
            return cliCode;
    }

    // ---- 单实例 ----
    // 必须在 LogInit 之前判定：日志名按启动秒级时间戳生成，若第二个实例先初始化日志，
    // 同一秒启动会往同一份文件里追加；两份配置也会互相覆盖。
    // 更新后重启的实例带 --updated：此刻旧进程刚退出、互斥量可能还没释放，
    // 这时要重试等待而不是秒退，否则用户会看到「程序自己关掉了且不再出现」
    // 结果只有两种：拿到互斥量（hSingleInstance != nullptr）或确认已有实例。
    // 不要用「曾经撞到过」的中间态做判断：重试期间一旦撞到过就算 true，
    // 后来真抢到锁也仍会走 return 0，表现为更新后新版本起来又秒退
    const bool isRelaunch = Update::HasRelaunchFlag();
    HANDLE hSingleInstance = nullptr;
    bool anotherInstance = false;
    for (int attempt = 0; attempt < 40; ++attempt)
    {
        HANDLE h = CreateMutexW(nullptr, FALSE, L"Local\\Capture.SingleInstance");
        if (h == nullptr)
            break;                                   // 创建失败：按无互斥量继续（原行为）
        if (GetLastError() != ERROR_ALREADY_EXISTS)
        {
            hSingleInstance = h;                     // 拿到互斥量
            break;
        }
        CloseHandle(h);
        if (!isRelaunch)
        {
            anotherInstance = true;                  // 普通实例：撞到即交给已有实例
            break;
        }
        Sleep(250);                                  // 更新后重启：最多等 10s
    }
    // 等满 10s 仍没抢到：说明确实有实例在跑（而不是刚退出的旧进程），
    // 此时再开一份就变成了双实例，配置与日志会互相覆盖
    if (!hSingleInstance && isRelaunch)
        anotherInstance = true;

    if (anotherInstance)
    {
        // 已有实例在跑：把它唤到前台后直接退出，全程不碰日志与配置
        if (HWND existing = FindWindowW(kMainWndClass, nullptr))
            PostMessageW(existing, WM_CAPTURE_WAKE, 0, 0);
        return 0;
    }

    // 崩溃转储必须在日志/配置之前装好：任何后续初始化都可能崩，
    // 而且处理器本身不依赖日志系统（崩溃时日志锁可能是坏的）
    InstallCrashHandler();

    LogInit();
    LOG_INFO(L"程序入口 wWinMain");

    // ---- 上次异常退出的转储 ----
    // 只提示一次：TakeCrashReport 会把文件改名加 seen_ 前缀，
    // 用户没处理也不会每次启动都弹
    {
        std::wstring dmp, txt;
        if (TakeCrashReport(dmp, txt))
        {
            LOG_WARN(L"发现上次异常退出的转储: %s", dmp.c_str());
            std::wstring msg =
                L"上次运行时程序异常退出，已自动保存崩溃转储文件：\n\n" + dmp +
                L"\n\n可以把它发给开发者用于定位问题。是否打开所在文件夹？";
            if (MessageBoxW(nullptr, msg.c_str(), L"Capture",
                            MB_ICONWARNING | MB_YESNO) == IDYES)
                RevealInExplorer(dmp);
        }
        CleanupCrashDumps(10);   // 只留最近 10 份，避免日志目录无限膨胀
    }

    // ---- 系统版本下限 ----
    // 画面抓取走 Windows.Graphics.Capture（需 Win10 1803 / 内部版本 17763）。
    // 不在这里拦的话，用户点「截图」/「开始录制」才会看到一串看不懂的
    // 「Direct3D11CaptureFramePool 创建失败 / 0x80070490」之类的错误，
    // 根本想不到是系统太旧。取不到版本号（返回 0）一律放行，宁可让用户试。
    const unsigned sysBuild = SystemBuildNumber();
    if (sysBuild != 0 && sysBuild < 17763)
    {
        wchar_t msg[320] = {};
        swprintf_s(msg, 320,
                   L"Capture 需要 Windows 10 1803（内部版本 17763）或更高版本。\n\n"
                   L"当前系统内部版本：%u。\n\n"
                   L"请升级 Windows 后再运行本程序。", sysBuild);
        LOG_ERR(L"系统版本过低(内部版本 %u < 17763), 拒绝启动", sysBuild);
        MessageBoxW(nullptr, msg, L"Capture", MB_ICONERROR);
        LogShutdown();
        return 1;
    }

    if (isRelaunch)
    {
        LOG_INFO(L"本次为更新后重启");
        // 新版本起来了：上次替换留下的 .old 没有用了，删掉；
        // 万一新版本起不来而回滚了，这个文件也不会被删（那时它已被改名回去）
        Update::CleanupStaleBackup();
    }
    ImGui_ImplWin32_EnableDpiAwareness();

    // ---- 设置 ----
    LoadSettings(g_cfg);   // 内部已补全默认值
    FillDefaults(g_cfg);

    // ---- 更新模块（启动静默检查，最短间隔 24h）----
    // skipTag 必须一起传入：忽略状态只持久化在 settings.json 里
    Update::Init(g_cfg.updateAutoCheck, g_cfg.updateLastCheck, g_cfg.updateSkipTag);

    // ---- 开机自启动 ----
    // 只在「注册表里是我们自己的命令、但 exe 路径变了或缺少 --minimized」时自愈。
    // 若值被用户/任务管理器删掉（AutostartValueExists 为 false），必须尊重这个动作：
    // 原先只看「配置意愿为开」，删掉后下次启动照样写回去，用户会认为关不掉
    {
        const bool valueExists = AutostartValueExists();
        if (g_cfg.autoStart && valueExists && !AutostartIsEnabled())
        {
            if (AutostartEnable())
                LOG_INFO(L"开机自启动注册表已按配置修复（exe 路径变化）");
            else
                LOG_WARN(L"开机自启动注册表修复失败，可在设置页重新开启");
        }
        else if (g_cfg.autoStart && valueExists && !AutostartHasMinimizedFlag())
        {
            if (AutostartEnable())
                LOG_INFO(L"开机自启动命令已补最小化标志(--minimized)");
            else
                LOG_WARN(L"开机自启动最小化标志补写失败");
        }
        else if (g_cfg.autoStart && !valueExists)
        {
            // 用户在系统侧关掉了自启动：把意愿同步成关闭，避免设置页开关与实际不一致
            // （设置页读的是注册表真实状态，配置若不跟进，下次开还会被别处当成「想开」）
            g_cfg.autoStart = false;
            SaveSettings(g_cfg);
            LOG_INFO(L"开机自启动项已被系统侧移除，已同步关闭配置意愿");
        }
    }

    // ---- 窗口 ----
    // 应用图标统一来自 exe 资源 IDI_CAPTURE（Capture.rc + ico/Capture.ico）
    HICON iconBig   = AppIcon::Load((UINT)GetSystemMetrics(SM_CXICON),
                                    (UINT)GetSystemMetrics(SM_CYICON));
    HICON iconSmall = AppIcon::Load((UINT)GetSystemMetrics(SM_CXSMICON),
                                    (UINT)GetSystemMetrics(SM_CYSMICON));
    if (!iconSmall)
        iconSmall = AppIcon::Load(16, 16);
    if (!iconBig)
        iconBig = iconSmall;   // 大图标缺失时用小图标兜底

    const wchar_t* const CLASS_NAME = kMainWndClass;
    WNDCLASSEXW wc = { sizeof(wc), CS_HREDRAW | CS_VREDRAW, WndProc };
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hIcon = iconBig;        // 标题栏左上角 / 任务栏（大图标）
    wc.hIconSm = iconSmall;    // 标题栏左上角（小图标）
    wc.lpszClassName = CLASS_NAME;
    RegisterClassExW(&wc);

    g_hwnd = CreateWindowExW(0, CLASS_NAME, L"Capture - 屏幕截取与录制",
                             WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                             g_cfg.windowW, g_cfg.windowH, nullptr, nullptr,
                             hInstance, nullptr);
    if (!g_hwnd)
    {
        LOG_ERR(L"窗口创建失败");
        MessageBoxW(nullptr, L"窗口创建失败", L"Capture", MB_ICONERROR);
        return 1;
    }

    // 订阅本会话的解锁/远控切换通知（窗口隐藏到托盘时同样会收到）
    if (!WTSRegisterSessionNotification(g_hwnd, NOTIFY_FOR_THIS_SESSION))
        LOG_WARN(L"WTS 会话通知注册失败(0x%08lX)，解锁后依赖截图前自检与断流看门狗恢复",
                 GetLastError());

    // 再显式设置一次：类图标在某些 shell 场景下不会自动刷新到任务栏按钮
    if (iconBig)
        SendMessageW(g_hwnd, WM_SETICON, ICON_BIG, (LPARAM)iconBig);
    if (iconSmall)
        SendMessageW(g_hwnd, WM_SETICON, ICON_SMALL, (LPARAM)iconSmall);

    RECT rc{};
    GetClientRect(g_hwnd, &rc);
    LOG_INFO(L"主窗口创建成功: %ldx%ld", rc.right - rc.left, rc.bottom - rc.top);
    if (!g_gfx.Init(g_hwnd, rc.right - rc.left, rc.bottom - rc.top))
    {
        LOG_ERR(L"Direct3D 11 初始化失败");
        MessageBoxW(nullptr, L"Direct3D 11 初始化失败", L"Capture", MB_ICONERROR);
        return 1;
    }
    LOG_INFO(L"Direct3D 11 初始化成功");

    // ---- ImGui ----
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;   // 布局不持久化（设置由 settings.json 负责）
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

    LoadThemeFonts();
    SetDarkMode(g_cfg.darkMode);
    ApplyTheme();

    ImGui_ImplWin32_Init(g_hwnd);
    ImGui_ImplDX11_Init(g_gfx.Device(), g_gfx.Context());
    LOG_INFO(L"ImGui 初始化完成");

    // ---- 界面左上角标识用的图标纹理（与标题栏/任务栏/托盘同一图标）----
    {
        std::vector<BYTE> iconPx;
        if (AppIcon::LoadBGRA(kNavIconPx, iconPx))
            g_st.appIconSRV = g_gfx.CreateMemorySRV(iconPx.data(), kNavIconPx, kNavIconPx);
        else
            LOG_WARN(L"界面标识图标纹理创建失败(导航栏将只显示文字)");
    }

    // ---- 托盘 + 全局热键 + UI ----
    g_taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");
    g_tray.Create(g_hwnd);
    // 悬浮控制条：窗口在录制开始时才创建，这里只登记回调
    OverlayBarInit(GetModuleHandleW(nullptr), OnOverlayAction);
    // 实时标注层同理：只在按热键时创建/显示，这里只登记回调
    LiveAnnotInit(GetModuleHandleW(nullptr), OnLiveAnnotAction);
    g_ui.Init(&g_st, &g_cfg, g_hwnd);
    ApplyHotkeys();

    // ---- 屏幕捕获（预览常开，按设置的画面来源启动）----
    {
        std::wstring err;
        if (!StartPreviewCapture(err))
        {
            LOG_ERR(L"屏幕捕获启动失败: %s", err.c_str());
            g_st.errPopup = WideToUtf8Str(err);
        }
    }

    // 开机自启动（注册表命令带 --minimized）只驻留托盘，不弹主窗口；
    // 用户双击/正常启动走 nShowCmd 原样显示
    const bool startMinimized =
        HasStartupToken(L"--minimized") || HasStartupToken(L"--tray");
    if (startMinimized)
    {
        ShowWindow(g_hwnd, SW_HIDE);
        LOG_INFO(L"最小化启动(--minimized): 主窗口保持隐藏，仅托盘驻留");
    }
    else
    {
        ShowWindow(g_hwnd, nShowCmd);
    }
    LOG_INFO(L"进入消息循环");

    // ---- 消息循环 ----
    MSG msg{};
    bool done = false;
    ULONGLONG lastTrayTick = 0;
    while (!done)
    {
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessage(&msg);
            if (msg.message == WM_QUIT)
                done = true;
        }
        if (done)
            break;

        // ---- 消费动作请求 ----
        if (g_st.wantQuit)
        {
            g_st.wantQuit = false;
            if (g_st.recording)
            {
                // 录制中退出：先走正常停止流程，避免 MP4 尾部未写导致文件损坏
                g_st.wantStopRecord = true;
                g_quitPending = true;
                g_st.SetToast(L"正在结束录制并保存文件，请稍候…");
            }
            else if (g_st.saving)
            {
                // 保存阶段不能 DestroyWindow（MP4 尾部还没写完）。此前这里两个分支都不成立，
                // wantQuit 已被清零，用户的退出请求被静默吞掉。改为登记退出意图，
                // 由下方 g_quitPending 检查在 Finalize 完成后执行真正的销毁
                g_quitPending = true;
                g_st.SetToast(L"正在保存文件，保存完成后自动退出…");
            }
            else
            {
                // 区域框选期间：先作废该流程并把隐藏的窗口放回来，
                // 否则窗口会一直保持不可见（帧号已丢弃，无法再推进）
                g_recPhase = RecPhase::None;
                RestoreWindowAfterRegion();
                DestroyWindow(g_hwnd);   // 触发 WM_DESTROY -> PostQuitMessage
            }
            continue;
        }
        if (g_quitPending && !g_st.IsBusy())
        {
            g_quitPending = false;
            g_recPhase = RecPhase::None;
            DestroyWindow(g_hwnd);
            continue;
        }

        // ---- GPU 设备丢失（TDR / 驱动重置）----
        // WGC / MF / UI 共用同一设备，一丢全挂：视频帧全部失败、画面冻结、WGC 不再出帧。
        // 处理：先走标准两阶段停止把手头已写入的帧 Finalize 进文件；保存完成后
        // 不再退出程序，而是弹窗告知并进程内重建设备链（RecoverFromDeviceLost），
        // 让程序回到可用状态继续运行
        if (!g_deviceLost && (g_gfx.IsDeviceLost() || g_rec.IsDeviceLost()))
        {
            g_deviceLost = true;
            LOG_ERR(L"检测到 GPU 设备丢失, 保存已写入内容后将尝试恢复");
            if (g_st.recording && !g_st.wantStopRecord)
                g_st.wantStopRecord = true;
        }
        if (g_deviceLost && !g_st.IsBusy())
        {
            // 保存已完成（或本就空闲）。先停 WGC 让死设备安静下来，再告知用户
            g_cap.Stop();
            MessageBoxW(nullptr,
                        L"显卡设备被系统重置（驱动崩溃 / TDR），本次录制已中止。\n"
                        L"已写入的部分已保存到输出目录。\n\n"
                        L"点击「确定」后程序会自动恢复运行，无需重启。\n"
                        L"若频繁出现，建议更新或回退显卡驱动。",
                        L"Capture", MB_ICONWARNING | MB_TOPMOST);
            if (RecoverFromDeviceLost())
            {
                g_deviceLost = false;
                g_st.SetToast(L"图形设备已恢复，可继续使用");
            }
            else
            {
                MessageBoxW(nullptr,
                            L"图形设备自动恢复失败，程序即将退出。\n建议重启电脑后再试。",
                            L"Capture", MB_ICONERROR | MB_TOPMOST);
                DestroyWindow(g_hwnd);
            }
            continue;
        }
        if (g_st.wantShowWindow)
        {
            g_st.wantShowWindow = false;
            // 截图/区域框选前隐藏主窗口的那几十毫秒内忽略恢复请求：提前显示会把窗口
            // 重新带回画面，框选底图里就会出现本程序窗口（框选结束后会自行恢复）
            if (g_shotPhase == ShotPhase::None && g_recPhase == RecPhase::None)
                ShowMainWindow();
        }
        if (g_st.wantSettingsPage)
        {
            g_st.wantSettingsPage = false;
            g_ui.SetPage(2);
            ShowMainWindow();
        }
        // 必须排在 BeginShot 之前：下面那一段会无条件清掉 wantShot 并直接进框选，
        // 拦在后面永远不生效（表现为「先弹一层截图遮罩，紧接着再弹一层区域遮罩」）
        if ((g_st.wantShot || g_st.wantTranslate) && g_recPhase != RecPhase::None)
        {
            // 区域框选中：截图的遮罩会与它抢全屏，先拦下（用户可稍后再截）
            g_st.wantShot = false;
            g_st.wantTranslate = false;
            g_st.SetToast(L"正在选择录制区域，请先完成或取消");
        }
        if (g_st.wantShot)
        {
            g_st.wantShot = false;
            g_st.wantLongShot = false;
            g_st.wantTranslate = false;
            g_shotLongShot = false;
            g_shotTranslate = false;
            BeginShot();
        }
        if (g_st.wantLongShot)
        {
            g_st.wantLongShot = false;
            g_st.wantTranslate = false;
            g_shotLongShot = true;
            g_shotTranslate = false;
            BeginShot();
        }
        if (g_st.wantTranslate)
        {
            g_st.wantTranslate = false;
            g_st.wantLongShot = false;
            g_shotLongShot = false;
            g_shotTranslate = true;
            BeginShot();
        }
        if (g_shotPhase == ShotPhase::WaitFrame)
        {
            // 至少等两帧：一帧可能仍是隐藏前/重启会话前的旧帧，两帧后才保证来自当前会话。
            // 帧停更时不拿旧 latestTex_ 兜底进框选，而是重建会话重试；重试用尽再明确报错。
            const ULONGLONG waited = GetTickCount64() - g_shotHideTick;
            if (g_st.frameCount.load() >= g_shotFrameMark + 2)
            {
                const bool ls = g_shotLongShot;
                const bool tr = g_shotTranslate;
                g_shotLongShot = false;
                g_shotTranslate = false;
                DoShot(ls, tr);
            }
            else if (waited >= 500)
            {
                const bool windowMinimized =
                    (g_cfg.captureSource == CapWindow && IsIconic(g_st.capWindow));
                if (windowMinimized)
                {
                    // 最小化窗口 WGC 不出帧属正常，直接用最近一帧进框选
                    const bool ls = g_shotLongShot;
                    const bool tr = g_shotTranslate;
                    g_shotLongShot = false;
                    g_shotTranslate = false;
                    DoShot(ls, tr);
                }
                else if (!g_st.IsBusy() && g_recPhase == RecPhase::None &&
                         g_shotRetry < kShotMaxCaptureRetries)
                {
                    ++g_shotRetry;
                    LOG_WARN(L"截图等帧超时(500ms 无足够新帧): 重建会话重试 (%d/%d)",
                             g_shotRetry, kShotMaxCaptureRetries);
                    RestartPreviewCaptureForRecovery(L"截图等帧超时");
                    g_shotFrameMark = g_st.frameCount.load();
                    g_shotHideTick = GetTickCount64();
                }
                else
                {
                    g_shotPhase = ShotPhase::None;
                    g_shotLongShot = false;
                    g_shotTranslate = false;
                    RestoreWindowAfterShot();
                    ReportShotFailure(L"屏幕捕获长时间没有新画面，已放弃本次截图。请重试或重启软件。");
                }
            }
        }
        if (g_st.wantStartRecord)
        {
            g_st.wantStartRecord = false;
            if (g_recPhase == RecPhase::WaitRegionFrame)
            {
                // 正在等区域框选：再按开始 = 取消，并把隐藏的窗口放回来
                g_recPhase = RecPhase::None;
                RestoreWindowAfterRegion();
                g_st.SetToast(L"已取消选择录制区域");
            }
            else if (g_st.countdownActive)
            {
                // 倒计时中再按开始 = 取消
                g_st.countdownActive = false;
                g_st.SetToast(L"已取消延时开始");
            }
            else if (g_cfg.recDelaySec > 0 && !g_st.IsBusy())
            {
                g_st.countdownActive = true;
                g_st.countdownEnd = GetTickCount64() + (ULONGLONG)g_cfg.recDelaySec * 1000;
                wchar_t buf[64];
                swprintf(buf, 64, L"%d 秒后开始录制，再按一次取消…", g_cfg.recDelaySec);
                g_st.SetToast(buf);
                LOG_INFO(L"延时开始: %d 秒", g_cfg.recDelaySec);
            }
            else
            {
                RequestStartRecording();
            }
        }
        if (g_st.wantCancelCountdown)
        {
            g_st.wantCancelCountdown = false;
            if (g_st.countdownActive)
            {
                g_st.countdownActive = false;
                g_st.SetToast(L"已取消延时开始");
            }
        }
        if (g_st.countdownActive && !g_st.IsBusy())
        {
            if (GetTickCount64() >= g_st.countdownEnd)
            {
                g_st.countdownActive = false;
                RequestStartRecording();
            }
        }
        // 区域录制的等帧阶段（主循环轮询，不用 Sleep 阻塞）
        if (g_recPhase == RecPhase::WaitRegionFrame)
        {
            // 录制请求已发起，此期间不接受停止（会与区域阶段语义冲突）
            g_st.wantStopRecord = false;
            AdvanceRegionPhase();
        }
        if (g_st.wantPause)
        {
            g_st.wantPause = false;
            PauseRecording();
        }
        if (g_st.wantResume)
        {
            g_st.wantResume = false;
            ResumeRecording();
        }
        // 麦克风静音切换：只改标志，采集线程下一次回调就按新状态走
        // （不丢块、不重开设备，故不需要停录制）
        if (g_st.wantMicMuteToggle)
        {
            g_st.wantMicMuteToggle = false;
            if (g_st.recording && g_recMicOk)
            {
                const bool muted = !g_st.micMuted.load();
                g_st.micMuted = muted;
                g_st.SetToast(muted ? L"麦克风已静音" : L"麦克风已取消静音");
                LOG_INFO(L"麦克风静音=%d", muted ? 1 : 0);
                if (g_cfg.showOverlayBar)
                    OverlayBarShow(CurrentOverlayState());
            }
        }
        // 窗口捕获空闲期间目标窗口被关闭：WGC 不再出帧，预览会永久冻结在最后一帧，
        // 按开始录制又只会弹「所选窗口已关闭」而不会自动回退。主动走一遍
        // StartPreviewCapture 的回退分支（复位来源到显示器 + 重启捕获），与启动时一致。
        // 回退成功后 capWindow 被清空、captureSource 变成 CapMonitor，本段自然不再命中
        if (g_recPhase == RecPhase::None && !g_st.IsBusy() &&
            g_cfg.captureSource == CapWindow &&
            g_st.capWindow != nullptr && !IsWindow(g_st.capWindow))
        {
            g_st.wantCaptureRestart = true;
        }
        if (g_st.wantCaptureRestart)
        {
            g_st.wantCaptureRestart = false;
            if (g_st.countdownActive)
            {
                g_st.countdownActive = false;
                g_st.SetToast(L"画面来源已变更，延时开始已取消");
            }
            // 换来源要重启捕获，正在等区域帧的流程必须先作废（隐藏的窗口也要放回来）
            if (g_recPhase == RecPhase::None)
            {
                if (!g_st.IsBusy())
                {
                    std::wstring err;
                    if (!StartPreviewCapture(err))
                        g_st.errPopup = WideToUtf8Str(err);
                    else
                        g_st.SetToast(L"画面来源已切换");
                }
            }
            else
            {
                g_recPhase = RecPhase::None;
                RestoreWindowAfterRegion();
                g_st.SetToast(L"画面来源已变更");
            }
        }
        // 显示拓扑/会话解锁/电源唤醒后的预览捕获自愈：防抖 300ms、仅空闲态执行，最小间隔 5s。
        // 原地重建会话让预览与后续录制都拿到健康的 WGC 帧流，不弹「画面来源已切换」误导用户。
        {
            const ULONGLONG healNow = GetTickCount64();
            if (g_captureAutoHealPending && !g_st.IsBusy() && !g_rotating.load() &&
                g_shotPhase == ShotPhase::None && g_recPhase == RecPhase::None &&
                healNow - g_captureAutoHealTick >= 300 && healNow - g_lastAutoHealDoneTick >= 5000)
            {
                g_captureAutoHealPending = false;
                g_lastAutoHealDoneTick = healNow;
                RestartPreviewCaptureForRecovery(L"系统显示/会话/电源状态变化");
            }

            // 空闲断流看门狗（2s 一查）：事件没覆盖到的会话静默失效也能自愈。
            // 仅在输入桌面为 Default（未锁屏）时判断 5s 无帧断流，避免锁屏/关屏期间空转重启；
            // 最小化窗口捕获不出帧是正常行为，不参与断流判据。
        static ULONGLONG lastHealthCheckTick = GetTickCount64();
            if (healNow - lastHealthCheckTick >= 2000)
            {
                lastHealthCheckTick = healNow;
                const bool capUnhealthy =
                    !g_cap.IsRunning() || g_cap.IsItemClosed() ||
                    (g_cfg.captureSource != CapWindow && g_cap.LastFrameAgeMs() > 5000);
                if (capUnhealthy && !g_st.IsBusy() && !g_rotating.load() &&
                    g_shotPhase == ShotPhase::None && g_recPhase == RecPhase::None &&
                    healNow - g_lastAutoHealDoneTick >= 5000 && IsDefaultInputDesktop())
                {
                    g_lastAutoHealDoneTick = healNow;
                    g_captureAutoHealPending = false;
                    RestartPreviewCaptureForRecovery(L"空闲自检发现捕获断流或会话关闭");
                }
            }
        }
        if (g_st.wantCursorRefresh)
        {
            g_st.wantCursorRefresh = false;
            g_cap.SetCursorCapture(g_cfg.includeCursor);
        }
        if (g_st.wantMicTest)
        {
            g_st.wantMicTest = false;
            // 区域框选期间会抢占麦克风打开（StartRecording 里），试音先让位
            if (g_recPhase == RecPhase::None)
                StartMicTest();
        }
        if (g_micTestActive && GetTickCount64() >= g_micTestUntil)
            StopMicTest(false);
        // 分段：轮询切分片的收尾（工作线程已 Finalize 旧片并建好新片）
        PollSegmentRotation();
        // 分段：到点自动切下一片。判据用「分片开始时刻」而不是录制总时长，
        // 暂停段已经被 baseTime 剪掉，但墙钟仍会走，故这里扣掉本分片的累计暂停时长
        // （g_segPausedMs，切分片时清零；全局 pausedMsTotal 跨分片，扣它会越切越偏）
        if (g_st.recording && !g_st.paused && g_cfg.segmentMin > 0 &&
            !g_rotating.load() && g_segIndex > 0)
        {
            const long long segMs = (long long)(GetTickCount64() - g_segStartTick) - g_segPausedMs;
            if (segMs >= (long long)g_cfg.segmentMin * 60 * 1000)
            {
                UINT sw = 0, sh = 0;
                if (g_rec.SourceSize(sw, sh))
                    BeginSegmentRotation(sw, sh);
            }
        }
        // 录制过程中画面源尺寸变了（切分辨率 / 插拔显示器 / 旋转屏幕）：
        // 编码器已按旧尺寸配置，继续写会拉伸且每帧重建暂存纹理。
        // 有分段能力时改为「结束当前片 + 按新尺寸开下一片」，用户拿到的是两段可播视频
        // 而不是一段报废；未启用分段时保持原行为（中止并提示）
        if (g_st.recording && g_rec.IsSrcSizeBroken())
        {
            if (g_cfg.segmentMin > 0)
            {
                if (!g_rotating.load())
                {
                    // 必须用「变化后的新尺寸」重建：照 SourceSize() 的旧尺寸重建，
                    // 新片写第一帧就又会判定尺寸不符，陷入无限切分片
                    UINT sw = 0, sh = 0;
                    if (!g_rec.BrokenSourceSize(sw, sh))
                        g_rec.SourceSize(sw, sh);
                    if (sw > 0 && sh > 0)
                    {
                        g_segNoCrop = true;   // 旧裁剪矩形对新尺寸已失效
                        BeginSegmentRotation(sw, sh);
                    }
                }
            }
            else
            {
                g_st.wantStopRecord = true;
                g_st.errPopup = "录制过程中画面尺寸发生变化（切换分辨率或旋转屏幕），本次录制已中止；\n"
                                "可在录屏页打开「分段」后，尺寸变化会自动切分成两段继续录";
            }
        }
        // 窗口捕获时窗口被关了：不再有新帧，继续录只会得到冻结画面，就地中止
        if (g_st.recording && g_cfg.captureSource == CapWindow && !IsWindow(g_st.capWindow))
        {
            g_st.wantStopRecord = true;
            g_st.errPopup = "所选窗口已关闭，本次录制已中止";
        }
        // 音频采集线程因设备失效而退出：音轨从此刻起断掉，但录制仍在继续。
        // 必须在界面上说清楚，否则用户只会事后发现「录到一半没声音了」。
        // 只提示一次（各路的提示字段非空即视为已提示，下次开始录制时清空）
        if (g_st.recording)
        {
            if (g_recSysOk && g_sysAudio.HasFailed() && g_st.audioSysInfo.empty())
            {
                g_st.audioSysInfo = L"系统声音采集中断（设备被拔出或被独占）";
                g_st.SetToast(g_st.audioSysInfo);
                LOG_ERR(L"录制中系统声音采集中断");
            }
            if (g_recMicOk && g_micAudio.HasFailed() && g_st.audioMicInfo.empty())
            {
                g_st.audioMicInfo = L"麦克风采集中断（设备被拔出或被独占）";
                g_st.SetToast(g_st.audioMicInfo);
                LOG_ERR(L"录制中麦克风采集中断");
            }
        }
        if (g_st.wantStopRecord)
        {
            g_st.wantStopRecord = false;
            if (g_st.countdownActive)
            {
                g_st.countdownActive = false;
                g_st.SetToast(L"已取消延时开始");
            }
            else
            {
                StopRecordingPhase1();
            }
        }
        if (g_ui.ConsumeHotkeyDirty())
            ApplyHotkeys();

        // ---- 更新：用户确认替换后退出本进程，助手接着换文件并重启 ----
        if (g_st.wantApplyUpdate)
        {
            g_st.wantApplyUpdate = false;
            if (g_st.IsBusy())
            {
                // 录制/保存中途被点（界面已禁用，这里是兜底）：助手已经起了，
                // 但本进程不能立即消失，改为等录制收尾后由 wantQuit 正常退出
                g_st.wantQuit = true;
                g_st.SetToast(L"正在结束录制，退出后自动完成更新…");
            }
            else
            {
                g_st.wantQuit = true;
            }
            continue;
        }

        // ---- 更新：推进工作线程，发现新版本时提示一次 ----
        if (Update::Tick(!g_st.IsBusy()))
        {
            const Update::Info info = Update::LatestInfo();
            g_st.SetToast(L"发现新版本 " + Utf8ToWide(info.tag.c_str()) +
                          L"，可在设置页更新");
        }

        // ---- 捕获帧率统计（每 500ms）----
        ULONGLONG now = GetTickCount64();
        if (now - g_st.lastFpsTick >= 500)
        {
            double dt = (now - g_st.lastFpsTick) / 1000.0;
            long long cnt = g_st.frameCount;
            g_st.capFps = (cnt - g_st.lastFrameCount) / dt;
            g_st.lastFrameCount = cnt;
            g_st.lastFpsTick = now;
        }

        // ---- 托盘状态（每 500ms）----
        if (now - lastTrayTick >= 500)
        {
            lastTrayTick = now;
            UpdateTray();
        }

        // ---- 录制中磁盘剩余检查（每 2s）：<100MB 就地中止，趁还有空间把已写帧 Finalize 进文件
        {
            static ULONGLONG lastDiskTick = 0;
            if (g_st.recording && now - lastDiskTick >= 2000)
            {
                lastDiskTick = now;
                ULONGLONG freeBytes = 0;
                if (GetFreeDiskBytes(g_cfg.saveDir, freeBytes) &&
                    freeBytes < 100ULL * 1024 * 1024)
                {
                    LOG_ERR(L"录制中磁盘耗尽(剩余 %llu MB)，自动停止以保住已录内容",
                            freeBytes / 1024 / 1024);
                    g_st.wantStopRecord = true;
                    g_st.errPopup = "磁盘空间不足（仅剩不到 100MB），本次录制已自动停止";
                }
            }
            if (!g_st.recording)
                lastDiskTick = now;
        }

        // ---- 截图异步保存收尾 ----
        // 保存线程只做编码写盘，提示/自动复制/历史都在这里回主线程处理
        PollShotSave();
        // ---- 动态 GIF 导出收尾与请求消费 ----
        PollGifExport();

        // ---- 文字识别结果 ----
        // OCR 在工作线程跑，主循环只做非阻塞轮询；结果窗已关闭时退化为 Toast/弹窗
        {
            OcrOutcome ocr;
            if (PollOcr(ocr))
            {
                if (ocr.ok)
                {
                    const bool hasText = !ocr.text.empty();
                    const std::wstring shown = hasText ? ocr.text : L"未识别到文字";
                    if (OcrResultWindowVisible())
                    {
                        SetOcrResultWindowText(shown, false, hasText);
                    }
                    else
                    {
                        // 识别期间结果窗已被关闭（用户主动关闭，或新截图前
                        // BeginShot 收起）。尊重这个意图，不再自动弹回抢焦点，
                        // 结果用 Toast 告知，避免覆盖用户的显式关闭动作
                        g_st.SetToast(hasText ? L"文字识别完成" : L"未识别到文字");
                    }
                }
                else if (OcrResultWindowVisible())
                {
                    SetOcrResultWindowText(ocr.error, false, false);
                }
                else
                {
                    g_st.errPopup = WideToUtf8Str(ocr.error);
                }
            }
        }

        // ---- 截图翻译进度与结果 ----
        if (TranslateBusy())
        {
            int stage = 0, chunkCur = 0, chunkTotal = 0;
            GetTranslateProgress(stage, chunkCur, chunkTotal);
            if (stage != 2)
            {
                SetTranslateResultStage(L"正在识别文字…");
            }
            else
            {
                std::wstring s = L"正在云端翻译…";
                if (chunkTotal > 1 && chunkCur > 0)
                    s = L"正在翻译（第 " + std::to_wstring(chunkCur) + L"/" +
                        std::to_wstring(chunkTotal) + L" 段）…";
                SetTranslateResultStage(s);
            }
        }
        {
            TranslateOutcome tr;
            if (PollTranslate(tr))
            {
                if (tr.wasTest)
                {
                    g_st.transTestOk = tr.ok;
                    g_st.transTestText = tr.ok ? (L"测试成功！译文示例：" + tr.text)
                                               : (L"测试失败：" + tr.error);
                }
                else
                {
                    if (tr.ok && tr.charsUsed > 0)
                    {
                        SYSTEMTIME stNow{};
                        GetLocalTime(&stNow);
                        wchar_t mbuf[16]{};
                        swprintf_s(mbuf, L"%04d-%02d", (int)stNow.wYear, (int)stNow.wMonth);
                        if (g_cfg.transUsageMonth != mbuf)
                        {
                            g_cfg.transUsageMonth = mbuf;
                            g_cfg.transUsageChars = 0;
                        }
                        const long long sum = (long long)g_cfg.transUsageChars + tr.charsUsed;
                        g_cfg.transUsageChars = (sum > 2000000000LL) ? 2000000000 : (int)sum;
                        SaveSettings(g_cfg);
                    }
                    if (TranslateResultWindowVisible())
                    {
                        SetTranslateResultOutcome(tr.ok, tr.originalText,
                                                  tr.ok ? tr.text : tr.error);
                        if (tr.ok)
                            g_st.SetToast(L"翻译完成");
                    }
                    else
                    {
                        if (tr.ok)
                            g_st.SetToast(L"翻译已完成");
                        else
                            g_st.errPopup = WideToUtf8Str(tr.error);
                    }
                }
            }
        }

        // ---- UI 帧 ----
        // 设备已丢失时跳过整段渲染：死设备上绘制无意义，且 ImGui DX11 后端
        // 在 Map 失败时的行为不保证；保存流程（帧末 Finalize）照常推进
        if (!g_deviceLost)
        {
            UpdatePreview();
            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGui::NewFrame();
            g_ui.Draw();
            ImGui::Render();

            g_gfx.BeginFrame();
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            g_gfx.Present();
        }

        // 悬浮控制条：只有「录制中」才显示，保存阶段必须保持隐藏
        // （Finalize 期间它只会显示「正在保存」并挡住画面，见 StopRecordingPhase1 的注释；
        // 这里若把 saving 也算进显示条件，Phase1 的隐藏会被下一帧立刻撤销）
        // 录制中关掉开关也要立刻收起，故用 show/hide 两个分支而不是只 show
        //
        // 空闲时另有一次「预览」通道：悬浮条只在录制中出现，用户不录制就完全看不到它，
        // 容易以为功能没生效。录屏页的预览按钮让它在空闲时显示 5 秒
        if (g_st.wantOverlayPreview)
        {
            g_st.wantOverlayPreview = false;
            g_overlayPreviewUntil = GetTickCount64() + 5000;
            LOG_INFO(L"悬浮控制条: 空闲预览 5 秒");
        }
        const bool overlayPreview = !g_st.recording && GetTickCount64() < g_overlayPreviewUntil;
        // 预览态刻意不看 showOverlayBar：录屏页的提示承诺「预览也会显示」，
        // 关掉开关后点预览仍应能看到效果（否则用户没有任何办法确认这个功能长什么样）
        if (overlayPreview || (g_st.recording && g_cfg.showOverlayBar))
            OverlayBarShow(CurrentOverlayState());
        else
            OverlayBarHide();

        // Finalize 放在帧末：用户先看到"正在保存…"再阻塞
        if (g_st.saving)
            StopRecordingPhase2();
    }

    // ---- 清理 ----
    LOG_INFO(L"消息循环结束, 开始清理资源");
    // 识别结果窗与贴图窗口都不归主窗口所有，必须显式销毁；工作线程在退出前收尾
    CloseOcrResultWindow();
    CloseTranslateResultWindow();
    CloseAllPinWindows();
    LiveAnnotShutdown();
    OverlayBarShutdown();
    ShutdownOcr();
    ShutdownTranslate();
    // 异步保存线程兜底（正常退出时保存早已完成，此处 join 立即返回）
    if (g_saveThread.joinable())
        g_saveThread.join();
    // 分段切换线程同理：它可能正在 Finalize/Init 编码器，join 后才能碰 g_rec
    if (g_rotThread.joinable())
        g_rotThread.join();
    // 截图保存线程同理：退出时若还在写盘，等它写完再拆资源
    if (g_shotSave.th.joinable())
        g_shotSave.th.join();
    // GIF 导出线程：置取消标志让它尽快中止（不写半截文件），再 join 收尾
    if (g_gifJob.th.joinable())
    {
        g_st.gifExportCancel.store(true);
        g_gifJob.th.join();
    }
    // 更新相关的运行态回写配置：检查时刻决定下次启动是否自动查，
    // 忽略的版本决定以后还提不提（两者都由设置页/更新流程改动）
    g_cfg.updateLastCheck = Update::LastCheckUnix();
    g_cfg.updateSkipTag = Update::SkipTag();
    SaveSettings(g_cfg);
    Update::Shutdown();
    if (hSingleInstance) { CloseHandle(hSingleInstance); hSingleInstance = nullptr; }
    g_hotkey.Unregister();
    g_tray.Destroy();
    // 窗口已随 WM_DESTROY 销毁，图标句柄不再被 shell 引用，可以释放
    if (iconSmall && iconSmall != iconBig)
        DestroyIcon(iconSmall);
    if (iconBig)
        DestroyIcon(iconBig);
    g_ui.Shutdown();
    g_cap.Stop();
    if (g_rec.IsRecording())
        g_rec.Stop();
    StopAudio();

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    g_gfx.Shutdown();
    LogShutdown();
    return 0;
}
