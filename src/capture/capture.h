#pragma once
// Windows.Graphics.Capture 全屏捕获封装
// 帧到达回调（WGC 工作线程）输出内容尺寸的 BGRA D3D11 纹理副本 + 100ns 系统时间戳
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

// 一台显示器（设备名可持久化，HMONITOR 会话内有效）
struct MonitorInfo
{
    HMONITOR     hmon = nullptr;
    std::wstring device;   // 如 L"\\\\.\\DISPLAY1"（写进 settings.json）
    std::wstring label;    // 界面显示，如 L"DISPLAY1 · 2560×1440（主）"
    bool         primary = false;
};

// 一个可捕获的顶层窗口（HWND 会话内有效，不持久化）
struct WindowInfo
{
    HWND         hwnd = nullptr;
    std::wstring title;
};

// 主显示器排第一。失败返回 false（out 清空）
bool EnumerateMonitors(std::vector<MonitorInfo>& out);
// 按设备名找 HMONITOR；为空或找不到时回退主显示器（一定成功则返回非空）
HMONITOR FindMonitor(const std::wstring& device);
// 列可见顶层窗口（跳过无标题/最小化/本程序主窗口）。失败返回 false
bool EnumerateWindows(std::vector<WindowInfo>& out, HWND exclude);

class ScreenCapture
{
public:
    using FrameFn = std::function<void(ID3D11Texture2D* tex, long long ts100ns)>;

    ~ScreenCapture();

    // 启动指定显示器 / 指定窗口捕获。onFrame 在 WGC 工作线程回调。
    // 纹理由内部持有，回调内不得长期保存指针；需要保留请在回调内自行拷贝。
    // 两个入口互斥，且内部先 Stop 旧会话，调用前无需自行 Stop
    bool StartForMonitor(HMONITOR hmon, ID3D11Device* device, bool includeCursor,
                         FrameFn onFrame, std::wstring& err);
    bool StartForWindow(HWND hwnd, ID3D11Device* device, bool includeCursor,
                        FrameFn onFrame, std::wstring& err);
    void Stop();
    void SetCursorCapture(bool enable);

    bool IsRunning() const { return running_; }
    // 捕获目标被系统关闭（如远控软件切换虚拟屏/物理显示器重枚举触发 item.Closed）：
    // WGC 不会自动恢复这条会话，必须 Stop 后重建
    bool IsItemClosed() const { return itemClosed_.load(); }
    // 距最近一次把有效帧写进 latestTex_ 的毫秒数；尚未写过任何帧时返回 ~0ULL
    ULONGLONG LastFrameAgeMs() const
    {
        const ULONGLONG last = lastFrameTick_.load();
        if (last != 0)
            return GetTickCount64() - last;
        // 尚未收到首帧：返回「会话启动至今」的时长而非无穷大，给冷启动留首帧宽限期，
        // 避免会话刚 Start 几毫秒就被断流看门狗误判为陈旧帧而重启
        const ULONGLONG started = startTickMs_.load();
        return started == 0 ? 0 : (GetTickCount64() - started);
    }
    // 最近一次启动的捕获源在虚拟屏坐标系里的矩形（显示器 = 监视器矩形；
    // 窗口 = 窗口可见矩形）。框选遮罩按它摆放冻结帧：多屏时主显示器未必是
    // 帧的来源，硬套主显示器矩形会让底图与选区整体错位。
    // 取不到时返回 false
    bool SourceRect(RECT& out) const
    {
        if (!hasSourceRect_)
            return false;
        out = sourceRect_;
        return true;
    }
    // 取最新帧快照（锁内拷贝 ComPtr，线程安全）
    void GetLatestFrame(Microsoft::WRL::ComPtr<ID3D11Texture2D>& outTex,
                        UINT& outW, UINT& outH);

private:
    void OnFrameArrived(
        const winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool& sender,
        const winrt::Windows::Foundation::IInspectable&);

    std::mutex mutex_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> latestTex_;   // 内容尺寸的帧副本（稳定复用）
    UINT latestW_ = 0, latestH_ = 0;
    FrameFn onFrame_;

    // 会话配置：StartForMonitor/StartForWindow 统一汇总到 StartWithItem
    bool StartWithItem(const winrt::Windows::Graphics::Capture::GraphicsCaptureItem& item,
                       ID3D11Device* device, bool includeCursor, FrameFn onFrame,
                       const wchar_t* srcDesc, std::wstring& err,
                       const RECT* srcRect = nullptr);

    ID3D11Device* device_ = nullptr;          // 外部持有，不 AddRef
    RECT sourceRect_{};
    bool hasSourceRect_ = false;              // sourceRect_ 是否有效（见 SourceRect）
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem item_{ nullptr };
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool framePool_{ nullptr };
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::FrameArrived_revoker frameRevoker_;
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem::Closed_revoker itemClosedRevoker_;
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession session_{ nullptr };
    std::atomic<ULONGLONG> lastFrameTick_{ 0 };
    std::atomic<ULONGLONG> startTickMs_{ 0 };
    std::atomic<bool> itemClosed_{ false };
    bool running_ = false;
    bool firstFrameLogged_ = false;   // 仅记录首帧日志，避免刷屏
};
