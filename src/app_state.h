#pragma once
// 全局运行状态：录制状态机、预览/截图纹理、UI 动作请求、提示消息
// UI 层只读渲染并写"动作请求"，主循环消费后执行真实操作（跨线程职责单一）
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <atomic>
#include <string>
#include <vector>
#include "screenshot/screenshot.h"

enum class RunState
{
    Idle,        // 空闲
    Recording,   // 录制中
    Saving,      // 停止写入，正在 Finalize
};

struct AppState
{
    // ---- 录制状态机：Idle -> Recording -> Saving -> Idle ----
    std::atomic<bool> recording { false };
    bool saving = false;
    // 暂停：仍处 Recording 态（配置继续锁定），音视频回调直接丢帧，
    // 恢复时把 baseTime 前移暂停时长，时间轴无缝（暂停段被剪掉）
    std::atomic<bool> paused { false };
    // 录制起始时刻（100ns，MF 时钟基准，写帧时间戳用）。
    // 原子量：UI 线程写（开始录制 + 恢复时前移暂停时长），WGC 帧回调线程与
    // 音频采集线程读。暂停恢复会在录制中途改写它，普通 long long 属数据竞争
    std::atomic<long long> baseTime { 0 };
    ULONGLONG recordStartTick = 0;  // 录制起始的 GetTickCount64（UI 计时显示用）
    long long pauseStartTs = 0;     // 本次暂停开始的 MF 时钟时刻（绝对值，用于恢复时前移 baseTime）
    ULONGLONG pauseStartTick = 0;   // 本次暂停开始的 GetTickCount64（计时显示用，0 = 未暂停）
    long long pausedMsTotal = 0;    // 历史暂停累计毫秒（计时显示用，恢复时累加）

    // ---- 实时预览（来自 WGC 的最新帧，节流刷新）----
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> previewSRV;
    ID3D11Texture2D* previewTex = nullptr;   // SRV 对应纹理（用于失效判断）
    UINT previewW = 0, previewH = 0;

    // ---- 上次截图 ----
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> shotSRV;   // 缩略图
    ImageBGRA lastShot;            // CPU 像素（用于"再次复制到剪贴板"）
    UINT  shotW = 0, shotH = 0;
    std::wstring shotPath;          // 已保存的截图文件路径（空 = 只进了剪贴板）
    bool  shotCopied = false;       // 上次截图是否已复制到剪贴板
    ULONGLONG shotTick = 0;         // GetTickCount64，用于"刚刚"提示

    // ---- 应用图标（导航栏左上角标识，由 main 从 exe 资源生成为 D3D 纹理）----
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> appIconSRV;

    // ---- 统计 ----
    std::atomic<long long> frameCount { 0 };
    long long  lastFrameCount = 0;
    double     capFps = 0.0;
    ULONGLONG  lastFpsTick = 0;

    // ---- 音频状态提示（空 = 正常；两路各自独立，互不影响）----
    std::wstring audioSysInfo;   // 系统声音不可用的原因
    std::wstring audioMicInfo;   // 麦克风不可用的原因

    // ---- UI -> 主循环 的动作请求 ----
    bool wantStartRecord = false;
    bool wantStopRecord  = false;
    bool wantPause       = false;   // 暂停录制（仅 Recording 且未暂停时有效）
    bool wantResume      = false;   // 继续录制（仅已暂停时有效）
    bool wantShot        = false;
    // 长截屏（滚动截图）：与 wantShot 走同一条「隐藏主窗口 → 等新帧 → 框选」流程，
    // 区别只在框选里自动选中「长截屏」动作（见 main.cpp 的 DoShot(bool)）
    bool wantLongShot    = false;
    // 区域截屏翻译（Ctrl+Shift+T 或按钮）：走「隐藏主窗口 -> 等新帧 -> 框选」流程，
    // 框选松手确认后自动执行 OCR + 云端翻译（见 main.cpp 的 DoShot）
    bool wantTranslate   = false;
    bool wantShowWindow  = false;
    bool wantSettingsPage = false;
    bool wantQuit        = false;
    bool wantCaptureRestart = false;  // 画面来源变化，空闲时重启预览捕获
    bool wantCursorRefresh  = false;  // 光标开关变化，实时刷到 WGC 会话
    bool wantMicTest        = false;  // 空闲时打开麦克风做电平试音（5 秒自动停）
    // 录制中把麦克风静音 / 取消静音。悬浮控制条与录屏页按钮都只改这两个请求，
    // 真正的状态在主循环里改（与暂停/停止同一条路，避免两处状态各写一份）
    bool wantMicMuteToggle  = false;
    std::atomic<bool> micMuted { false };   // 当前是否静音（音频线程读）
    // 本次录制是否真的有麦克风轨（录屏页据此决定静音按钮可用性；
    // 与 Recorder 的轨数、g_recMicOk 同源，启动录制时写入）
    std::atomic<bool> audioMicOk { false };
    bool wantCancelCountdown = false; // 取消延时开始的倒计时
    // 空闲时预览一次悬浮控制条（5 秒）。悬浮条只在录制中出现，用户没有录制时
    // 完全看不到它，容易以为功能没生效——录屏页的「预览」按钮置位本标记
    bool wantOverlayPreview = false;
    // ---- 动态 GIF 导出（工作线程跑编码，toast/errPopup/历史由主循环收尾）----
    std::atomic<bool> gifExporting { false };      // 导出进行中（UI 禁用触发按钮、显示进度）
    std::atomic<int>  gifExportPercent { 0 };      // 导出进度 0..100（工作线程写，UI 读）
    std::atomic<bool> gifExportCancel { false };   // 用户点取消时置 true，工作线程轮询
    std::wstring      gifLastPath;                 // 最近成功导出的 GIF 路径（仅主线程读写）
    bool              wantExportGifPick = false;   // 点击「选择 MP4 导出 GIF…」：主循环弹文件框
    std::wstring      wantExportGifSrc;            // 指定源 MP4 导出：UI 填路径，主循环消费后清空
    bool wantApplyUpdate    = false;  // 更新已就绪且用户确认替换：退出主进程，
                                     // 由助手进程完成换文件（Update::Apply 已返回 true）

    // ---- 设置页「测试翻译」的状态文本（仅主线程读写）----
    std::wstring transTestText;         // 空 = 尚未测试过；非空在翻译卡片里直接显示
    bool         transTestOk = false;   // true 显示绿色（测试成功），false 按错误/进行中颜色显示

    // ---- 反馈 ----
    std::string  errPopup;      // 模态错误框（UTF-8）
    std::wstring toast;         // 状态栏提示（UTF-16）
    ULONGLONG    toastTick = 0;

    // ---- 画面来源（运行时）----
    HWND         capWindow = nullptr;  // 窗口捕获选中的窗口（会话内有效，不持久化）
    std::wstring capWindowTitle;       // 选中窗口标题（界面显示用）

    // ---- 延时开始的倒计时 ----
    bool      countdownActive = false;
    ULONGLONG countdownEnd = 0;        // GetTickCount64 到期时刻

    // ---- 电平表（0..100，主循环每 ~50ms 从采集器刷新）----
    std::atomic<int> sysLevel { 0 };
    std::atomic<int> micLevel { 0 };

    // ---- 历史（会话内，最多各 8 条）----
    std::vector<std::wstring> recentShots;
    std::vector<std::wstring> recentRecs;

    RunState State() const
    {
        if (recording) return RunState::Recording;
        if (saving)    return RunState::Saving;
        return RunState::Idle;
    }

    bool IsBusy() const { return recording || saving; }

    void SetToast(const std::wstring& text)
    {
        toast = text;
        toastTick = GetTickCount64();
    }
};

// 历史记录压栈：去重后放最前，超 8 条丢最旧的（只记仍存在的路径由调用方保证）
inline void PushRecent(std::vector<std::wstring>& v, const std::wstring& path)
{
    if (path.empty())
        return;
    for (auto it = v.begin(); it != v.end(); ++it)
    {
        if (*it == path)
        {
            v.erase(it);
            break;
        }
    }
    v.insert(v.begin(), path);
    while (v.size() > 8)
        v.pop_back();
}

// 录制已耗时（秒，扣除全部暂停段）：录屏页/状态栏/托盘三处显示同源
inline long long RecElapsedSec(const AppState& st)
{
    const ULONGLONG now = GetTickCount64();
    long long ms = (long long)(now - st.recordStartTick) - st.pausedMsTotal;
    if (st.paused && st.pauseStartTick != 0)
        ms -= (long long)(now - st.pauseStartTick);
    return ms > 0 ? ms / 1000 : 0;
};
