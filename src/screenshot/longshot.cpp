#include "screenshot/longshot.h"
#include "screenshot/longshot_stitch.h"
#include "capture/capture.h"
#include "core/log.h"

#include <imm.h>
#include <wrl/client.h>
#include <algorithm>
#include <functional>
#include <cstdio>
#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace
{

// ---------------------------------------------------------------------------
// 常量（尺寸/字号按 96dpi 书写，运行时按 dpi 缩放）
// ---------------------------------------------------------------------------
const wchar_t kLsClass[] = L"CaptureLongShotClass";
const wchar_t kLsFont[]  = L"Microsoft YaHei";

constexpr int kWinW96    = 470;
constexpr int kWinH96    = 136;
constexpr int kPad96     = 14;
constexpr int kBtnH96    = 30;
constexpr int kBtnGap96  = 8;
constexpr int kFontPx96  = 14;
constexpr int kSmallPx96 = 12;

constexpr COLORREF kBg     = RGB(24, 27, 34);
constexpr COLORREF kFg     = RGB(240, 242, 246);
constexpr COLORREF kAccent = RGB(52, 102, 252);

// 控件 ID
constexpr int kIdDone   = 101;
constexpr int kIdMode   = 102;
constexpr int kIdCancel = 103;

// 时序（毫秒）
//
// 不用「帧序号多久没变」来判静止：WGC 在画面内容不变时也会持续送帧
// （实测静态桌面下帧序号一直在涨），那样每次都要撞满超时——80 次滚动就是
// 80 × 1.2s ≈ 100 秒。改为「连续两次抓到的像素完全一致」才算静止：
// 内容驱动，与送帧节奏无关，通常 150~350ms 就能确认。
constexpr ULONGLONG kSettlePollMs    = 30;    // 静止检测的轮询间隔
constexpr ULONGLONG kSettleTimeoutMs = 900;   // 发完滚轮最多等多久
constexpr ULONGLONG kStepGapMs       = 40;    // 两次滚动之间的间隔
constexpr ULONGLONG kFirstFrameMs    = 4000;  // 等首帧的超时
constexpr int       kIdlePollMs      = 25;    // 空闲轮询间隔
// 自动滚动的目标位移 = 视口高度 × 该比例。留出足够重叠余量：
// 太小则滚动次数爆炸（一格滚轮只有 3 行，覆盖 3000 行要滚上千次），
// 太大则两帧重叠不足、位移检测会失败
constexpr double    kTargetShiftRatio = 0.72;
constexpr int       kMaxNotches       = 60;
// 发现滚过头后，最多逐格回退多少次去找回基准帧。
// 上限存在的意义：页面若在播放动画/视频，永远对不上，必须能停下来切手动
constexpr int       kMaxBackSteps     = 80;
// 连续多少次「滚了但画面没动」判定自动模式失败
constexpr int       kNoMoveStrikes   = 3;

bool g_fellBackToManual = false;

// ---------------------------------------------------------------------------
// 进度窗口状态
// ---------------------------------------------------------------------------
struct LsCtx
{
    HWND      hwnd   = nullptr;
    HINSTANCE hinst  = nullptr;
    HFONT     font   = nullptr;
    HFONT     fontSm = nullptr;
    HWND      lblStatus = nullptr;
    HWND      lblSize   = nullptr;
    HWND      btnDone   = nullptr;
    HWND      btnMode   = nullptr;
    HWND      btnCancel = nullptr;

    bool done     = false;
    bool canceled = false;
    bool manual   = false;    // 是否手动滚动（用户切的，或自动失败后自动切的）

    std::wstring lastStatus;  // 避免每 tick 都 SetWindowText
    std::wstring lastSize;
};

LsCtx* g_ls = nullptr;

void SetLabel(HWND h, std::wstring& cache, const std::wstring& text)
{
    if (cache == text)
        return;
    cache = text;
    if (h)
        SetWindowTextW(h, text.c_str());
}

// ---------------------------------------------------------------------------
// 滚轮注入
// ---------------------------------------------------------------------------
void SendWheel(int notches, bool down)
{
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = MOUSEEVENTF_WHEEL;
    // 向下滚 = 负 delta（Windows 约定），每格 WHEEL_DELTA(120)
    in.mi.mouseData = (DWORD)((LONG)WHEEL_DELTA * (down ? -notches : notches));
    if (SendInput(1, &in, sizeof(INPUT)) != 1)
        LOG_WARN(L"长截屏: 滚轮注入失败 (err=%lu)", GetLastError());
}

// 把光标放到 pt 并把该点下的顶层窗口提到前台（滚轮只发给光标下的窗口）
bool PointAtTarget(POINT pt)
{
    if (!SetCursorPos(pt.x, pt.y))
    {
        LOG_WARN(L"长截屏: SetCursorPos(%ld,%ld) 失败 (err=%lu)", pt.x, pt.y, GetLastError());
        return false;
    }
    POINT cur{};
    if (!GetCursorPos(&cur) || cur.x != pt.x || cur.y != pt.y)
    {
        LOG_WARN(L"长截屏: 光标未到达目标点（请求 %ld,%ld 实际 %ld,%ld）",
                 pt.x, pt.y, cur.x, cur.y);
        return false;
    }
    HWND h = WindowFromPoint(pt);
    if (!h)
    {
        LOG_WARN(L"长截屏: 目标点 (%ld,%ld) 下没有窗口", pt.x, pt.y);
        return false;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid == GetCurrentProcessId())
    {
        LOG_WARN(L"长截屏: 目标点 (%ld,%ld) 落在本进程窗口上", pt.x, pt.y);
        return false;   // 落到我们自己的进度窗上了，不滚
    }
    HWND root = GetAncestor(h, GA_ROOT);
    if (root && IsWindow(root) && GetForegroundWindow() != root)
    {
        // 失败（前台锁）也无所谓：滚轮仍然发给光标下的窗口
        SetForegroundWindow(root);
    }
    return true;
}

// ---------------------------------------------------------------------------
// 选区裁剪
// ---------------------------------------------------------------------------
// 把屏幕矩形换算成捕获帧里的像素矩形（帧尺寸可能与显示器逻辑尺寸不一致）
RECT CropRectInFrame(const RECT& mon, const RECT& region, UINT frameW, UINT frameH)
{
    const int monW = (int)(mon.right - mon.left);
    const int monH = (int)(mon.bottom - mon.top);
    if (monW <= 0 || monH <= 0)
        return RECT{ 0, 0, (LONG)frameW, (LONG)frameH };
    const double sx = (double)frameW / (double)monW;
    const double sy = (double)frameH / (double)monH;
    RECT r{};
    r.left   = (LONG)((double)(region.left   - mon.left) * sx + 0.5);
    r.top    = (LONG)((double)(region.top    - mon.top)  * sy + 0.5);
    r.right  = (LONG)((double)(region.right  - mon.left) * sx + 0.5);
    r.bottom = (LONG)((double)(region.bottom - mon.top)  * sy + 0.5);
    // windows.h 的 max/min 是宏，会吃掉 std::max 的模板实参，必须加括号
    r.left   = (std::max)(0L, (std::min)(r.left,   (LONG)frameW));
    r.top    = (std::max)(0L, (std::min)(r.top,    (LONG)frameH));
    r.right  = (std::max)(r.left, (std::min)(r.right,  (LONG)frameW));
    r.bottom = (std::max)(r.top,  (std::min)(r.bottom, (LONG)frameH));
    return r;
}

// ---------------------------------------------------------------------------
// 窗口过程
// ---------------------------------------------------------------------------
LRESULT CALLBACK LsProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    LsCtx* c = g_ls;

    switch (msg)
    {
    case WM_COMMAND:
        if (!c)
            break;
        switch (LOWORD(wParam))
        {
        case kIdDone:
            c->done = true;
            return 0;
        case kIdCancel:
            c->canceled = true;
            c->done = true;
            return 0;
        case kIdMode:
            c->manual = !c->manual;
            LOG_INFO(L"长截屏: 用户切换为%s模式", c->manual ? L"手动" : L"自动");
            return 0;
        default:
            break;
        }
        break;

    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN:
    {
        // 深色底上的文字：静态控件默认用系统色，会把字画成黑底黑字
        HDC dc = (HDC)wParam;
        SetTextColor(dc, kFg);
        SetBkColor(dc, kBg);
        static HBRUSH br = CreateSolidBrush(kBg);
        return (LRESULT)br;
    }

    case WM_ERASEBKGND:
        return 1;   // WM_PAINT 全量自绘，不擦背景避免闪烁

    case WM_PAINT:
    {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hWnd, &ps);
        RECT rc{};
        GetClientRect(hWnd, &rc);
        HBRUSH br = CreateSolidBrush(kBg);
        FillRect(dc, &rc, br);
        DeleteObject(br);
        // 顶部一条强调色，避免整块黑框看起来像卡死
        RECT bar = rc;
        bar.bottom = bar.top + 3;
        HBRUSH ac = CreateSolidBrush(kAccent);
        FillRect(dc, &bar, ac);
        DeleteObject(ac);
        EndPaint(hWnd, &ps);
        return 0;
    }

    case WM_IME_SETCONTEXT:
    case WM_IME_NOTIFY:
    case WM_IME_STARTCOMPOSITION:
    case WM_IME_COMPOSITION:
    case WM_IME_ENDCOMPOSITION:
        return 0;   // 不输入文字：吞掉 IME，避免第三方输入法在 TSF 侧崩溃

    case WM_CLOSE:
        // 关闭 = 完成（用户想丢弃时会点「取消」或按 Esc）
        if (c)
            c->done = true;
        return 0;

    case WM_DESTROY:
        // 模态子窗口绝不能 PostQuitMessage（会连带结束主程序），
        // 由调用方按 done/canceled 收尾
        if (c && !c->done)
        {
            c->canceled = true;
            c->done = true;
        }
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

// ---------------------------------------------------------------------------
// 进度窗口创建 / 销毁
// ---------------------------------------------------------------------------
bool CreateProgressWindow(LsCtx& c, const RECT& region, const RECT& mon, int dpi)
{
    WNDCLASSEXW wc{ sizeof(wc) };
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = LsProc;
    wc.hInstance     = c.hinst;
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;   // 自绘
    wc.lpszClassName = kLsClass;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    {
        LOG_ERR(L"长截屏: 注册窗口类失败 (err=%lu)", GetLastError());
        return false;
    }

    const int w = MulDiv(kWinW96, dpi, 96);
    const int h = MulDiv(kWinH96, dpi, 96);

    // 尽量放在选区外面：下方优先，其次上方，最后退回选区顶部
    // （即使压在选区内也不会进结果图——窗口设置了 WDA_EXCLUDEFROMCAPTURE）
    int x = region.left;
    int y = region.bottom + MulDiv(12, dpi, 96);
    if (y + h > mon.bottom - 8)
    {
        const int above = region.top - h - MulDiv(12, dpi, 96);
        y = (above >= mon.top + 8) ? above : region.top + MulDiv(8, dpi, 96);
    }
    const int maxX = mon.right - w - 8;
    const int minX = mon.left + 8;
    if (x > maxX) x = maxX;
    if (x < minX) x = minX;

    c.hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kLsClass, L"长截屏",
                             WS_POPUP, x, y, w, h, nullptr, nullptr, c.hinst, nullptr);
    if (!c.hwnd)
    {
        LOG_ERR(L"长截屏: 创建进度窗口失败 (err=%lu)", GetLastError());
        return false;
    }

    // 排除出捕获：进度窗压在选区上时也不会被拍进长图
    // （Win10 2004+ 才有 WDA_EXCLUDEFROMCAPTURE，旧系统静默降级为位置避让）
#ifdef WDA_EXCLUDEFROMCAPTURE
    if (!SetWindowDisplayAffinity(c.hwnd, WDA_EXCLUDEFROMCAPTURE))
        LOG_WARN(L"长截屏: 进度窗口排除捕获失败 (err=%lu)，仅靠位置避让", GetLastError());
#endif

    const int pad    = MulDiv(kPad96, dpi, 96);
    const int btnH   = MulDiv(kBtnH96, dpi, 96);
    const int gap    = MulDiv(kBtnGap96, dpi, 96);
    const int fontPx = -MulDiv(kFontPx96, dpi, 96);
    const int smPx   = -MulDiv(kSmallPx96, dpi, 96);

    c.font = CreateFontW(fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                         DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                         CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, kLsFont);
    c.fontSm = CreateFontW(smPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                           CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, kLsFont);

    const int textW = w - pad * 2;
    c.lblStatus = CreateWindowExW(0, L"STATIC", L"长截屏：正在准备…",
                                  WS_CHILD | WS_VISIBLE | SS_LEFT,
                                  pad, pad, textW, MulDiv(20, dpi, 96),
                                  c.hwnd, nullptr, c.hinst, nullptr);
    c.lblSize = CreateWindowExW(0, L"STATIC", L"",
                                WS_CHILD | WS_VISIBLE | SS_LEFT,
                                pad, pad + MulDiv(22, dpi, 96), textW, MulDiv(18, dpi, 96),
                                c.hwnd, nullptr, c.hinst, nullptr);

    const int btnY = h - pad - btnH;
    int bx = pad;
    const int wDone   = MulDiv(84, dpi, 96);
    const int wMode   = MulDiv(110, dpi, 96);
    const int wCancel = MulDiv(72, dpi, 96);
    c.btnDone = CreateWindowExW(0, L"BUTTON", L"完成",
                                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                bx, btnY, wDone, btnH, c.hwnd, (HMENU)(INT_PTR)kIdDone, c.hinst, nullptr);
    bx += wDone + gap;
    c.btnMode = CreateWindowExW(0, L"BUTTON", L"改为手动滚动",
                                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                bx, btnY, wMode, btnH, c.hwnd, (HMENU)(INT_PTR)kIdMode, c.hinst, nullptr);
    bx += wMode + gap;
    c.btnCancel = CreateWindowExW(0, L"BUTTON", L"取消",
                                  WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                  bx, btnY, wCancel, btnH, c.hwnd, (HMENU)(INT_PTR)kIdCancel, c.hinst, nullptr);

    for (HWND h2 : { c.lblStatus, c.lblSize, c.btnDone, c.btnMode, c.btnCancel })
    {
        if (h2)
            SendMessageW(h2, WM_SETFONT, (WPARAM)((h2 == c.lblSize) ? c.fontSm : c.font), TRUE);
    }

    // 不建 IME 组字窗口（与框选遮罩/标注窗口同规约）
    ImmAssociateContext(c.hwnd, nullptr);
    ShowWindow(c.hwnd, SW_SHOW);
    UpdateWindow(c.hwnd);
    return true;
}

void DestroyProgressWindow(LsCtx& c)
{
    if (c.hwnd)
    {
        DestroyWindow(c.hwnd);
        c.hwnd = nullptr;
    }
    if (c.font)   { DeleteObject(c.font);   c.font = nullptr; }
    if (c.fontSm) { DeleteObject(c.fontSm); c.fontSm = nullptr; }
}

// ---------------------------------------------------------------------------
// 帧获取
// ---------------------------------------------------------------------------
// 取最新帧并裁出选区；返回 false = 没有可用帧
bool GrabRegion(ScreenCapture& cap, const RECT& mon, const RECT& region, ImageBGRA& out)
{
    ImageBGRA frame;
    if (!GrabLatestFrame(cap, frame))
        return false;
    const RECT crop = CropRectInFrame(mon, region, frame.w, frame.h);
    if (crop.right - crop.left < 2 || crop.bottom - crop.top < 2)
        return false;
    return CropImage(frame, crop, out);
}

// 派发排队消息。
// WM_QUIT 必须原样放行（返回 false 让调用方收尾），绝不能吞掉。
// WM_HOTKEY 直接丢弃：模态期间再按热键会重入截图流程，而主窗口此时是隐藏的。
// 其余消息照常派发（主窗口隐藏时它们很少，丢掉反而会漏掉托盘/DWM 的必需处理）
bool PumpMessages()
{
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
    {
        if (msg.message == WM_QUIT)
        {
            PostQuitMessage((int)msg.wParam);
            return false;
        }
        if (msg.message == WM_HOTKEY)
            continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return true;
}

}   // namespace

bool LongShotFellBackToManual()
{
    return g_fellBackToManual;
}

// ---------------------------------------------------------------------------
// 主流程
// ---------------------------------------------------------------------------
bool RunLongShot(HINSTANCE hinst, ID3D11Device* device, const ImageBGRA& firstViewport,
                 const RECT& regionScreen, const LongShotOptions& opts,
                 ImageBGRA& out, std::wstring& err)
{
    g_fellBackToManual = false;
    err.clear();
    out.Clear();

    if (!device)
    {
        err = L"长截屏: 缺少图形设备";
        return false;
    }

    RECT region = regionScreen;
    if (region.right - region.left < 2 || region.bottom - region.top < 2)
    {
        err = L"选区太小，无法长截屏";
        return false;
    }

    // 选区必须落在单台显示器内：捕获会话是「一台显示器」，跨屏选区无法一次拍全。
    // 夹到包含选区中心的那台显示器，并如实告知
    POINT center{ (region.left + region.right) / 2, (region.top + region.bottom) / 2 };
    HMONITOR hmon = MonitorFromPoint(center, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    if (!hmon || !GetMonitorInfoW(hmon, &mi))
    {
        err = L"无法确定选区所在的显示器";
        return false;
    }
    const RECT mon = mi.rcMonitor;
    {
        RECT clamped = region;
        if (clamped.left   < mon.left)   clamped.left   = mon.left;
        if (clamped.top    < mon.top)    clamped.top    = mon.top;
        if (clamped.right  > mon.right)  clamped.right  = mon.right;
        if (clamped.bottom > mon.bottom) clamped.bottom = mon.bottom;
        if (clamped.right - clamped.left < 2 || clamped.bottom - clamped.top < 2)
        {
            err = L"选区与所在显示器没有交集，无法长截屏";
            return false;
        }
        if (!EqualRect(&clamped, &region))
        {
            LOG_WARN(L"长截屏: 选区跨出显示器范围，已夹到 %ld,%ld %ldx%ld",
                     clamped.left, clamped.top,
                     clamped.right - clamped.left, clamped.bottom - clamped.top);
            region = clamped;
        }
    }

    // ---- 进度窗口（仅交互模式）----
    LsCtx ctx;
    ctx.hinst = hinst;
    HDC ref = GetDC(nullptr);
    int dpi = GetDeviceCaps(ref, LOGPIXELSY);
    if (dpi < 96)
        dpi = 96;
    ReleaseDC(nullptr, ref);

    if (opts.interactive)
    {
        g_ls = &ctx;
        if (!CreateProgressWindow(ctx, region, mon, dpi))
        {
            g_ls = nullptr;
            err = L"无法创建长截屏进度窗口";
            return false;
        }
    }

    // 统一的收尾（任何提前返回都要走它，否则捕获会话/窗口会泄漏）
    auto Teardown = [&](ScreenCapture& c) {
        c.Stop();
        if (opts.interactive)
            DestroyProgressWindow(ctx);
        g_ls = nullptr;
    };

    // ---- 捕获会话（只拍选区所在的显示器，不带光标）----
    ScreenCapture cap;
    {
        std::wstring capErr;
        if (!cap.StartForMonitor(hmon, device, false, nullptr, capErr))
        {
            Teardown(cap);
            err = L"长截屏: 屏幕捕获启动失败: " + capErr;
            return false;
        }
    }

    // 等首帧：WGC 会话刚启动时还没有帧
    bool gotFrame = false;
    {
        const ULONGLONG t0 = GetTickCount64();
        for (;;)
        {
            if (opts.interactive)
            {
                if (!PumpMessages())
                {
                    Teardown(cap);
                    err = L"长截屏已取消";
                    return false;
                }
                if (ctx.done)
                {
                    Teardown(cap);
                    err.clear();
                    return false;
                }
            }
            ComPtr<ID3D11Texture2D> tex;
            UINT tw = 0, th = 0;
            cap.GetLatestFrame(tex, tw, th);
            if (tex && tw > 0 && th > 0)
            {
                gotFrame = true;
                break;
            }
            if (GetTickCount64() - t0 > kFirstFrameMs)
                break;
            Sleep(kIdlePollMs);
        }
    }
    if (!gotFrame)
        LOG_WARN(L"长截屏: 等待首帧超时，尝试直接取帧");

    // ---- 首屏 ----
    ImageBGRA first;
    if (!GrabRegion(cap, mon, region, first))
    {
        // 捕获取不到（极少数：显示器刚切换），退回调用方给的冻结帧
        if (firstViewport.Valid())
        {
            first = firstViewport;
            LOG_WARN(L"长截屏: 捕获首帧失败，改用框选时的冻结帧作首屏");
        }
        else
        {
            Teardown(cap);
            err = L"长截屏: 取不到画面";
            return false;
        }
    }

    LongShotStitcher st;
    if (!st.Begin(first, opts.fillMode, 0))
    {
        Teardown(cap);
        err = L"长截屏: 初始化拼接器失败";
        return false;
    }
    const UINT firstRows = st.Height();
    first.Clear();

    // 滚动目标点：选区中心（多数应用的正文区中心都可滚）
    const POINT scrollPt{ (region.left + region.right) / 2,
                          (region.top + region.bottom) / 2 };

    auto RefreshLabels = [&](const wchar_t* status) {
        if (!opts.interactive)
            return;
        SetLabel(ctx.lblStatus, ctx.lastStatus, status);
        wchar_t buf[128] = {};
        swprintf_s(buf, L"已拼接 %u × %u（新增 %u 行）",
                   st.Image().w, st.Height(), st.AppendedRows());
        SetLabel(ctx.lblSize, ctx.lastSize, buf);
    };

    auto StatusAuto  = L"正在自动滚动，请勿移动鼠标…";
    auto StatusManual = L"手动滚动：滚到想停的位置后点「完成」";

    bool manual = opts.interactive ? ctx.manual : false;
    int  noMoveStrikes = 0;
    int  scrolls = 0;
    bool hitLimit = false;
    bool canceled = false;
    bool stopLoop = false;      // switch 里不能直接 break 出 for，用标志收口
    // 自适应步长：页面的滚动粒度差异极大（聊天窗一格 3 行、浏览器一格约
    // 100px、PDF 一格可能半屏），无法预知。策略是**从保守的小步长开始、
    // 按实测位移逐步放大**，而不是从估算值开始往下减：
    //   估算「3 行/格」对浏览器会高估 30 倍以上（800px 视口算出 192 格），
    //   必然滚过头，然后要减半 7 次才能到 1 格——期间一直在丢帧。
    //   反过来从 1 格起步只是多花几轮，且每轮都能拿到真实位移去校正。
    // 目标位移 = 视口高 × kTargetShiftRatio（留出重叠余量）
    const int viewportH = (int)st.Image().h;
    const int targetShift = (int)((double)viewportH * kTargetShiftRatio);
    int  notches = opts.notches;
    if (notches <= 0)
        notches = 1;             // 先滚 1 格，用实测位移推算
    int  backSteps = 0;          // 本轮累计回退格数（对上限用）
    LOG_INFO(L"长截屏: 视口 %d 行，目标位移 %d 行，初始步长 %d 格",
             viewportH, targetShift, notches);
    bool everAppended = false;   // 本次是否成功拼接出过内容

    // 抓一帧选区并做「画面静止」判定：连续两次抓到的像素完全一致才算静止。
    // 比「帧序号多久没变」可靠得多——WGC 在内容不变时仍持续送帧，
    // 按序号判永远等不到静止，只能每次撞满超时。
    // 返回 false = 用户取消；settled 输出是否真的静止了（超时未静止也算 false）
    auto SettleAndGrab = [&](ImageBGRA& outImg, bool& settled) -> bool {
        settled = false;
        const ULONGLONG t0 = GetTickCount64();
        ImageBGRA prev;
        bool havePrev = false;
        for (;;)
        {
            if (opts.interactive)
            {
                if (!PumpMessages())
                    return false;
                if (ctx.done)
                    return false;
                if (GetAsyncKeyState(VK_ESCAPE) & 0x8000)
                {
                    // Esc 兜底：进度窗口可能没焦点，收不到 WM_KEYDOWN
                    ctx.canceled = true;
                    ctx.done = true;
                    return false;
                }
            }
            ImageBGRA cur;
            if (GrabRegion(cap, mon, region, cur))
            {
                if (havePrev && cur.pixels == prev.pixels)
                {
                    outImg = std::move(cur);
                    settled = true;
                    return true;
                }
                prev = std::move(cur);
                havePrev = true;
            }
            if (GetTickCount64() - t0 >= kSettleTimeoutMs)
            {
                // 超时：把最后一次抓到的帧交出去，让位移检测自己判断
                if (havePrev)
                    outImg = std::move(prev);
                return true;
            }
            Sleep(kSettlePollMs);
        }
    };

    RefreshLabels(manual ? StatusManual : StatusAuto);

    // ---- 主循环 ----
    for (;;)
    {
        if (opts.interactive)
        {
            if (!PumpMessages())
            {
                Teardown(cap);
                err = L"长截屏已取消";
                return false;
            }
            if (ctx.done)
                break;
            manual = ctx.manual;
        }
        if (scrolls >= opts.maxScrolls || st.HitLimit())
        {
            hitLimit = st.HitLimit();
            break;
        }

        if (!manual)
        {
            // 自动模式：把光标放好，发滚轮
            if (!PointAtTarget(scrollPt))
            {
                LOG_WARN(L"长截屏: 无法把光标移到选区内，自动滚动不可用");
                if (!opts.interactive)
                {
                    Teardown(cap);
                    err = L"长截屏: 无法把光标移到选区内，自动滚动不可用";
                    return false;
                }
                g_fellBackToManual = true;
                ctx.manual = true;
                manual = true;
                noMoveStrikes = 0;
                RefreshLabels(L"自动滚动不可用（选区中心不可滚），请手动滚动后点「完成」");
                continue;
            }
            SendWheel(notches, true);
            ++scrolls;
            Sleep(kStepGapMs);
        }

        // 等画面稳定后取帧（自动模式等滚动的惯性停下，手动模式等用户停手）
        ImageBGRA cur;
        bool settled = false;
        if (!SettleAndGrab(cur, settled))
            break;   // 用户取消
        if (!cur.Valid())
            continue;   // 抓帧失败：再转一圈重试
        if (opts.interactive && ctx.manual && !manual)
        {
            manual = true;
            continue;
        }

        UINT appended = 0;
        const LsAdvance r = st.Advance(std::move(cur), appended);
        switch (r)
        {
        case LsAdvance::Appended:
            noMoveStrikes = 0;
            everAppended = true;
            // 用实测位移校正步长：本轮滚了 notches 格、实际位移 appended 行，
            // 于是「每格行数 = appended / notches」。下一轮按目标位移反推格数。
            // 这样对 3 行/格 的文本控件与 100 行/格的浏览器都能几轮内收敛，
            // 不必猜应用类型
            {
                const double rowsPerNotch = (double)appended / (double)notches;
                if (rowsPerNotch > 0.0)
                {
                    int want = (int)((double)targetShift / rowsPerNotch + 0.5);
                    if (want < 1) want = 1;
                    if (want > kMaxNotches) want = kMaxNotches;
                    if (want != notches)
                    {
                        LOG_INFO(L"长截屏: 实测 %u 行/%d 格 -> 步长 %d -> %d 格",
                                 appended, notches, notches, want);
                        notches = want;
                    }
                }
            }
            RefreshLabels(manual ? StatusManual : StatusAuto);
            LOG_INFO(L"长截屏: 追加 %u 行，当前 %ux%u", appended, st.Image().w, st.Height());
            break;

        case LsAdvance::NoChange:
            if (manual)
            {
                // 手动模式：没动就是还没滚，继续等（不消耗 strike）
                Sleep(kIdlePollMs * 4);
                break;
            }
            ++noMoveStrikes;
            LOG_INFO(L"长截屏: 自动滚动后画面未变化 (%d/%d)", noMoveStrikes, kNoMoveStrikes);
            if (noMoveStrikes >= kNoMoveStrikes)
            {
                // 连滚三次画面都不动 = 到底了，或者这块区域根本不吃滚轮。
                // 不再反向试探：反滚会把内容往下带，而位移检测只认「内容上移」，
                // 探完还得再滚回来，白白多两轮捕获
                if (!opts.interactive)
                {
                    if (!everAppended)
                    {
                        // 一行都没拼上：这不是「滚到底」，而是「压根没滚动」。
                        // CLI 下必须报错，否则脚本会拿到一张普通截图当成成功
                        LOG_WARN(L"长截屏: 三次滚动均无画面变化，自动滚动不可用");
                        Teardown(cap);
                        err = L"长截屏: 该区域无法自动滚动（画面始终不变，可能不吃滚轮）";
                        return false;
                    }
                    LOG_INFO(L"长截屏: 已滚到边界，结束");
                    stopLoop = true;
                    break;
                }
                g_fellBackToManual = true;
                ctx.manual = true;
                manual = true;
                noMoveStrikes = 0;
                RefreshLabels(L"已滚到边界或此区域不支持自动滚动，请手动滚动后点「完成」");
            }
            break;

        case LsAdvance::Unreliable:
            if (manual)
            {
                Sleep(kIdlePollMs * 4);
                break;
            }
            // 位移不可靠有两种成因，必须区分对待：
            //   a) 滚过头（单次滚动 > 视口高度，两帧没有重叠）→ 减半重试
            //   b) 这块区域根本不吃滚轮 / 内容是视频或动画（每帧都在变）
            // 先按 (a) 处理：减半步长，并**把画面回滚到与基准帧一致**。
            //
            // 回滚必须做到「逐格退回并验证」，不能只按步长数盲退：
            //   · 只退 1 格而步长是 N 格 → 画面停在基准下方，下一轮必然再
            //     判 Unreliable，一路减半到 1 格后放弃（实测就是这么失效的）；
            //   · 按 N 格盲退 → 滚动量未必线性（应用会吸附/加速），退多了
            //     画面跑到基准上方，位移检测只认「内容上移」，同样判不可靠。
            // 所以每退一格就抓帧比对，直到与基准帧重新对上（NoChange）为止；
            // 一旦对上，基准帧天然有效，不需要任何"重新对齐基准"的额外机制
            // （那个机制会让结果图底边与基准错位，产生重复行或缺口）。
            if (notches > 1)
            {
                notches = notches / 2;
                LOG_INFO(L"长截屏: 位移不可靠，回退至基准帧（步长改为 %d 格）", notches);

                bool realigned = false;
                bool userCanceled = false;
                for (int i = 0; i < kMaxBackSteps && !realigned; ++i)
                {
                    SendWheel(1, false);      // 逐格退，退到对上为止
                    ++backSteps;
                    ImageBGRA backImg;
                    bool backSettled = false;
                    if (!SettleAndGrab(backImg, backSettled))
                    {
                        userCanceled = true;  // 用户取消：不能当成「对齐失败」
                        break;
                    }
                    // 与基准帧逐像素全等 = 已经退回原位。
                    // 必须用只读的 MatchesBase：拿 Advance 当探针会追加行并
                    // 改写基准帧，回退途中一次误判就把垃圾行写进结果
                    if (backImg.Valid() && st.MatchesBase(backImg))
                        realigned = true;
                }
                if (userCanceled)
                {
                    canceled = true;          // 交给收尾段统一处理（返回 false + 不产出图）
                    break;
                }
                if (realigned)
                {
                    LOG_INFO(L"长截屏: 已回退到基准帧（累计回退 %d 格），继续", backSteps);
                    backSteps = 0;
                    noMoveStrikes = 0;
                    break;
                }
                // 退到上限仍没对上：画面停在一个和基准毫无关系的位置，
                // 自动模式无法再推进（继续滚只会拼出重复/错位内容）
                LOG_WARN(L"长截屏: 回退 %d 格仍未回到基准帧，自动滚动无法继续", backSteps);
                if (!opts.interactive)
                {
                    Teardown(cap);
                    err = L"长截屏: 该区域无法自动滚动（回退后仍无法与已拼接内容对齐，"
                          L"内容可能持续变化）";
                    return false;
                }
                g_fellBackToManual = true;
                ctx.manual = true;
                manual = true;
                backSteps = 0;
                noMoveStrikes = 0;
                RefreshLabels(L"自动滚动无法对齐内容，请手动滚动后点「完成」");
                break;
            }
            // 已经是最小步长（1 格）还是不可靠：内容本身在动，自动模式无解
            if (!everAppended)
            {
                // 一行都没拼上就判定失败：直接报错而不是输出一张单屏图，
                // 免得用户以为「长截屏成功」却拿到普通截图
                LOG_WARN(L"长截屏: 最小步长下仍无可靠位移，判定自动滚动不可用");
                if (!opts.interactive)
                {
                    Teardown(cap);
                    err = L"长截屏: 该区域无法自动滚动（内容持续变化或不吃滚轮）";
                    return false;
                }
                g_fellBackToManual = true;
                ctx.manual = true;
                manual = true;
                noMoveStrikes = 0;
                RefreshLabels(L"该区域无法自动滚动，请手动滚动后点「完成」");
                break;
            }
            // 已经拼到内容了，只是这一段不可靠：当作「到此为止」
            LOG_INFO(L"长截屏: 位移不可靠且已有内容，就此结束");
            stopLoop = true;
            break;

        case LsAdvance::Limit:
            hitLimit = true;
            LOG_INFO(L"长截屏: 达到高度上限 %u", st.Height());
            stopLoop = true;
            break;
        }

        if (hitLimit || stopLoop)
            break;
    }

    canceled = opts.interactive && ctx.canceled;

    // ---- 收尾 ----
    if (opts.interactive && !canceled)
    {
        SetLabel(ctx.lblStatus, ctx.lastStatus, L"正在生成图片…");
        PumpMessages();
    }

    const UINT totalH = st.Height();
    const UINT addedH = st.AppendedRows();
    Teardown(cap);

    if (canceled)
    {
        LOG_INFO(L"长截屏: 用户取消");
        err.clear();
        return false;
    }

    out = st.TakeImage();
    if (!out.Valid())
    {
        err = L"长截屏: 生成图片失败";
        return false;
    }

    if (addedH == 0)
    {
        // 一行都没拼上：等同于普通截图，但用户是点了长截屏的，要如实说明
        err = L"长截屏：画面没有滚动，未拼接出更长的内容（已按单屏处理）";
        LOG_WARN(L"长截屏: 未产生任何新增行");
        // 仍然返回首屏结果，让用户至少拿到截图
    }

    LOG_INFO(L"长截屏: 完成 %ux%u（首屏 %u 行，新增 %u 行，%s%s）",
             out.w, out.h, firstRows, addedH,
             hitLimit ? L"达到上限" : L"正常结束",
             g_fellBackToManual ? L"，曾切手动" : L"");
    (void)totalH;
    return true;
}
