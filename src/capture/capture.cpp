#include "capture.h"
#include "core/log.h"
#include <dxgi1_2.h>
#include <dwmapi.h>
#include <algorithm>
#include <atomic>
#include <cwchar>
#include <cstdio>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

using namespace winrt;
using namespace winrt::Windows::Graphics::Capture;
using namespace winrt::Windows::Graphics::DirectX;
using namespace winrt::Windows::Graphics::DirectX::Direct3D11;

// SDK interop 头中的 C++ 命名空间接口（非 winrt projection）
namespace dx3dinterop = ::Windows::Graphics::DirectX::Direct3D11;

ScreenCapture::~ScreenCapture()
{
    Stop();
}

bool ScreenCapture::StartForMonitor(HMONITOR hmon, ID3D11Device* device, bool includeCursor,
                                    FrameFn onFrame, std::wstring& err)
{
    if (!hmon)
        hmon = MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    // 记下来源显示器矩形：框选遮罩要把冻结帧摆到正确的位置上（多屏下主显示器
    // 未必是帧的来源，硬套主显示器矩形会让底图与选区整体错位）
    MONITORINFO mi{ sizeof(mi) };
    RECT srcRect{};
    const bool haveRect = GetMonitorInfoW(hmon, &mi) != FALSE;
    if (haveRect)
        srcRect = mi.rcMonitor;
    try
    {
        auto interop = get_activation_factory<GraphicsCaptureItem,
                                              IGraphicsCaptureItemInterop>();
        com_ptr<::IInspectable> itemInspectable;
        check_hresult(interop->CreateForMonitor(
            hmon, guid_of<GraphicsCaptureItem>(), itemInspectable.put_void()));
        auto item = itemInspectable.as<GraphicsCaptureItem>();
        return StartWithItem(item, device, includeCursor, std::move(onFrame), L"显示器", err,
                             haveRect ? &srcRect : nullptr);
    }
    catch (hresult_error const& e)
    {
        err = std::wstring(L"WGC 捕获启动失败: ") + std::wstring(e.message().c_str());
        LOG_ERR(L"%s (hr=0x%08lX)", err.c_str(), (unsigned long)e.code().value);
        Stop();
        return false;
    }
    catch (...)
    {
        err = L"WGC 捕获启动失败: 未知错误";
        LOG_ERR(L"%s", err.c_str());
        Stop();
        return false;
    }
}

bool ScreenCapture::StartForWindow(HWND hwnd, ID3D11Device* device, bool includeCursor,
                                   FrameFn onFrame, std::wstring& err)
{
    if (!IsWindow(hwnd))
    {
        err = L"所选窗口已关闭，请重新选择";
        LOG_ERR(L"WGC 窗口捕获: %s", err.c_str());
        return false;
    }
    try
    {
        auto interop = get_activation_factory<GraphicsCaptureItem,
                                              IGraphicsCaptureItemInterop>();
        com_ptr<::IInspectable> itemInspectable;
        check_hresult(interop->CreateForWindow(
            hwnd, guid_of<GraphicsCaptureItem>(), itemInspectable.put_void()));
        auto item = itemInspectable.as<GraphicsCaptureItem>();
        wchar_t title[128] = {};
        GetWindowTextW(hwnd, title, 128);
        std::wstring desc = std::wstring(L"窗口「") + title + L"」";
        // 窗口来源同样记录一份矩形（用 DWM 可见边界，回退 GetWindowRect）：
        // 框选遮罩据此把冻结帧摆到窗口在屏幕上的实际位置，避免被拉伸铺满主显示器
        RECT srcRect{};
        bool haveRect = GetWindowRect(hwnd, &srcRect) != FALSE;
        {
            RECT ext{};
            if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS,
                                               &ext, sizeof(ext))))
            {
                srcRect = ext;
                haveRect = true;
            }
        }
        return StartWithItem(item, device, includeCursor, std::move(onFrame), desc.c_str(), err,
                             haveRect ? &srcRect : nullptr);
    }
    catch (hresult_error const& e)
    {
        err = std::wstring(L"WGC 窗口捕获启动失败: ") + std::wstring(e.message().c_str());
        LOG_ERR(L"%s (hr=0x%08lX)", err.c_str(), (unsigned long)e.code().value);
        Stop();
        return false;
    }
    catch (...)
    {
        err = L"WGC 窗口捕获启动失败: 未知错误";
        LOG_ERR(L"%s", err.c_str());
        Stop();
        return false;
    }
}

bool ScreenCapture::StartWithItem(const GraphicsCaptureItem& item, ID3D11Device* device,
                                  bool includeCursor, FrameFn onFrame,
                                  const wchar_t* srcDesc, std::wstring& err,
                                  const RECT* srcRect)
{
    Stop();   // 与之前的会话互斥，调用方无需先 Stop
    try
    {
        device_ = device;
        onFrame_ = std::move(onFrame);
        item_ = item;
        hasSourceRect_ = (srcRect != nullptr);
        if (srcRect)
            sourceRect_ = *srcRect;

        // ID3D11Device -> IDirect3DDevice（WGC 需要）
        com_ptr<IDXGIDevice> dxgiDevice;
        check_hresult(device_->QueryInterface(guid_of<IDXGIDevice>(), dxgiDevice.put_void()));
        com_ptr<::IInspectable> d3dInspectable;
        check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgiDevice.get(),
                                                          d3dInspectable.put()));
        auto d3dDeviceForWgc = d3dInspectable.as<IDirect3DDevice>();

        framePool_ = Direct3D11CaptureFramePool::CreateFreeThreaded(
            d3dDeviceForWgc, DirectXPixelFormat::B8G8R8A8UIntNormalized,
            2, item_.Size());
        itemClosed_.store(false);
        lastFrameTick_.store(0);
        startTickMs_.store(GetTickCount64());
        firstFrameLogged_ = false;   // 每条新会话各自记录首帧，便于事后判断断流时间点
        frameRevoker_ = framePool_.FrameArrived(auto_revoke,
            { this, &ScreenCapture::OnFrameArrived });
        // 显示器拓扑变化（远控软件虚拟屏插拔、物理屏断连重枚举等）时系统会关闭 item。
        // 只置原子标志并记日志：Closed 回调可能与 Close()/Stop() 同栈触发，
        // 在回调里反向调用 Close 会死锁。会话是否关闭由主循环/截图前检查后再重建。
        itemClosedRevoker_ = item_.Closed(auto_revoke,
            [this](const GraphicsCaptureItem&, const winrt::Windows::Foundation::IInspectable&)
            {
                itemClosed_.store(true);
                LOG_WARN(L"WGC 捕获目标已关闭(item.Closed)，等待重建会话");
            });
        session_ = framePool_.CreateCaptureSession(item_);

        // 鼠标光标捕获（低版本 API 缺失时静默降级）
        try { session_.IsCursorCaptureEnabled(includeCursor); } catch (...) {}

        // 黄边框：裸 exe 无包身份时设置会抛异常，静默降级（保留黄框）
        try { session_.IsBorderRequired(false); } catch (...) {}

        session_.StartCapture();
        running_ = true;
        LOG_INFO(L"WGC 捕获已启动: %ls %ux%u, 光标=%d", srcDesc ? srcDesc : L"",
                 item_.Size().Width, item_.Size().Height, includeCursor ? 1 : 0);
        return true;
    }
    catch (hresult_error const& e)
    {
        err = std::wstring(L"WGC 捕获启动失败: ") + std::wstring(e.message().c_str());
        LOG_ERR(L"%s (hr=0x%08lX)", err.c_str(), (unsigned long)e.code().value);
        Stop();
        return false;
    }
    catch (...)
    {
        err = L"WGC 捕获启动失败: 未知错误";
        LOG_ERR(L"%s", err.c_str());
        Stop();
        return false;
    }
}

void ScreenCapture::Stop()
{
    if (running_)
        LOG_INFO(L"WGC 捕获停止");
    // 先撤销帧回调，再关闭会话，避免 Stop 后仍访问已释放对象
    frameRevoker_.revoke();
    itemClosedRevoker_.revoke();
    if (session_) { try { session_.Close(); } catch (...) {} session_ = nullptr; }
    if (framePool_) { try { framePool_.Close(); } catch (...) {} framePool_ = nullptr; }
    item_ = nullptr;
    // 来源矩形随之失效：下次 Start 会重新填。不清的话 Stop 之后仍能取到上一次的
    // 矩形，截图/区域录制会按一个已经不存在的来源摆放冻结帧
    hasSourceRect_ = false;
    std::lock_guard<std::mutex> lock(mutex_);
    latestTex_.Reset();
    latestW_ = latestH_ = 0;
    running_ = false;
    lastFrameTick_.store(0);
    startTickMs_.store(0);
}

void ScreenCapture::SetCursorCapture(bool enable)
{
    if (session_)
    {
        try
        {
            session_.IsCursorCaptureEnabled(enable);
            LOG_INFO(L"光标捕获已%s", enable ? L"开启" : L"关闭");
        }
        catch (...) {}
    }
}

void ScreenCapture::GetLatestFrame(Microsoft::WRL::ComPtr<ID3D11Texture2D>& outTex,
                                   UINT& outW, UINT& outH)
{
    std::lock_guard<std::mutex> lock(mutex_);
    outTex = latestTex_;
    outW = latestW_;
    outH = latestH_;
}

// ---------------------------------------------------------------------------
// 显示器 / 窗口枚举（画面来源选择器用）
// ---------------------------------------------------------------------------
namespace {

BOOL CALLBACK MonitorEnumProc(HMONITOR hmon, HDC, LPRECT, LPARAM lParam)
{
    auto* out = (std::vector<MonitorInfo>*)lParam;
    MONITORINFOEXW mi{ sizeof(mi) };
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hmon, &mi))
        return TRUE;
    MonitorInfo info;
    info.hmon = hmon;
    info.device = mi.szDevice;
    const int w = mi.rcMonitor.right - mi.rcMonitor.left;
    const int h = mi.rcMonitor.bottom - mi.rcMonitor.top;
    wchar_t label[128] = {};
    const bool primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
    swprintf_s(label, L"%ls · %dx%d%s", mi.szDevice, w, h, primary ? L"（主）" : L"");
    info.label = label;
    info.primary = primary;
    out->push_back(std::move(info));
    return TRUE;
}

struct WinEnumCtx
{
    std::vector<WindowInfo>* out;
    HWND exclude;
};

BOOL CALLBACK WindowEnumProc(HWND hwnd, LPARAM lParam)
{
    auto* ctx = (WinEnumCtx*)lParam;
    if (hwnd == ctx->exclude || !IsWindowVisible(hwnd) || IsIconic(hwnd))
        return TRUE;
    // 本进程自己的辅助窗口（贴图窗、识别结果窗等）：选进画面来源后
    // CreateForWindow 要么失败、要么永远不出帧（它自己就在被拍），直接排除
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId())
        return TRUE;
    // DWM cloaked：UWP 后台窗口、其他虚拟桌面的窗口，肉眼不可见也拍不到内容
    BOOL cloaked = FALSE;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
        cloaked)
        return TRUE;
    RECT rc{};
    if (!GetWindowRect(hwnd, &rc) || rc.right - rc.left <= 0 || rc.bottom - rc.top <= 0)
        return TRUE;
    wchar_t title[256] = {};
    if (GetWindowTextW(hwnd, title, 256) <= 0 || title[0] == L'\0')
        return TRUE;
    WindowInfo info;
    info.hwnd = hwnd;
    info.title = title;
    ctx->out->push_back(std::move(info));
    return TRUE;
}

}   // namespace

bool EnumerateMonitors(std::vector<MonitorInfo>& out)
{
    out.clear();
    if (!EnumDisplayMonitors(nullptr, nullptr, MonitorEnumProc, (LPARAM)&out) || out.empty())
    {
        LOG_ERR(L"枚举显示器失败");
        return false;
    }
    // 主显示器排第一（选择器第 0 项语义稳定）
    for (size_t i = 0; i < out.size(); ++i)
    {
        if (out[i].primary && i != 0)
        {
            std::swap(out[0], out[i]);
            break;
        }
    }
    return true;
}

HMONITOR FindMonitor(const std::wstring& device)
{
    HMONITOR primary = MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    if (device.empty())
        return primary;
    std::vector<MonitorInfo> mons;
    if (!EnumerateMonitors(mons))
        return primary;
    for (const MonitorInfo& m : mons)
    {
        if (m.device == device)
            return m.hmon;
    }
    LOG_WARN(L"保存的显示器 %ls 已不存在，回退主显示器", device.c_str());
    return primary;
}

bool EnumerateWindows(std::vector<WindowInfo>& out, HWND exclude)
{
    out.clear();
    WinEnumCtx ctx{ &out, exclude };
    if (!EnumWindows(WindowEnumProc, (LPARAM)&ctx))
    {
        LOG_ERR(L"枚举窗口失败");
        return false;
    }
    // EnumWindows 按 Z 序返回，界面里表现为顺序随机。按标题排序让列表可预期；
    // 标题可能完全相同（同一应用的多个窗口），故再按句柄兜底保证全序
    std::sort(out.begin(), out.end(), [](const WindowInfo& a, const WindowInfo& b) {
        const int c = _wcsicmp(a.title.c_str(), b.title.c_str());
        if (c != 0)
            return c < 0;
        return (UINT_PTR)a.hwnd < (UINT_PTR)b.hwnd;
    });
    return true;
}

void ScreenCapture::OnFrameArrived(const Direct3D11CaptureFramePool& sender,
                                   const winrt::Windows::Foundation::IInspectable&)
{
    Direct3D11CaptureFrame frame = sender.TryGetNextFrame();
    if (!frame)
        return;

    try
    {
        auto access = frame.Surface().as<dx3dinterop::IDirect3DDxgiInterfaceAccess>();
        com_ptr<ID3D11Texture2D> srcTex;
        check_hresult(access->GetInterface(guid_of<ID3D11Texture2D>(), srcTex.put_void()));

        // 帧纹理可能大于内容区（对齐填充），纹理尺寸 - ContentSize = 双侧留边
        D3D11_TEXTURE2D_DESC srcDesc = {};
        srcTex->GetDesc(&srcDesc);
        const UINT contentW = static_cast<UINT>(frame.ContentSize().Width);
        const UINT contentH = static_cast<UINT>(frame.ContentSize().Height);
        if (contentW == 0 || contentH == 0)
            return;
        if (contentW > srcDesc.Width || contentH > srcDesc.Height)
        {
            // 内容区比帧池纹理还大：捕获目标变大了（窗口最大化、切到更高分辨率、
            // 旋转屏幕），而帧池仍按创建时的尺寸分配。WGC 不会自动扩容，继续走
            // 下去只会「每帧都被丢弃」——预览冻结、录制静默断流且不触发
            // Recorder 的尺寸守卫（latestTex_ 保持旧尺寸），用户拿到一段卡死的视频。
            // 这里按新尺寸重建帧池，让尺寸变化照常经由 latestTex_ 走到录制层。
            LOG_WARN(L"捕获内容区(%ux%u)超过帧池纹理(%ux%u), 按新尺寸重建帧池",
                     contentW, contentH, srcDesc.Width, srcDesc.Height);
            try
            {
                if (!framePool_ || !device_)
                    return;
                com_ptr<IDXGIDevice> dxgiDevice;
                com_ptr<::IInspectable> d3dInspectable;
                check_hresult(device_->QueryInterface(guid_of<IDXGIDevice>(),
                                                      dxgiDevice.put_void()));
                check_hresult(CreateDirect3D11DeviceFromDXGIDevice(
                    dxgiDevice.get(), d3dInspectable.put()));
                auto d3dDeviceForWgc = d3dInspectable.as<IDirect3DDevice>();
                framePool_.Recreate(d3dDeviceForWgc,
                                    DirectXPixelFormat::B8G8R8A8UIntNormalized,
                                    2, item_.Size());
                LOG_INFO(L"帧池已重建: %ux%u", item_.Size().Width, item_.Size().Height);
            }
            catch (hresult_error const& e)
            {
                LOG_ERR(L"帧池重建失败(hr=0x%08lX), 本帧丢弃",
                        (unsigned long)e.code().value);
            }
            catch (...)
            {
                LOG_ERR(L"帧池重建失败(未知错误), 本帧丢弃");
            }
            return;   // 本帧仍是旧尺寸内容，丢弃；重建后下一帧正常
        }
        const UINT offsetX = (srcDesc.Width - contentW) / 2;
        const UINT offsetY = (srcDesc.Height - contentH) / 2;

        Microsoft::WRL::ComPtr<ID3D11Texture2D> newTex;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!latestTex_ || contentW != latestW_ || contentH != latestH_)
            {
                // 画面源尺寸变化（切分辨率 / 插拔显示器 / 旋转屏幕）：
                // 正在进行的录制会因编码器尺寸不再匹配而被中止，必须留痕便于事后定位
                if (latestW_ != 0 && (contentW != latestW_ || contentH != latestH_))
                    LOG_WARN(L"画面源尺寸变化: %ux%u -> %ux%u（录制中的文件将被中止）",
                             latestW_, latestH_, contentW, contentH);

                D3D11_TEXTURE2D_DESC desc = srcDesc;
                desc.Width = contentW;
                desc.Height = contentH;
                // RENDER_TARGET: 部分 MF 硬件编码 MFT 要求输入纹理可作渲染目标
                desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
                desc.MiscFlags = 0;
                desc.CPUAccessFlags = 0;

                Microsoft::WRL::ComPtr<ID3D11Texture2D> created;
                if (FAILED(device_->CreateTexture2D(&desc, nullptr, created.GetAddressOf())))
                {
                    LOG_ERR(L"创建帧纹理副本失败 (%ux%u)", contentW, contentH);
                    return;
                }
                latestTex_ = created;
                latestW_ = contentW;
                latestH_ = contentH;
            }
            newTex = latestTex_;
        }

        // 拷贝内容区（GPU-GPU blit，极低成本）。latestTex_ 重建只发生在本回调线程，
        // 因此锁外使用 newTex 安全
        D3D11_BOX srcBox;
        srcBox.left = offsetX;
        srcBox.top = offsetY;
        srcBox.front = 0;
        srcBox.right = offsetX + contentW;
        srcBox.bottom = offsetY + contentH;
        srcBox.back = 1;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
        device_->GetImmediateContext(ctx.GetAddressOf());
        ctx->CopySubresourceRegion(newTex.Get(), 0, 0, 0, 0,
                                   srcTex.get(), 0, &srcBox);
        lastFrameTick_.store(GetTickCount64());

        long long ts = frame.SystemRelativeTime().count(); // 已是 100ns 单位（QPC 基准）
        if (!firstFrameLogged_)
        {
            firstFrameLogged_ = true;
            LOG_INFO(L"收到首帧: 内容区 %ux%u", contentW, contentH);
        }
        if (onFrame_)
            onFrame_(newTex.Get(), ts);
    }
    catch (...)
    {
        // 单帧异常不终止会话
        static std::atomic<int> logCount{ 0 };
        if (logCount.fetch_add(1) < 3)
            LOG_ERR(L"帧处理发生异常(第 %d 次)", logCount.load());
    }
}
