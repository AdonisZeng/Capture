// 录制中悬浮控制条实现
//
// 绘制链路：内存 DC（CreateCompatibleBitmap）里把整条画完 -> 一次 BitBlt 到窗口，
// WM_ERASEBKGND 直接返回 1，所以拖动、悬停、每秒计时刷新都不会闪。
//
// 为什么不用 ImGui：本窗口要在主窗口隐藏（托盘驻留 / 全屏录制）时依然浮在最上层，
// 而 ImGui 的绘制只发生在主窗口的 D3D 帧里；独立的置顶分层窗口最省事，
// 也不用和主窗口共享 D3D 设备。
//
// 线程模型：窗口属于主窗口所在线程，消息由主消息循环派发。
// 本模块不自建线程、不自建消息循环、不做任何阻塞调用。

#include "overlay_bar.h"
#include "core/log.h"

#include <imm.h>
#include <windowsx.h>
#include <cstdio>

namespace
{

// ---------------------------------------------------------------------------
// 常量：尺寸/字号一律按 96dpi 书写，运行时经 Scale() 缩放（与 snipping/ocr 一致）
// ---------------------------------------------------------------------------

const wchar_t kOverlayClass[] = L"CaptureOverlayBarClass";   // 不与项目其它窗口类重名
const wchar_t kFontFace[]     = L"Microsoft YaHei";

constexpr int kBarWidth96     = 336;   // 整条宽度（约 300~360 逻辑像素）
constexpr int kBarHeight96    = 44;    // 整条高度
constexpr int kBarRadius96    = 10;    // 圆角半径
constexpr int kBarPadX96      = 12;    // 左右内边距
constexpr int kScreenMargin96 = 24;    // 距屏幕右上角的距离
constexpr int kBtnH96         = 28;    // 按钮高度
constexpr int kBtnRadius96    = 6;     // 按钮圆角
constexpr int kBtnGap96       = 6;     // 相邻按钮间距
constexpr int kPauseW96       = 56;    // 「暂停 / 继续」按钮宽
constexpr int kMicW96         = 70;    // 「麦克风 / 静音中」按钮宽（三个字）
constexpr int kStopW96        = 56;    // 「停止」按钮宽
constexpr int kDotD96         = 10;    // 录制状态点直径
constexpr int kDotGap96       = 8;     // 状态点与计时文本的间距
constexpr int kFontPx96       = 14;    // 按钮 / 提示字号
constexpr int kTimerFontPx96  = 14;    // 计时字号

// 半透明程度：240/255，能透出底下的画面又不至于看不清控件。
// 用 SetLayeredWindowAttributes 做整体 alpha 即可，逐像素 alpha 在这里没有意义。
constexpr BYTE kAlpha = 240;

// 拖动手势阈值：超过它才算「拖动」，否则视为误触（不会把条挪动几个像素）
constexpr int kDragSlopPx = 3;

// 配色（与项目其它 GDI 窗口/主题同源）
constexpr COLORREF kBg          = RGB(24, 27, 34);
constexpr COLORREF kBgPaused    = RGB(20, 22, 28);   // 暂停时整条压暗一档
constexpr COLORREF kBorder      = RGB(62, 68, 82);
constexpr COLORREF kText        = RGB(240, 242, 246);
constexpr COLORREF kTextDim     = RGB(140, 146, 160); // 置灰文字
constexpr COLORREF kRecRed      = RGB(232, 64, 64);
constexpr COLORREF kPauseOrange = RGB(240, 168, 48);
constexpr COLORREF kBtnBg       = RGB(40, 44, 54);
constexpr COLORREF kBtnHover    = RGB(52, 102, 252);
constexpr COLORREF kBtnPress    = RGB(40, 78, 190);   // 按下比悬停更深一档
constexpr COLORREF kBtnTextOn   = RGB(255, 255, 255); // 高亮底上的字色
constexpr COLORREF kMicMutedBg  = RGB(72, 52, 22);    // 静音：暗橙底

// 点击按钮后的回调不在窗口过程里同步调用（见 WM_LBUTTONUP 的注释），
// 而是 Post 一条自己的消息，由主消息循环下一轮再派发回来
constexpr UINT kMsgAction = WM_APP + 0x51;

// ---------------------------------------------------------------------------
// 状态
// ---------------------------------------------------------------------------

enum BtnId
{
    BtnPause = 0,
    BtnMic,
    BtnStop,
    BtnCount
};

struct BarState
{
    HWND        hwnd            = nullptr;
    HINSTANCE   hinst           = nullptr;
    std::function<void(OverlayAction)> onAction;
    bool        classRegistered = false;

    int dpi  = 96;
    int winW = 0;    // 窗口客户区尺寸（= 整条尺寸，WS_POPUP 无边框）
    int winH = 0;

    // 双缓冲
    HDC     memDC     = nullptr;
    HBITMAP memBmp    = nullptr;
    HBITMAP memOldBmp = nullptr;
    int     bufW      = 0;
    int     bufH      = 0;

    // 字体与背景刷（按 DPI 重建）
    HFONT   font      = nullptr;   // 按钮 / 提示
    HFONT   fontTimer = nullptr;   // 计时（半粗，数字更醒目）
    HBRUSH  brushBg   = nullptr;
    HBRUSH  brushBgPaused = nullptr;

    // 内容
    OverlayState       cur{};
    bool               hasState = false;
    unsigned long long sig      = 0;   // 内容签名：变了才重绘
    bool               visible  = false;

    // 命中：按钮矩形与绘制同源（LayoutButtons 算一次，绘制与命中都用它）
    RECT timerRc{};
    RECT btnRc[BtnCount]{};
    bool btnEnabled[BtnCount]{};
    int  hot     = -1;   // 悬停按钮
    int  pressed = -1;   // 按下中的按钮
    bool trackingLeave = false;

    // 拖动
    bool  dragging      = false;
    bool  moved         = false;   // 本次按下是否真的拖动过
    POINT dragOrigin{};            // 按下时的光标屏幕坐标
    POINT dragWinOrigin{};         // 按下时的窗口左上角（屏幕坐标）

    // 拖动后的位置：本次会话内记住，隐藏再显示也不跳回右上角
    bool  hasCustomPos = false;
    POINT customPos{};
};

BarState g;

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------

LRESULT CALLBACK OverlayProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

int Scale(int v)
{
    return MulDiv(v, g.dpi, 96);
}

int AbsInt(int v)
{
    return v < 0 ? -v : v;
}

int SystemDpi()
{
    HDC ref = GetDC(nullptr);
    int dpi = ref ? GetDeviceCaps(ref, LOGPIXELSY) : 96;
    if (ref)
        ReleaseDC(nullptr, ref);
    return dpi < 96 ? 96 : dpi;
}

// 主显示器整屏矩形。用整屏而不是工作区：任务栏通常贴底边，右上角两者一致；
// 而「距屏幕右上角 24px」按整屏算更符合直觉（工作区在任务栏竖排时会把条推走）。
RECT PrimaryMonitorRect()
{
    const POINT origin{ 0, 0 };
    HMONITOR mon = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{ sizeof(mi) };
    if (mon && GetMonitorInfoW(mon, &mi))
        return mi.rcMonitor;

    RECT rc{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    return rc;
}

// 指定屏幕坐标所在显示器的整屏矩形（拖到副屏后按它夹取）。
// 取不到时退回主显示器矩形
RECT MonitorRectFor(int x, int y)
{
    const POINT pt{ x, y };
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    if (mon && GetMonitorInfoW(mon, &mi))
        return mi.rcMonitor;
    return PrimaryMonitorRect();
}

void SizeForDpi(int dpi, int& w, int& h)
{
    w = MulDiv(kBarWidth96, dpi, 96);
    h = MulDiv(kBarHeight96, dpi, 96);
}

// 计时格式：一小时以内 mm:ss，超过后 h:mm:ss
void FormatElapsed(long long sec, wchar_t* out, size_t cch)
{
    if (sec < 0)
        sec = 0;
    const long long hh = sec / 3600;
    const long long mm = (sec % 3600) / 60;
    const long long ss = sec % 60;
    if (hh > 0)
        swprintf_s(out, cch, L"%lld:%02lld:%02lld", hh, mm, ss);
    else
        swprintf_s(out, cch, L"%02lld:%02lld", mm, ss);
}

const wchar_t* ButtonLabel(int id)
{
    switch (id)
    {
    case BtnPause:
        return g.cur.paused ? L"继续" : L"暂停";
    case BtnMic:
        // 没有麦克风轨时保持中性文案（置灰已经说明不可用）
        return (g.cur.micAvailable && g.cur.micMuted) ? L"静音中" : L"麦克风";
    case BtnStop:
        return L"停止";
    default:
        return L"";
    }
}

// 内容签名：只把「会影响画面」的字段编进去。调用方每帧调 OverlayBarShow 时，
// 签名没变就不重绘 —— 否则计时文本每秒变一次以外还会因为每帧 InvalidateRect
// 造成持续重绘与闪烁。
unsigned long long MakeSignature(const OverlayState& s)
{
    unsigned long long sig = 1469598103934665603ull;   // FNV 偏移量
    const auto mix = [&sig](unsigned long long v)
    {
        sig ^= v;
        sig *= 1099511628211ull;
    };
    mix((unsigned long long)(s.elapsedSec < 0 ? 0 : s.elapsedSec));
    mix(s.paused ? 1u : 0u);
    mix(s.saving ? 1u : 0u);
    mix(s.micAvailable ? 1u : 0u);
    mix(s.micMuted ? 1u : 0u);
    return sig;
}

// ---------------------------------------------------------------------------
// 窗口类
// ---------------------------------------------------------------------------

bool EnsureClass()
{
    if (g.classRegistered)
        return true;

    WNDCLASSEXW wc{ sizeof(wc) };
    wc.style         = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc   = OverlayProc;
    wc.hInstance     = g.hinst ? g.hinst : GetModuleHandleW(nullptr);
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kOverlayClass;
    // 不设 hbrBackground：整条自绘，让系统先擦一遍只会多一次闪烁

    if (!RegisterClassExW(&wc))
    {
        // 重复 Init（或类已被注册）不算失败
        if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            return false;
    }
    g.classRegistered = true;
    return true;
}

// ---------------------------------------------------------------------------
// GDI 资源
// ---------------------------------------------------------------------------

void ReleaseBackBuffer()
{
    if (g.memDC && g.memOldBmp)
    {
        SelectObject(g.memDC, g.memOldBmp);
        g.memOldBmp = nullptr;
    }
    if (g.memBmp)
    {
        DeleteObject(g.memBmp);
        g.memBmp = nullptr;
    }
    if (g.memDC)
    {
        DeleteDC(g.memDC);
        g.memDC = nullptr;
    }
    g.bufW = 0;
    g.bufH = 0;
}

bool EnsureBackBuffer()
{
    if (g.memDC && g.memBmp && g.bufW == g.winW && g.bufH == g.winH)
        return true;

    ReleaseBackBuffer();
    if (!g.hwnd || g.winW <= 0 || g.winH <= 0)
        return false;

    HDC screen = GetDC(g.hwnd);
    if (!screen)
        return false;

    g.memDC  = CreateCompatibleDC(screen);
    g.memBmp = CreateCompatibleBitmap(screen, g.winW, g.winH);
    ReleaseDC(g.hwnd, screen);

    if (!g.memDC || !g.memBmp)
    {
        ReleaseBackBuffer();
        return false;
    }

    g.memOldBmp = (HBITMAP)SelectObject(g.memDC, g.memBmp);
    g.bufW = g.winW;
    g.bufH = g.winH;
    return true;
}

void ReleaseFonts()
{
    if (g.font)
    {
        DeleteObject(g.font);
        g.font = nullptr;
    }
    if (g.fontTimer)
    {
        DeleteObject(g.fontTimer);
        g.fontTimer = nullptr;
    }
}

void RebuildFonts()
{
    HFONT normal = CreateFontW(-Scale(kFontPx96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, kFontFace);
    HFONT timer  = CreateFontW(-Scale(kTimerFontPx96), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, kFontFace);

    // 新字体建好后再换旧的，避免中途出现「DC 还引用着已删除字体」
    if (normal)
    {
        if (g.font)
            DeleteObject(g.font);
        g.font = normal;
    }
    if (timer)
    {
        if (g.fontTimer)
            DeleteObject(g.fontTimer);
        g.fontTimer = timer;
    }
}

void ReleaseBrushes()
{
    if (g.brushBg)
    {
        DeleteObject(g.brushBg);
        g.brushBg = nullptr;
    }
    if (g.brushBgPaused)
    {
        DeleteObject(g.brushBgPaused);
        g.brushBgPaused = nullptr;
    }
}

bool EnsureBrushes()
{
    if (!g.brushBg)
        g.brushBg = CreateSolidBrush(kBg);
    if (!g.brushBgPaused)
        g.brushBgPaused = CreateSolidBrush(kBgPaused);
    if (!g.brushBg || !g.brushBgPaused)
    {
        ReleaseBrushes();
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// 布局与命中：按钮矩形只算一份，绘制与命中都用它（画一套点一套必然对不上）
// ---------------------------------------------------------------------------

void LayoutButtons()
{
    const int w    = g.winW;
    const int h    = g.winH;
    const int padX = Scale(kBarPadX96);
    const int btnH = Scale(kBtnH96);
    const int gap  = Scale(kBtnGap96);
    const int top  = (h - btnH) / 2;

    const int widths[BtnCount] = { Scale(kPauseW96), Scale(kMicW96), Scale(kStopW96) };

    // 从右往左排：停止 | 麦克风 | 暂停
    int right = w - padX;
    for (int id = BtnStop; id >= BtnPause; --id)
    {
        const int bw = widths[id];
        g.btnRc[id] = RECT{ right - bw, top, right, top + btnH };
        right -= bw + gap;
    }

    // 计时文本区：状态点右侧 -> 第一个按钮左侧，右对齐（秒数进位时左边缘变化，
    // 右边缘与状态点位置都固定，视觉上不抖）
    const int textLeft  = padX + Scale(kDotD96) + Scale(kDotGap96);
    const int textRight = g.btnRc[BtnPause].left - gap;
    g.timerRc = RECT{ textLeft, top, textRight, top + btnH };
}

void UpdateButtonState()
{
    const bool saving = g.cur.saving;

    g.btnEnabled[BtnPause] = !saving;
    g.btnEnabled[BtnMic]   = !saving && g.cur.micAvailable;
    g.btnEnabled[BtnStop]  = !saving;

    // 状态变化后，悬停/按下可能落在一个已经不可点的按钮上，必须清掉
    if (g.hot >= 0 && !g.btnEnabled[g.hot])
        g.hot = -1;
    if (g.pressed >= 0 && !g.btnEnabled[g.pressed])
        g.pressed = -1;
    if (saving)
    {
        g.hot     = -1;
        g.pressed = -1;
    }
}

// 命中测试（客户区坐标）。返回 -1 = 空白区（可拖动），否则为按钮 id。
// 保存中整条没有任何可点区域。
int HitTest(const POINT& pt)
{
    if (g.cur.saving)
        return -1;
    for (int id = 0; id < BtnCount; ++id)
    {
        if (!g.btnEnabled[id])
            continue;
        if (PtInRect(&g.btnRc[id], pt))
            return id;
    }
    return -1;
}

// 圆角窗口区域：LWA_ALPHA 只做整体透明度，四角必须靠窗口 region 裁掉，
// 否则半透明的深色方块会露在圆角外面。
void ApplyWindowRegion()
{
    if (!IsWindow(g.hwnd) || g.winW <= 0 || g.winH <= 0)
        return;

    const int r = Scale(kBarRadius96);
    HRGN rgn = CreateRoundRectRgn(0, 0, g.winW + 1, g.winH + 1, r * 2, r * 2);
    if (!rgn)
        return;
    if (!SetWindowRgn(g.hwnd, rgn, TRUE))
    {
        DeleteObject(rgn);   // 失败时 region 仍归调用方所有
        return;
    }
    // 成功后 region 归系统所有，不能再删
}

// ---------------------------------------------------------------------------
// 绘制
// ---------------------------------------------------------------------------

void DrawButton(HDC dc, int id)
{
    const RECT rc      = g.btnRc[id];
    const bool enabled = g.btnEnabled[id];

    COLORREF bg = kBtnBg;
    COLORREF fg = kText;

    if (!enabled)
    {
        // 置灰：不可点，也不参与悬停高亮
        fg = kTextDim;
    }
    else if (g.pressed == id)
    {
        bg = kBtnPress;
        fg = kBtnTextOn;
    }
    else if (g.hot == id)
    {
        bg = kBtnHover;
        fg = kBtnTextOn;
    }
    else if (id == BtnMic && g.cur.micMuted)
    {
        // 静音是「需要注意」的状态：暗橙底 + 橙字，与暂停色同源，一眼可辨
        bg = kMicMutedBg;
        fg = kPauseOrange;
    }

    HBRUSH   br = CreateSolidBrush(bg);
    HGDIOBJ  oldBrush = SelectObject(dc, br ? (HGDIOBJ)br : GetStockObject(NULL_BRUSH));
    HGDIOBJ  oldPen   = SelectObject(dc, GetStockObject(NULL_PEN));
    const int r = Scale(kBtnRadius96);
    RoundRect(dc, rc.left, rc.top, rc.right, rc.bottom, r * 2, r * 2);
    SelectObject(dc, oldPen);
    SelectObject(dc, oldBrush);
    if (br)
        DeleteObject(br);

    HFONT oldFont = (HFONT)SelectObject(dc, g.font);
    SetTextColor(dc, fg);
    RECT tr = rc;
    DrawTextW(dc, ButtonLabel(id), -1, &tr,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, oldFont);
}

// 把整条画进内存 DC（调用方随后一次 BitBlt 到窗口）
void PaintBar()
{
    HDC dc = g.memDC;
    if (!dc || g.bufW <= 0 || g.bufH <= 0)
        return;

    const int w      = g.bufW;
    const int h      = g.bufH;
    const bool paused = g.cur.paused;
    const bool saving = g.cur.saving;

    // ---- 背景 ----
    // 四角已被窗口 region 裁掉，这里直接铺满整个客户区
    RECT full{ 0, 0, w, h };
    FillRect(dc, &full, paused ? g.brushBgPaused : g.brushBg);

    // ---- 1px 描边 ----
    // 内缩 1px 画：描边以路径为中心，贴边画时外侧半像素会被 region 裁掉，
    // 表现为「有的边看不见」
    const int rOuter = Scale(kBarRadius96);
    HPEN     pen      = CreatePen(PS_SOLID, 1, kBorder);
    HGDIOBJ  oldPen   = SelectObject(dc, pen ? (HGDIOBJ)pen : GetStockObject(NULL_PEN));
    HGDIOBJ  oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
    RoundRect(dc, 1, 1, w - 1, h - 1, (rOuter - 1) * 2, (rOuter - 1) * 2);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    if (pen)
        DeleteObject(pen);

    SetBkMode(dc, TRANSPARENT);

    // ---- 保存中：没有任何可点的东西，只留一行提示 ----
    if (saving)
    {
        HFONT oldFont = (HFONT)SelectObject(dc, g.font);
        SetTextColor(dc, kText);
        RECT rc{ 0, 0, w, h };
        DrawTextW(dc, L"正在保存…", -1, &rc,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(dc, oldFont);
        return;
    }

    // ---- 左侧：状态点 + 计时 ----
    const int dotD = Scale(kDotD96);
    const int dotX = Scale(kBarPadX96);
    const int cy   = h / 2;

    HBRUSH  dotBr    = CreateSolidBrush(paused ? kPauseOrange : kRecRed);
    HGDIOBJ oldBrush2 = SelectObject(dc, dotBr ? (HGDIOBJ)dotBr : GetStockObject(NULL_BRUSH));
    HGDIOBJ oldPen2   = SelectObject(dc, GetStockObject(NULL_PEN));
    Ellipse(dc, dotX, cy - dotD / 2, dotX + dotD, cy - dotD / 2 + dotD);
    SelectObject(dc, oldPen2);
    SelectObject(dc, oldBrush2);
    if (dotBr)
        DeleteObject(dotBr);

    wchar_t timer[32];
    FormatElapsed(g.cur.elapsedSec, timer, 32);

    HFONT oldFont = (HFONT)SelectObject(dc, g.fontTimer);
    // 暂停时计时文本也跟着变橙：整条只有这一处「强调色」，一眼能看出状态
    SetTextColor(dc, paused ? kPauseOrange : kText);
    RECT timerRc = g.timerRc;
    DrawTextW(dc, timer, -1, &timerRc,
              DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, oldFont);

    // ---- 按钮 ----
    DrawButton(dc, BtnPause);
    DrawButton(dc, BtnMic);
    DrawButton(dc, BtnStop);
}

// ---------------------------------------------------------------------------
// 窗口创建与定位
// ---------------------------------------------------------------------------

void PositionWindow()
{
    if (!IsWindow(g.hwnd))
        return;

    const RECT mon = PrimaryMonitorRect();
    int x = 0;
    int y = 0;

    if (g.hasCustomPos)
    {
        // 用户拖过：本次会话内一直用拖动后的位置，隐藏再显示也不跳回右上角
        x = g.customPos.x;
        y = g.customPos.y;

        // 兜底：分辨率变化等原因把条挤到屏幕外时，至少留一角可见，免得再也拖不回来。
        // 必须按「条所在的那块显示器」夹取，不能用主显示器矩形——多屏下把条拖到
        // 副屏后，按主屏夹取会把它拉回主屏边缘（左侧/上方副屏时几乎完全不可见，
        // 用户会以为功能没生效）
        const RECT area = MonitorRectFor(x + g.winW / 2, y + g.winH / 2);
        const int keepX = Scale(40);
        const int keepY = Scale(20);
        if (x + g.winW < area.left + keepX)
            x = area.left + keepX - g.winW;
        if (x > area.right - keepX)
            x = area.right - keepX;
        if (y + g.winH < area.top + keepY)
            y = area.top + keepY - g.winH;
        if (y > area.bottom - keepY)
            y = area.bottom - keepY;
        g.customPos.x = x;
        g.customPos.y = y;
    }
    else
    {
        const int m = Scale(kScreenMargin96);
        x = mon.right - m - g.winW;
        y = mon.top + m;
    }

    SetWindowPos(g.hwnd, HWND_TOPMOST, x, y, g.winW, g.winH, SWP_NOACTIVATE);
}

void RebuildDpiResources()
{
    RebuildFonts();
    EnsureBackBuffer();
    LayoutButtons();
    ApplyWindowRegion();
}

bool EnsureWindow()
{
    if (IsWindow(g.hwnd))
        return true;
    if (!EnsureClass())
    {
        LOG_ERR(L"悬浮控制条: 注册窗口类失败(0x%08lX)", GetLastError());
        return false;
    }
    if (!EnsureBrushes())
    {
        LOG_ERR(L"悬浮控制条: 创建画刷失败(0x%08lX)", GetLastError());
        return false;
    }

    HINSTANCE hinst = g.hinst ? g.hinst : GetModuleHandleW(nullptr);

    // 系统 DPI 只用于给窗口一个初始尺寸；窗口建好后以 GetDpiForWindow 为准，
    // 混合缩放的多屏上后者才是这块屏幕的真实 DPI（与 ocr_window 同策略）
    g.dpi = SystemDpi();
    SizeForDpi(g.dpi, g.winW, g.winH);

    // 先按右上角算好位置再创建，避免窗口先在屏幕左上角闪一下
    const RECT mon = PrimaryMonitorRect();
    const int  m   = Scale(kScreenMargin96);
    const int  x   = mon.right - m - g.winW;
    const int  y   = mon.top + m;

    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
        kOverlayClass, L"Capture 录制控制条", WS_POPUP,
        x, y, g.winW, g.winH, nullptr, nullptr, hinst, nullptr);
    if (!hwnd)
    {
        LOG_ERR(L"悬浮控制条: 创建窗口失败(0x%08lX)", GetLastError());
        return false;
    }
    g.hwnd = hwnd;

    // 轻微半透明。注意不要换成 UpdateLayeredWindow 逐像素 alpha：
    // 本窗口没有逐像素透明度需求，而那条路径要自己维护 DIB 与 alpha 通道，
    // 圆角/文字边缘反而更容易出问题。
    SetLayeredWindowAttributes(hwnd, 0, kAlpha, LWA_ALPHA);

    // 排除出屏幕捕获：屏幕上看得到，但 WGC 录屏/截屏里不含这条控制条
    // （Win10 2004+ 才有 WDA_EXCLUDEFROMCAPTURE，旧系统失败只记警告、不影响显示与交互）
#ifdef WDA_EXCLUDEFROMCAPTURE
    if (!SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE))
        LOG_WARN(L"悬浮控制条: 排除捕获失败(err=%lu)，录制画面可能包含控制条", GetLastError());
#endif

    // 本窗口不输入文字：解绑 IMM（第三方输入法在陌生窗口取焦点时 TSF 侧崩溃，
    // 见 AGENTS.md「豆包输入法致崩的缓解」），窗口过程里同时吞掉 WM_IME_*
    ImmAssociateContext(hwnd, nullptr);

    // 窗口建好后才拿得到它真正落在哪块屏幕：混合缩放的多屏上系统 DPI 会算错，
    // 尺寸与边距都要按真实 DPI 重算，位置也要跟着重算（否则边距不是 24 逻辑像素）
    const UINT actualDpi = GetDpiForWindow(hwnd);
    if (actualDpi >= 96 && (int)actualDpi != g.dpi)
    {
        g.dpi = (int)actualDpi;
        SizeForDpi(g.dpi, g.winW, g.winH);
        const int m2 = Scale(kScreenMargin96);
        SetWindowPos(hwnd, HWND_TOPMOST, mon.right - m2 - g.winW, mon.top + m2,
                     g.winW, g.winH, SWP_NOACTIVATE);
    }

    RebuildDpiResources();

    g.visible = false;
    g.hasState = false;
    g.sig = 0;
    LOG_INFO(L"悬浮控制条: 窗口已创建 %dx%d dpi=%d", g.winW, g.winH, g.dpi);
    return true;
}

// ---------------------------------------------------------------------------
// 窗口过程
// ---------------------------------------------------------------------------

void FireAction(OverlayAction action)
{
    if (!IsWindow(g.hwnd))
        return;
    // 异步派发：回调里调用方可能直接 OverlayBarHide / OverlayBarShutdown，
    // 同步调用会在这个窗口过程的栈上销毁窗口
    PostMessageW(g.hwnd, kMsgAction, (WPARAM)action, 0);
}

LRESULT CALLBACK OverlayProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    // 本窗口不输入文字：吞掉 IME 消息（与框选遮罩 / 贴图窗口同策略）
    case WM_IME_SETCONTEXT:
    case WM_IME_NOTIFY:
    case WM_IME_STARTCOMPOSITION:
    case WM_IME_COMPOSITION:
    case WM_IME_ENDCOMPOSITION:
        return 0;

    case WM_MOUSEACTIVATE:
        // 点击按钮不抢焦点：用户可能正在全屏程序/游戏里，焦点被夺走就打断操作
        return MA_NOACTIVATE;

    case kMsgAction:
        if (g.onAction)
            g.onAction((OverlayAction)wParam);
        return 0;

    case WM_PAINT:
    {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        // 条只有几百像素宽，整条重画 + 整块 BitBlt 的成本可以忽略；
        // 真正要省的是「别每帧都重画」，那由内容签名控制
        if (g.memDC && g.bufW == g.winW && g.bufH == g.winH)
        {
            PaintBar();
            BitBlt(dc, 0, 0, g.bufW, g.bufH, g.memDC, 0, 0, SRCCOPY);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;   // 全部在 WM_PAINT 里画，避免系统先擦一遍造成闪烁

    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT)
        {
            POINT pt{};
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            HCURSOR cur = HitTest(pt) >= 0 ? LoadCursorW(nullptr, IDC_HAND)
                                           : LoadCursorW(nullptr, IDC_ARROW);
            SetCursor(cur);
            return TRUE;
        }
        break;

    case WM_MOUSEMOVE:
    {
        // 拖动中：用光标屏幕坐标跟随，条外也能继续拖（已 SetCapture）
        if (g.dragging)
        {
            POINT cur{};
            GetCursorPos(&cur);
            const int dx = cur.x - g.dragOrigin.x;
            const int dy = cur.y - g.dragOrigin.y;
            // 越过阈值才开始跟手：阈值内的抖动只是误触，不该把条挪几个像素。
            // 这里**不能**顺手把原点重设到当前位置再按 0 位移走——那样第一次
            // 越过阈值的移动会被吃掉，条要等下一次鼠标消息才动（表现为拖不动）
            if (!g.moved && (AbsInt(dx) > kDragSlopPx || AbsInt(dy) > kDragSlopPx))
                g.moved = true;
            if (g.moved)
            {
                // 夹到光标所在显示器内：允许整条拖出屏幕的话，松手后 customPos
                // 落在屏外，而后续每帧 OverlayBarShow 因 g.visible 为真不再走
                // PositionWindow，本次录制内就再也拖不回来了
                const RECT area = MonitorRectFor(cur.x, cur.y);
                int nx = g.dragWinOrigin.x + dx;
                int ny = g.dragWinOrigin.y + dy;
                if (nx + g.winW > area.right)  nx = area.right - g.winW;
                if (ny + g.winH > area.bottom) ny = area.bottom - g.winH;
                if (nx < area.left) nx = area.left;
                if (ny < area.top)  ny = area.top;
                SetWindowPos(hwnd, nullptr, nx, ny,
                             0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
            return 0;
        }

        if (!g.trackingLeave)
        {
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
            if (TrackMouseEvent(&tme))
                g.trackingLeave = true;
        }

        const POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        const int hot = HitTest(pt);
        if (hot != g.hot)
        {
            g.hot = hot;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        g.trackingLeave = false;
        if (g.hot >= 0)
        {
            g.hot = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_LBUTTONDBLCLK:
        // 类带 CS_DBLCLKS，双击的第二下会变成 DBLCLK（而不是 DOWN）。
        // 按钮上**必须忽略**它：第一下已经触发过一次动作，再按一次会让
        // 「暂停 → 继续」这类切换在异步回调里被连点两下、状态来回跳。
        // 空白区双击仍按「开始拖动」处理，与单击一致。
        if (HitTest(POINT{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) }) >= 0)
            return 0;
        [[fallthrough]];

    case WM_LBUTTONDOWN:
    {
        const POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        const int hit = HitTest(pt);
        if (hit >= 0)
        {
            g.pressed = hit;
            // 按下也抓捕获：否则在按钮外松手收不到 WM_LBUTTONUP，
            // 会一直停在「按下」态
            SetCapture(hwnd);
            InvalidateRect(hwnd, &g.btnRc[hit], FALSE);
            return 0;
        }

        // 空白区：开始拖动整条
        g.dragging = true;
        g.moved    = false;
        GetCursorPos(&g.dragOrigin);
        RECT wr{};
        GetWindowRect(hwnd, &wr);
        g.dragWinOrigin.x = wr.left;
        g.dragWinOrigin.y = wr.top;
        SetCapture(hwnd);
        return 0;
    }

    case WM_LBUTTONUP:
    {
        const POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };

        if (g.dragging)
        {
            // 先落定位置再释放捕获：ReleaseCapture 会**同步**派发 WM_CAPTURECHANGED，
            // 那个分支会把拖动态清掉，顺序反了就会丢掉刚拖到的位置
            RECT wr{};
            GetWindowRect(hwnd, &wr);
            // 阈值内的微小移动也照样记下：用户确实挪过，松手后不能跳回右上角
            g.hasCustomPos = true;
            g.customPos.x  = wr.left;
            g.customPos.y  = wr.top;
            g.dragging     = false;
            g.moved        = false;
            if (GetCapture() == hwnd)
                ReleaseCapture();
            return 0;
        }

        const int was = g.pressed;
        g.pressed = -1;
        if (GetCapture() == hwnd)
            ReleaseCapture();
        if (was >= 0)
        {
            InvalidateRect(hwnd, &g.btnRc[was], FALSE);
            // 松开时仍停在同一个按钮上才算点击（拖出去再松手 = 取消）
            if (HitTest(pt) == was)
                FireAction(was == BtnPause ? (g.cur.paused ? OverlayAction::Resume
                                                           : OverlayAction::Pause)
                          : was == BtnMic ? OverlayAction::ToggleMicMute
                                          : OverlayAction::Stop);
        }
        return 0;
    }

    case WM_CAPTURECHANGED:
        // 捕获被系统或别的窗口抢走：清掉拖动/按下态，否则会卡在「一直拖着」
        if ((HWND)lParam != hwnd)
        {
            g.dragging = false;
            g.moved    = false;
            if (g.pressed >= 0)
            {
                const int was = g.pressed;
                g.pressed = -1;
                InvalidateRect(hwnd, &g.btnRc[was], FALSE);
            }
        }
        return 0;

    case WM_DPICHANGED:
    {
        const UINT dpi = HIWORD(wParam);
        if (dpi >= 96)
            g.dpi = (int)dpi;
        SizeForDpi(g.dpi, g.winW, g.winH);
        RebuildDpiResources();
        // 不用 lParam 的建议矩形：这条永远贴右上角或用户拖到的位置，
        // 按建议矩形走会被甩到屏幕中间
        PositionWindow();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_CLOSE:
        // 无系统菜单、NOACTIVATE 的窗口正常收不到 WM_CLOSE；
        // 万一收到也只忽略（由调用方决定何时隐藏/销毁）
        return 0;

    case WM_DESTROY:
        // 绝不能走 DefWindowProc：它会 PostQuitMessage，整个程序跟着退出
        g.hwnd    = nullptr;
        g.visible = false;
        return 0;

    case WM_NCDESTROY:
    {
        // 窗口已彻底销毁，此时再释放 GDI 资源，保证没有 DC 还引用着它们
        const LRESULT r = DefWindowProcW(hwnd, msg, wParam, lParam);
        ReleaseBackBuffer();
        ReleaseFonts();
        ReleaseBrushes();
        g.hwnd        = nullptr;
        g.visible     = false;
        g.hasState    = false;
        g.sig         = 0;
        g.hot         = -1;
        g.pressed     = -1;
        g.dragging    = false;
        g.moved       = false;
        g.trackingLeave = false;
        return r;
    }

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

}   // namespace

// ---------------------------------------------------------------------------
// 对外接口
// ---------------------------------------------------------------------------

void OverlayBarInit(HINSTANCE hinst, std::function<void(OverlayAction)> onAction)
{
    if (hinst)
        g.hinst = hinst;
    g.onAction = std::move(onAction);

    // 幂等：窗口已存在时只更新回调，不重建窗口（重建会丢掉拖动后的位置）
    if (IsWindow(g.hwnd))
        return;

    EnsureWindow();   // 失败只记日志；Show 里还会再试一次
}

void OverlayBarShow(const OverlayState& s)
{
    if (!EnsureWindow())
        return;

    const unsigned long long sig     = MakeSignature(s);
    const bool               changed = !g.hasState || sig != g.sig;

    g.cur      = s;
    g.hasState = true;
    g.sig      = sig;
    UpdateButtonState();

    if (!g.visible)
    {
        // 首次显示 / 从隐藏恢复：先定位再显示。
        // SW_SHOWNOACTIVATE：不能把用户正在操作的窗口焦点抢走
        PositionWindow();
        ShowWindow(g.hwnd, SW_SHOWNOACTIVATE);
        g.visible = true;
        // 隐藏期间内容可能已过期，重新显示必须重画一次（不能只靠签名判断）
        InvalidateRect(g.hwnd, nullptr, FALSE);
        UpdateWindow(g.hwnd);
        return;
    }

    if (changed)
        InvalidateRect(g.hwnd, nullptr, FALSE);
}

void OverlayBarHide()
{
    if (!IsWindow(g.hwnd))
        return;

    if (g.dragging)
    {
        g.dragging = false;
        g.moved    = false;
        if (GetCapture() == g.hwnd)
            ReleaseCapture();
    }
    g.hot     = -1;
    g.pressed = -1;

    if (g.visible)
    {
        ShowWindow(g.hwnd, SW_HIDE);
        g.visible = false;
    }
}

void OverlayBarShutdown()
{
    if (IsWindow(g.hwnd))
        DestroyWindow(g.hwnd);   // WM_NCDESTROY 里释放 GDI 资源

    // 兜底（正常路径已在 WM_NCDESTROY 释放干净）
    ReleaseBackBuffer();
    ReleaseFonts();
    ReleaseBrushes();

    g.hwnd          = nullptr;
    g.visible       = false;
    g.hasState      = false;
    g.sig           = 0;
    g.hot           = -1;
    g.pressed       = -1;
    g.dragging      = false;
    g.moved         = false;
    g.trackingLeave = false;
    g.hasCustomPos  = false;
    g.onAction      = nullptr;
}
