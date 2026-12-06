// 录制中的实时标注层实现（P2）
//
// 形态：全屏（虚拟屏）置顶分层窗口，逐像素 alpha 用 UpdateLayeredWindowIndirect
// 上传，GDI+ 负责画笔画与顶部工具条。WGC 抓的是屏幕合成结果，所以标注会实时录进视频。
//
// 两层 32bpp top-down DIB（预乘 alpha BGRA，与 UpdateLayeredWindow 的
// BLENDFUNCTION{AC_SRC_OVER, 255, AC_SRC_ALPHA} 同构）：
//   contentBits  笔画层：已提交的笔画。只在提交 / 清除 / 重建时改写。
//   dispBits     显示层：content 的脏区拷贝 + 未提交笔画预览 + 聚光灯压暗 + 工具条。
// 每帧只把脏矩形从 content 拷进 disp，再只上传脏矩形（prcDirty）；
// 2560x1440 全量上传约 14MB，跟着鼠标走必然掉帧。
//
// 为什么用 Gdiplus::Bitmap 而不是 Graphics(HDC)：GDI+ 只有画到「位图」上才按
// 预乘 alpha 做 SourceOver 并写回 alpha 字节；用 HDC 建 Graphics 走的是 GDI 路径，
// 不保证写 alpha（见 AGENTS.md 那条「通过 HDC 往 32bpp DIB 上做 GDI/GDI+ 合成后
// 必须把 alpha 字节强制置 255」），笔迹会带着底色的 alpha=1，等于看不见。
//
// 空像素的 alpha 必须是 1 而不是 0：分层窗口按像素 alpha 做命中测试，
// alpha=0 的像素会把鼠标消息透传给底下的程序，那样整块屏幕都画不了。
// alpha=1/255 肉眼不可见，但能保证整个窗口都收得到鼠标。
//
// 线程模型：窗口属于主窗口所在线程，消息由主消息循环派发。本模块不自建线程、
// 不自建消息循环、不做阻塞调用。全部状态只在 UI 线程读写，无锁。

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objidl.h>      // gdiplus.h 需要 IStream：WIN32_LEAN_AND_MEAN 下 windows.h 不含 OLE 头
#include <gdiplus.h>
#undef min
#undef max

#include "live_annot.h"
#include "core/log.h"

#include <imm.h>
#include <windowsx.h>    // GET_X_LPARAM / GET_Y_LPARAM
#include <algorithm>
#include <vector>

#pragma comment(lib, "gdiplus.lib")

namespace
{

// ---------------------------------------------------------------------------
// 常量：尺寸/字号一律按 96dpi 书写，运行时经 Scale() 缩放
// ---------------------------------------------------------------------------

const wchar_t kClassName[] = L"CaptureLiveAnnotClass";   // 不与项目其它窗口类重名
const wchar_t kFontFace[]  = L"Microsoft YaHei";

constexpr int kBarH96        = 44;   // 工具条高度
constexpr int kBarPad96      = 10;   // 工具条左右内边距
constexpr int kBarGap96      = 6;    // 相邻按钮间距
constexpr int kBarMargin96   = 16;   // 工具条距屏幕顶边的距离
constexpr int kBarRadius96   = 10;   // 工具条圆角
constexpr int kToolBtnW96    = 52;   // 工具按钮宽（两个汉字）
constexpr int kToolBtnH96    = 30;   // 工具按钮高
constexpr int kBtnRadius96   = 6;    // 工具按钮圆角
constexpr int kSwatch96      = 22;   // 色块直径
constexpr int kSwatchGap96   = 5;    // 色块间距
constexpr int kSep96         = 14;   // 分组之间的额外空隙
constexpr int kFontPx96      = 14;   // 按钮文字字号
constexpr int kStrokePx96    = 3;    // 笔画线宽（显示像素）
constexpr int kSpotRadius96  = 160;  // 聚光灯半径
constexpr BYTE kSpotDark     = 102;  // 聚光灯外围压暗程度（40% 黑）
constexpr BYTE kBarAlpha     = 238;  // 工具条底色不透明度

// 空像素的 alpha：1 而不是 0，见文件头说明（保证整个窗口都能收到鼠标）
constexpr DWORD kEmptyPixel = 0x01000000u;

// 调色板：与截图标注编辑器（annotate.cpp）同源，8 色固定
struct Swatch
{
    COLORREF       rgb;
    const wchar_t* name;
};
const Swatch kPalette[] = {
    { RGB(229, 72, 77),   L"红" },
    { RGB(245, 165, 36),  L"橙" },
    { RGB(255, 214, 10),  L"黄" },
    { RGB(48, 164, 108),  L"绿" },
    { RGB(62, 99, 221),   L"蓝" },
    { RGB(142, 78, 198),  L"紫" },
    { RGB(255, 255, 255), L"白" },
    { RGB(30, 30, 34),    L"黑" },
};
constexpr int kPaletteCount = (int)(sizeof(kPalette) / sizeof(kPalette[0]));
constexpr int kToolCount    = (int)LiveAnnotTool::Count;

const wchar_t kToolLabel[kToolCount][8] = { L"画笔", L"直线", L"矩形", L"椭圆", L"聚光" };

// 配色（与悬浮控制条 / 标注编辑器同源）
constexpr COLORREF kBarBg    = RGB(24, 27, 34);
constexpr COLORREF kBarEdge  = RGB(62, 68, 82);
constexpr COLORREF kBtnBg    = RGB(40, 44, 54);
constexpr COLORREF kBtnHover = RGB(52, 58, 72);
constexpr COLORREF kAccent   = RGB(52, 102, 252);
constexpr COLORREF kTextMain = RGB(240, 242, 246);
constexpr COLORREF kTextDim  = RGB(140, 148, 162);

// 命中编号：与绘制使用同一批矩形
constexpr int kHitNone   = -1;
constexpr int kHitTool0  = 0;                        // [0, kToolCount)
constexpr int kHitColor0 = 10;                       // [10, 10 + kPaletteCount)
constexpr int kHitClear  = 20;
constexpr int kHitExit   = 21;

// Esc 兜底轮询：窗口带 WS_EX_NOACTIVATE，永远拿不到焦点，收不到 WM_KEYDOWN。
// 与框选遮罩同策略：定时器里 GetAsyncKeyState 兜底
constexpr UINT_PTR kEscTimer   = 3;
constexpr UINT     kEscTimerMs = 50;

// 动作异步派发：回调里调用方可能直接 LiveAnnotHide / LiveAnnotShutdown，
// 同步调用会在本窗口过程的栈上销毁窗口
constexpr UINT kMsgAction = WM_APP + 0x61;

// ---------------------------------------------------------------------------
// 状态
// ---------------------------------------------------------------------------

// 一次已提交的笔画（坐标是窗口客户区像素 = 屏幕物理像素）
struct Stroke
{
    LiveAnnotTool      tool  = LiveAnnotTool::Pen;
    COLORREF           color = RGB(229, 72, 77);
    float              width = 3.0f;
    std::vector<POINT> pts;   // 画笔用全程轨迹；直线/矩形/椭圆只用首尾两点
};

struct Ctx
{
    HWND      hwnd  = nullptr;
    HINSTANCE hinst = nullptr;
    std::function<void(LiveAnnotAction)> onAction;
    bool      classRegistered = false;
    bool      visible         = false;

    LiveAnnotState cur{};    // tool / color / strokeCount

    // 窗口矩形（虚拟屏，屏幕坐标）与 DPI
    int vx = 0, vy = 0, vw = 0, vh = 0;
    int dpi = 96;

    // 两层 DIB（预乘 alpha，top-down）
    HBITMAP contentBmp  = nullptr;
    BYTE*   contentBits = nullptr;
    HBITMAP dispBmp     = nullptr;
    BYTE*   dispBits    = nullptr;
    int     bufW = 0, bufH = 0;

    ULONG_PTR gdipToken = 0;
    bool      gdipReady = false;

    std::vector<Stroke> strokes;

    // 当前未提交笔画
    bool   drawing = false;
    Stroke curStroke;

    // 聚光灯
    bool  spotOn = false;
    POINT spotPt{};

    // 工具条（客户区坐标）与命中
    RECT barRc{};
    RECT btnTool[kToolCount]{};
    RECT btnColor[kPaletteCount]{};
    RECT btnClear{};
    RECT btnExit{};
    int  hot     = kHitNone;
    int  pressed = kHitNone;
    bool trackingLeave = false;

    // 脏区与上传
    bool dirtyAny = false;
    RECT dirty{};
    bool needFull = false;

    // Esc 兜底：必须观察到一次抬起才武装（防止上一次按键仍按着就立刻退出）
    bool escArmed = true;

    // 首帧上传只记一次日志（排查「标注层看不见」用）
    bool firstPushLogged = false;
};

Ctx g;

LRESULT CALLBACK LiveAnnotProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------

int Scale(int v)
{
    return MulDiv(v, g.dpi, 96);
}

RECT ClampRect(RECT r)
{
    if (r.left < 0) r.left = 0;
    if (r.top < 0) r.top = 0;
    if (r.right > g.bufW) r.right = g.bufW;
    if (r.bottom > g.bufH) r.bottom = g.bufH;
    return r;
}

bool RectEmpty(const RECT& r)
{
    return r.right <= r.left || r.bottom <= r.top;
}

RECT UnionOf(const RECT& a, const RECT& b)
{
    RECT u{};
    UnionRect(&u, &a, &b);
    return u;
}

// 笔画包围盒：图形按线宽外扩，抗锯齿边缘也要算进去
RECT StrokeBounds(const Stroke& s)
{
    if (s.pts.empty())
        return RECT{ 0, 0, 0, 0 };

    int x0 = INT_MAX, y0 = INT_MAX, x1 = INT_MIN, y1 = INT_MIN;
    for (const POINT& p : s.pts)
    {
        x0 = std::min(x0, (int)p.x);
        y0 = std::min(y0, (int)p.y);
        x1 = std::max(x1, (int)p.x);
        y1 = std::max(y1, (int)p.y);
    }
    const int m = (int)s.width + 3;
    return RECT{ x0 - m, y0 - m, x1 + m + 1, y1 + m + 1 };
}

// 聚光灯圆形的包围盒（外扩 2px 给抗锯齿边缘）
RECT SpotBounds(const POINT& c)
{
    const int r = Scale(kSpotRadius96) + 2;
    return RECT{ c.x - r, c.y - r, c.x + r + 1, c.y + r + 1 };
}

Gdiplus::Color GpColor(COLORREF c, BYTE a)
{
    return Gdiplus::Color(a, GetRValue(c), GetGValue(c), GetBValue(c));
}

void SetupGraphics(Gdiplus::Graphics& gfx)
{
    gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    gfx.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    gfx.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
    gfx.SetCompositingQuality(Gdiplus::CompositingQualityHighQuality);
}

// GDI+ 只在「位图」上做预乘 alpha 合成（见文件头说明）。
// 把 DIB 内存包装成 PixelFormat32bppPARGB 的 Bitmap，Graphics 直接合成进这块内存。
struct GpCanvas
{
    Gdiplus::Bitmap   bmp;
    Gdiplus::Graphics gfx;

    GpCanvas(int w, int h, BYTE* bits, int stride)
        : bmp(w, h, stride, PixelFormat32bppPARGB, bits), gfx(&bmp)
    {
    }
};

void AddRoundRect(Gdiplus::GraphicsPath& path, const RECT& rc, int radius)
{
    Gdiplus::REAL x = (Gdiplus::REAL)rc.left;
    Gdiplus::REAL y = (Gdiplus::REAL)rc.top;
    Gdiplus::REAL w = (Gdiplus::REAL)(rc.right - rc.left);
    Gdiplus::REAL h = (Gdiplus::REAL)(rc.bottom - rc.top);
    Gdiplus::REAL d = (Gdiplus::REAL)(radius * 2);
    if (d > w) d = w;
    if (d > h) d = h;
    if (d < 1.0f)
        d = 1.0f;
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

void DrawCenteredText(Gdiplus::Graphics& gfx, const wchar_t* text, const RECT& rc,
                      Gdiplus::Color color, int px, bool bold)
{
    Gdiplus::FontFamily yahei(kFontFace);
    Gdiplus::FontFamily arial(L"Arial");
    Gdiplus::FontFamily* family = yahei.IsAvailable() ? &yahei : &arial;
    Gdiplus::Font font(family, (Gdiplus::REAL)px,
                       bold ? Gdiplus::FontStyleBold : Gdiplus::FontStyleRegular,
                       Gdiplus::UnitPixel);
    Gdiplus::SolidBrush brush(color);
    Gdiplus::StringFormat fmt;
    fmt.SetAlignment(Gdiplus::StringAlignmentCenter);
    fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    fmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    const Gdiplus::RectF rf((Gdiplus::REAL)rc.left, (Gdiplus::REAL)rc.top,
                            (Gdiplus::REAL)(rc.right - rc.left),
                            (Gdiplus::REAL)(rc.bottom - rc.top));
    gfx.DrawString(text, -1, &font, rf, &fmt, &brush);
}

// ---------------------------------------------------------------------------
// GDI+ 生命周期（跟随显示/隐藏，避免常驻）
// ---------------------------------------------------------------------------

bool GdiplusUp()
{
    if (g.gdipReady)
        return true;
    Gdiplus::GdiplusStartupInput si;
    if (Gdiplus::GdiplusStartup(&g.gdipToken, &si, nullptr) != Gdiplus::Ok)
    {
        g.gdipToken = 0;
        LOG_ERR(L"实时标注: GDI+ 初始化失败");
        return false;
    }
    g.gdipReady = true;
    return true;
}

void GdiplusDown()
{
    if (!g.gdipReady)
        return;
    Gdiplus::GdiplusShutdown(g.gdipToken);
    g.gdipToken = 0;
    g.gdipReady = false;
}

// ---------------------------------------------------------------------------
// 绘制：笔画 / 聚光灯 / 工具条
// ---------------------------------------------------------------------------

void DrawOp(Gdiplus::Graphics& gfx, const Stroke& s)
{
    if (s.pts.empty())
        return;

    const Gdiplus::Color col = GpColor(s.color, 255);
    Gdiplus::Pen pen(col, s.width);
    pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapRound);
    pen.SetLineJoin(Gdiplus::LineJoinRound);

    if (s.tool == LiveAnnotTool::Pen)
    {
        // 单击（只有一个点）也要看得见：落一个圆点。
        // 松手时会把同一点再追加一次，故「所有点重合」也按单点处理——
        // 否则退化成零长度线段，GDI+ 不保证出图，落点会在松手后消失
        bool allSame = true;
        for (size_t i = 1; i < s.pts.size(); ++i)
        {
            if (s.pts[i].x != s.pts[0].x || s.pts[i].y != s.pts[0].y)
            {
                allSame = false;
                break;
            }
        }
        if (s.pts.size() == 1 || allSame)
        {
            const Gdiplus::REAL r = s.width * 0.5f;
            Gdiplus::SolidBrush br(col);
            gfx.FillEllipse(&br, (Gdiplus::REAL)s.pts[0].x - r, (Gdiplus::REAL)s.pts[0].y - r,
                            r * 2, r * 2);
            return;
        }
        std::vector<Gdiplus::PointF> gp;
        gp.reserve(s.pts.size());
        for (const POINT& p : s.pts)
            gp.push_back(Gdiplus::PointF((Gdiplus::REAL)p.x, (Gdiplus::REAL)p.y));
        gfx.DrawLines(&pen, gp.data(), (INT)gp.size());
        return;
    }

    if (s.pts.size() < 2)
        return;

    const POINT a = s.pts.front();
    const POINT b = s.pts.back();
    switch (s.tool)
    {
    case LiveAnnotTool::Line:
        // 显式 (INT)：DrawLine 的 INT / REAL 重载会报 C2668 不明确（见 AGENTS.md）
        gfx.DrawLine(&pen, (INT)a.x, (INT)a.y, (INT)b.x, (INT)b.y);
        break;

    case LiveAnnotTool::Rect:
    {
        const int x0 = std::min((int)a.x, (int)b.x);
        const int y0 = std::min((int)a.y, (int)b.y);
        const int x1 = std::max((int)a.x, (int)b.x);
        const int y1 = std::max((int)a.y, (int)b.y);
        gfx.DrawRectangle(&pen, x0, y0, std::max(1, x1 - x0), std::max(1, y1 - y0));
        break;
    }

    case LiveAnnotTool::Ellipse:
    {
        const int x0 = std::min((int)a.x, (int)b.x);
        const int y0 = std::min((int)a.y, (int)b.y);
        const int x1 = std::max((int)a.x, (int)b.x);
        const int y1 = std::max((int)a.y, (int)b.y);
        gfx.DrawEllipse(&pen, x0, y0, std::max(1, x1 - x0), std::max(1, y1 - y0));
        break;
    }

    default:
        break;
    }
}

// 聚光灯：整块压暗，只有鼠标周围半径内保持原样。
// 路径用 even-odd（GDI+ 默认 FillModeAlternate）：矩形 + 内部圆形 = 圆内不填充。
void DrawSpotlight(Gdiplus::Graphics& gfx)
{
    if (!g.spotOn)
        return;

    const int r = Scale(kSpotRadius96);
    Gdiplus::GraphicsPath path;
    path.AddRectangle(Gdiplus::RectF(0.0f, 0.0f, (Gdiplus::REAL)g.bufW, (Gdiplus::REAL)g.bufH));
    path.StartFigure();
    path.AddEllipse(Gdiplus::RectF((Gdiplus::REAL)(g.spotPt.x - r), (Gdiplus::REAL)(g.spotPt.y - r),
                                   (Gdiplus::REAL)(r * 2), (Gdiplus::REAL)(r * 2)));
    Gdiplus::SolidBrush dark(Gdiplus::Color(kSpotDark, 0, 0, 0));
    gfx.FillPath(&dark, &path);
}

void DrawToolbar(Gdiplus::Graphics& gfx)
{
    if (RectEmpty(g.barRc))
        return;

    // ---- 背景 + 描边 ----
    Gdiplus::GraphicsPath path;
    AddRoundRect(path, g.barRc, Scale(kBarRadius96));
    Gdiplus::SolidBrush bg(GpColor(kBarBg, kBarAlpha));
    gfx.FillPath(&bg, &path);
    Gdiplus::Pen edge(GpColor(kBarEdge, 255), 1.0f);
    gfx.DrawPath(&edge, &path);

    // ---- 工具按钮 ----
    const int radius = Scale(kBtnRadius96);
    for (int i = 0; i < kToolCount; ++i)
    {
        const bool selected = (int)g.cur.tool == i;
        const bool hot      = (g.hot == kHitTool0 + i);
        const COLORREF fill = selected ? kAccent : (hot ? kBtnHover : kBtnBg);

        Gdiplus::GraphicsPath bp;
        AddRoundRect(bp, g.btnTool[i], radius);
        Gdiplus::SolidBrush br(GpColor(fill, 255));
        gfx.FillPath(&br, &bp);

        DrawCenteredText(gfx, kToolLabel[i], g.btnTool[i],
                         selected ? Gdiplus::Color(255, 255, 255, 255) : GpColor(kTextMain, 255),
                         Scale(kFontPx96), selected);
    }

    // ---- 调色板 ----
    for (int i = 0; i < kPaletteCount; ++i)
    {
        const RECT& rc = g.btnColor[i];
        const Gdiplus::REAL cx = (Gdiplus::REAL)(rc.left + rc.right) * 0.5f;
        const Gdiplus::REAL cy = (Gdiplus::REAL)(rc.top + rc.bottom) * 0.5f;
        const Gdiplus::REAL rr = (Gdiplus::REAL)(rc.right - rc.left) * 0.5f;

        // 选中环画在色块外侧，不盖住颜色本身
        if (i == g.cur.color)
        {
            Gdiplus::Pen ring(GpColor(kAccent, 255), 2.0f);
            gfx.DrawEllipse(&ring, cx - rr - 1.0f, cy - rr - 1.0f, (rr + 1.0f) * 2,
                            (rr + 1.0f) * 2);
        }
        else if (g.hot == kHitColor0 + i)
        {
            Gdiplus::Pen ring(GpColor(kTextDim, 255), 1.0f);
            gfx.DrawEllipse(&ring, cx - rr - 1.0f, cy - rr - 1.0f, (rr + 1.0f) * 2,
                            (rr + 1.0f) * 2);
        }

        Gdiplus::SolidBrush sw(GpColor(kPalette[i].rgb, 255));
        gfx.FillEllipse(&sw, cx - rr, cy - rr, rr * 2, rr * 2);

        // 每个色块都描一圈浅边：黑色块在深色工具条上否则几乎看不见
        if (i != g.cur.color && g.hot != kHitColor0 + i)
        {
            Gdiplus::Pen outline(GpColor(kBarEdge, 255), 1.0f);
            gfx.DrawEllipse(&outline, cx - rr, cy - rr, rr * 2, rr * 2);
        }
    }

    // ---- 清除 / 退出 ----
    const struct
    {
        const RECT*    rc;
        const wchar_t* label;
        int            hit;
        bool           enabled;
    } tail[] = {
        { &g.btnClear, L"清除", kHitClear, !g.strokes.empty() },
        { &g.btnExit,  L"退出", kHitExit,  true },
    };

    for (const auto& item : tail)
    {
        const bool hot = (g.hot == item.hit);
        Gdiplus::GraphicsPath bp;
        AddRoundRect(bp, *item.rc, radius);
        Gdiplus::SolidBrush br(GpColor(hot && item.enabled ? kBtnHover : kBtnBg, 255));
        gfx.FillPath(&br, &bp);
        DrawCenteredText(gfx, item.label, *item.rc,
                         GpColor(item.enabled ? kTextMain : kTextDim, 255),
                         Scale(kFontPx96), false);
    }
}

// ---------------------------------------------------------------------------
// DIB 缓冲
// ---------------------------------------------------------------------------

void ReleaseBuffers()
{
    if (g.contentBmp)
    {
        DeleteObject(g.contentBmp);
        g.contentBmp = nullptr;
    }
    if (g.dispBmp)
    {
        DeleteObject(g.dispBmp);
        g.dispBmp = nullptr;
    }
    g.contentBits = nullptr;
    g.dispBits    = nullptr;
    g.bufW        = 0;
    g.bufH        = 0;
}

bool CreateLayerBitmap(int w, int h, HBITMAP& bmp, BYTE** bits)
{
    BITMAPINFO bi{};
    bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth       = (LONG)w;
    bi.bmiHeader.biHeight      = -(LONG)h;   // top-down：首行即画面顶部，与客户区坐标同向
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    HDC screen = GetDC(nullptr);
    if (!screen)
        return false;

    void* raw = nullptr;
    bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &raw, nullptr, 0);
    ReleaseDC(nullptr, screen);

    if (!bmp || !raw)
    {
        if (bmp)
            DeleteObject(bmp);
        bmp = nullptr;
        return false;
    }
    *bits = (BYTE*)raw;
    return true;
}

bool EnsureBuffers()
{
    if (g.dispBits && g.contentBits && g.bufW == g.vw && g.bufH == g.vh)
        return true;

    ReleaseBuffers();
    if (g.vw <= 0 || g.vh <= 0)
        return false;

    if (!CreateLayerBitmap(g.vw, g.vh, g.contentBmp, &g.contentBits) ||
        !CreateLayerBitmap(g.vw, g.vh, g.dispBmp, &g.dispBits))
    {
        ReleaseBuffers();
        LOG_ERR(L"实时标注: 创建分层位图失败 %dx%d", g.vw, g.vh);
        return false;
    }
    g.bufW = g.vw;
    g.bufH = g.vh;
    return true;
}

// 清成「几乎全透明但保留命中」的底色（alpha=1，见文件头说明）
void FillTransparent()
{
    if (!g.contentBits)
        return;
    DWORD* p = (DWORD*)g.contentBits;
    const size_t n = (size_t)g.bufW * g.bufH;
    for (size_t i = 0; i < n; ++i)
        p[i] = kEmptyPixel;
}

// 把已提交的笔画全部重画进笔画层（清空 / 重建时用）
void RebuildContent()
{
    if (!g.contentBits)
        return;
    FillTransparent();
    if (!g.gdipReady || g.strokes.empty())
        return;

    GpCanvas canvas(g.bufW, g.bufH, g.contentBits, g.bufW * 4);
    SetupGraphics(canvas.gfx);
    for (const Stroke& s : g.strokes)
        DrawOp(canvas.gfx, s);
}

// ---------------------------------------------------------------------------
// 脏区与上传
// ---------------------------------------------------------------------------

void MarkDirty(const RECT& r)
{
    RECT c = ClampRect(r);
    if (RectEmpty(c))
        return;
    if (!g.dirtyAny)
    {
        g.dirty    = c;
        g.dirtyAny = true;
        return;
    }
    g.dirty = UnionOf(g.dirty, c);
}

void MarkDirtyAll()
{
    MarkDirty(RECT{ 0, 0, g.bufW, g.bufH });
    g.needFull = true;
}

// 脏区从笔画层拷到显示层（两者都是预乘 alpha，整字节搬运即可，不做任何混合）
void CopyDirty(const RECT& rc)
{
    if (!g.dispBits || !g.contentBits)
        return;
    const size_t stride   = (size_t)g.bufW * 4;
    const size_t rowBytes = (size_t)(rc.right - rc.left) * 4;
    for (int y = rc.top; y < rc.bottom; ++y)
    {
        const BYTE* s = g.contentBits + (size_t)y * stride + (size_t)rc.left * 4;
        BYTE*       d = g.dispBits + (size_t)y * stride + (size_t)rc.left * 4;
        memcpy(d, s, rowBytes);
    }
}

// 把脏区从笔画层合成到显示层（预览 / 聚光灯 / 工具条都只作用在脏区内）
void Compose(const RECT& rc)
{
    if (!g.dispBits || RectEmpty(rc))
        return;

    CopyDirty(rc);
    if (!g.gdipReady)
        return;

    // canvas 在作用域结束时析构（Graphics 析构会 Flush），之后才能上传
    GpCanvas canvas(g.bufW, g.bufH, g.dispBits, g.bufW * 4);
    if (canvas.bmp.GetLastStatus() != Gdiplus::Ok)
    {
        LOG_ERR(L"实时标注: PARGB 位图包装失败 status=%d", (int)canvas.bmp.GetLastStatus());
        return;
    }

    SetupGraphics(canvas.gfx);
    canvas.gfx.SetClip(Gdiplus::Rect(rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top));

    if (g.drawing && g.curStroke.tool != LiveAnnotTool::Spotlight)
        DrawOp(canvas.gfx, g.curStroke);
    if (g.cur.tool == LiveAnnotTool::Spotlight)
        DrawSpotlight(canvas.gfx);
    DrawToolbar(canvas.gfx);
}

bool PushLayer(const RECT& rc, bool full)
{
    if (!g.dispBits || !IsWindow(g.hwnd) || RectEmpty(rc))
        return false;

    HDC screen = GetDC(nullptr);
    if (!screen)
        return false;

    BLENDFUNCTION bf{};
    bf.BlendOp             = AC_SRC_OVER;
    bf.SourceConstantAlpha = 255;
    bf.AlphaFormat         = AC_SRC_ALPHA;   // 逐像素 alpha，DIB 为预乘 alpha

    // 关键：pptDst / psize 必须传 NULL。传脏矩形的位置与尺寸会被当成
    // 「窗口的新位置与新尺寸」，每帧跟着鼠标把窗口缩成一小块。
    // 位置与尺寸在创建/显示时已定好，这里只换像素。
    POINT dst{ g.vx, g.vy };      // 窗口位置/尺寸每次都显式给（NULL 在首帧不生效）
    POINT src{ 0, 0 };
    SIZE  sz{ g.vw, g.vh };
    RECT  dirtyRc = rc;

    UPDATELAYEREDWINDOWINFO info{};
    info.cbSize   = sizeof(info);
    info.hdcDst   = screen;
    info.pptDst   = &dst;
    info.psize    = &sz;
    info.hdcSrc   = nullptr;   // 必须由 hdcSrc 提供：改用位图句柄不合法
    info.pptSrc   = &src;
    info.crKey    = 0;
    info.pblend   = &bf;
    info.dwFlags  = ULW_ALPHA;
    info.prcDirty = full ? nullptr : &dirtyRc;

    // UpdateLayeredWindowIndirect 要求 hdcSrc 有效：把 DIB 选进一个临时 DC
    HDC srcDC = CreateCompatibleDC(screen);
    HGDIOBJ oldBmp = nullptr;
    if (srcDC)
        oldBmp = SelectObject(srcDC, g.dispBmp);
    info.hdcSrc = srcDC;

    const BOOL ok = srcDC ? UpdateLayeredWindowIndirect(g.hwnd, &info) : FALSE;
    if (!ok)
        LOG_ERR(L"实时标注: 上传失败 rect=(%d,%d,%d,%d) err=%lu",
                (int)rc.left, (int)rc.top, (int)rc.right, (int)rc.bottom, GetLastError());

    if (srcDC)
    {
        if (oldBmp)
            SelectObject(srcDC, oldBmp);
        DeleteDC(srcDC);
    }
    ReleaseDC(nullptr, screen);

    // 首帧上传成功记一条：这是排查「标注层看不见」的唯一线索——能区分
    // 「像素没推上去」与「推上去了但被别的置顶窗口盖住」
    if (ok && !g.firstPushLogged)
    {
        g.firstPushLogged = true;
        // 顺便把工具条中心像素打出来：能区分「像素本身就是透明的」与「上传后没显示」
        DWORD px = 0;
        const int cx = (g.barRc.left + g.barRc.right) / 2;
        const int cy = (g.barRc.top + g.barRc.bottom) / 2;
        if (g.dispBits && cx >= 0 && cx < g.bufW && cy >= 0 && cy < g.bufH)
            px = ((DWORD*)g.dispBits)[(size_t)cy * g.bufW + cx];
        LOG_INFO(L"实时标注: 首帧已上传 %dx%d @(%d,%d) full=%d bar=(%d,%d,%d,%d) px=0x%08lX",
                 g.vw, g.vh, g.vx, g.vy, full ? 1 : 0,
                 (int)g.barRc.left, (int)g.barRc.top, (int)g.barRc.right, (int)g.barRc.bottom,
                 (unsigned long)px);
    }
    return ok != FALSE;
}

void Flush()
{
    if (!g.dirtyAny || !g.dispBits)
        return;
    RECT rc = ClampRect(g.dirty);
    g.dirtyAny = false;
    if (RectEmpty(rc))
        return;

    Compose(rc);
    PushLayer(rc, g.needFull);
    g.needFull = false;
}

// ---------------------------------------------------------------------------
// 工具条布局与命中
// ---------------------------------------------------------------------------

void LayoutToolbar()
{
    const int pad   = Scale(kBarPad96);
    const int gap   = Scale(kBarGap96);
    const int btnW  = Scale(kToolBtnW96);
    const int btnH  = Scale(kToolBtnH96);
    const int sw    = Scale(kSwatch96);
    const int swGap = Scale(kSwatchGap96);
    const int sep   = Scale(kSep96);
    const int barH  = Scale(kBarH96);

    const int rowY = (barH - btnH) / 2;
    const int swY  = (barH - sw) / 2;

    int x = pad;
    for (int i = 0; i < kToolCount; ++i)
    {
        g.btnTool[i] = RECT{ x, rowY, x + btnW, rowY + btnH };
        x += btnW + gap;
    }
    x += sep / 2;

    for (int i = 0; i < kPaletteCount; ++i)
    {
        g.btnColor[i] = RECT{ x, swY, x + sw, swY + sw };
        x += sw + swGap;
    }
    x += sep / 2;

    g.btnClear = RECT{ x, rowY, x + btnW, rowY + btnH };
    x += btnW + gap;
    g.btnExit  = RECT{ x, rowY, x + btnW, rowY + btnH };
    x += btnW;

    const int barW = x + pad;
    const int barX = (g.vw - barW) / 2;
    const int barY = Scale(kBarMargin96);
    g.barRc = RECT{ barX, barY, barX + barW, barY + barH };

    // 所有控件矩形整体平移到工具条位置（绘制与命中共用同一份）
    for (int i = 0; i < kToolCount; ++i)
        OffsetRect(&g.btnTool[i], barX, barY);
    for (int i = 0; i < kPaletteCount; ++i)
        OffsetRect(&g.btnColor[i], barX, barY);
    OffsetRect(&g.btnClear, barX, barY);
    OffsetRect(&g.btnExit, barX, barY);
}

// 命中测试（客户区坐标）：返回 kHitNone 表示「不在任何控件上」
int HitTest(const POINT& pt)
{
    for (int i = 0; i < kToolCount; ++i)
        if (PtInRect(&g.btnTool[i], pt))
            return kHitTool0 + i;
    for (int i = 0; i < kPaletteCount; ++i)
        if (PtInRect(&g.btnColor[i], pt))
            return kHitColor0 + i;
    if (PtInRect(&g.btnClear, pt))
        return g.strokes.empty() ? kHitNone : kHitClear;
    if (PtInRect(&g.btnExit, pt))
        return kHitExit;
    return kHitNone;
}

// 工具条整块都不该落笔（包括按钮之间的空隙与圆角外的角落）
bool InToolbar(const POINT& pt)
{
    return PtInRect(&g.barRc, pt) != FALSE;
}

// ---------------------------------------------------------------------------
// 窗口
// ---------------------------------------------------------------------------

// 目标矩形：优先覆盖整个虚拟屏（多屏也能画）；面积过大时退回光标所在显示器，
// 免得为两三块 4K 屏各留两份 33MB 的 DIB
void ComputeTarget()
{
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);

    const long long area = (long long)vw * vh;
    if (vw > 0 && vh > 0 && area > 0 && area <= 40000000LL)
    {
        g.vx = vx;
        g.vy = vy;
        g.vw = vw;
        g.vh = vh;
        return;
    }

    POINT cursor{};
    GetCursorPos(&cursor);
    HMONITOR mon = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    if (mon && GetMonitorInfoW(mon, &mi))
    {
        g.vx = mi.rcMonitor.left;
        g.vy = mi.rcMonitor.top;
        g.vw = mi.rcMonitor.right - mi.rcMonitor.left;
        g.vh = mi.rcMonitor.bottom - mi.rcMonitor.top;
        return;
    }

    g.vx = 0;
    g.vy = 0;
    g.vw = GetSystemMetrics(SM_CXSCREEN);
    g.vh = GetSystemMetrics(SM_CYSCREEN);
}

bool EnsureClass()
{
    if (g.classRegistered)
        return true;

    WNDCLASSEXW wc{ sizeof(wc) };
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = LiveAnnotProc;
    wc.hInstance     = g.hinst ? g.hinst : GetModuleHandleW(nullptr);
    wc.hCursor       = LoadCursorW(nullptr, IDC_CROSS);
    wc.lpszClassName = kClassName;
    // 不设 hbrBackground：分层窗口全部内容由 UpdateLayeredWindow 提供

    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        return false;

    g.classRegistered = true;
    return true;
}

bool EnsureWindow()
{
    ComputeTarget();
    if (g.vw <= 0 || g.vh <= 0)
        return false;

    if (IsWindow(g.hwnd))
    {
        RECT wr{};
        GetWindowRect(g.hwnd, &wr);
        if (wr.left != g.vx || wr.top != g.vy || (wr.right - wr.left) != g.vw ||
            (wr.bottom - wr.top) != g.vh)
        {
            // 分辨率 / 显示器布局变了：窗口与 DIB 一起重建
            ReleaseBuffers();
            SetWindowPos(g.hwnd, HWND_TOPMOST, g.vx, g.vy, g.vw, g.vh, SWP_NOACTIVATE);
        }
        const UINT dpi = GetDpiForWindow(g.hwnd);
        if (dpi >= 96 && (int)dpi != g.dpi)
        {
            g.dpi = (int)dpi;
            LayoutToolbar();
            MarkDirtyAll();
        }
        return true;
    }

    if (!EnsureClass())
    {
        LOG_ERR(L"实时标注: 注册窗口类失败(0x%08lX)", GetLastError());
        return false;
    }

    // 先用系统 DPI 给个初值，窗口建好后以 GetDpiForWindow 为准（混合缩放多屏）
    HDC ref = GetDC(nullptr);
    g.dpi = ref ? GetDeviceCaps(ref, LOGPIXELSY) : 96;
    if (ref)
        ReleaseDC(nullptr, ref);
    if (g.dpi < 96)
        g.dpi = 96;

    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
        kClassName, L"Capture 实时标注", WS_POPUP,
        g.vx, g.vy, g.vw, g.vh, nullptr, nullptr,
        g.hinst ? g.hinst : GetModuleHandleW(nullptr), nullptr);
    if (!hwnd)
    {
        LOG_ERR(L"实时标注: 创建窗口失败(0x%08lX)", GetLastError());
        return false;
    }
    g.hwnd = hwnd;

    // 本窗口不输入文字：解绑 IMM（第三方输入法在陌生窗口取焦点时 TSF 侧崩溃，见 AGENTS.md）
    ImmAssociateContext(hwnd, nullptr);

    const UINT dpi = GetDpiForWindow(hwnd);
    if (dpi >= 96)
        g.dpi = (int)dpi;

    LayoutToolbar();
    LOG_INFO(L"实时标注: 窗口已创建 %dx%d @(%d,%d) dpi=%d", g.vw, g.vh, g.vx, g.vy, g.dpi);
    return true;
}

// ---------------------------------------------------------------------------
// 动作派发与样式
// ---------------------------------------------------------------------------

void FireAction(LiveAnnotAction action)
{
    if (!IsWindow(g.hwnd))
        return;
    PostMessageW(g.hwnd, kMsgAction, (WPARAM)action, 0);
}

void SetTool(LiveAnnotTool tool, bool notify)
{
    const int v = (int)tool;
    if (v < 0 || v >= kToolCount)
        return;
    if (g.cur.tool == tool)
        return;

    const bool wasSpot = (g.cur.tool == LiveAnnotTool::Spotlight);
    g.cur.tool = tool;
    if (wasSpot || tool == LiveAnnotTool::Spotlight)
    {
        // 进/出聚光灯：整屏压暗或恢复，只能整屏重传
        g.spotOn = (tool == LiveAnnotTool::Spotlight);
        if (g.spotOn)
        {
            POINT cursor{};
            GetCursorPos(&cursor);
            g.spotPt = POINT{ cursor.x - g.vx, cursor.y - g.vy };
        }
        MarkDirtyAll();
    }
    else
    {
        MarkDirty(g.barRc);
    }
    if (notify)
        FireAction(LiveAnnotAction::ToolChanged);
}

void SetColor(int index, bool notify)
{
    if (index < 0 || index >= kPaletteCount || g.cur.color == index)
        return;
    g.cur.color = index;
    MarkDirty(g.barRc);
    if (notify)
        FireAction(LiveAnnotAction::ToolChanged);
}

COLORREF CurrentColor()
{
    const int i = (g.cur.color >= 0 && g.cur.color < kPaletteCount) ? g.cur.color : 0;
    return kPalette[i].rgb;
}

void StartStroke(const POINT& pt)
{
    g.drawing   = true;
    g.curStroke = Stroke{};
    g.curStroke.tool  = g.cur.tool;
    g.curStroke.color = CurrentColor();
    g.curStroke.width = (float)Scale(kStrokePx96);
    g.curStroke.pts.push_back(pt);
    MarkDirty(StrokeBounds(g.curStroke));
}

void ExtendStroke(const POINT& pt)
{
    if (!g.drawing || g.curStroke.pts.empty())
        return;
    // 脏区必须覆盖「整条笔画」：Compose 只按脏区从 content 层（未提交笔迹）重合成，
    // 上一帧画出的预览线段只有落在脏区里才会被恢复成干净底图。只标新线段会在
    // 屏幕上留下整条拖尾（试过，长笔画尤其明显）。
    // 代价是长笔画时脏区趋近全屏，故这里还做一次抽稀：相邻采样点距离小于
    // 半个线宽时直接丢弃——既减少点数（重画成本 O(n)），也让脏区增长更慢
    const POINT prev = g.curStroke.pts.back();
    const float minStep = g.curStroke.width * 0.5f;
    const int dx = pt.x - prev.x, dy = pt.y - prev.y;
    if ((float)(dx * dx + dy * dy) < minStep * minStep)
        return;

    const RECT before = StrokeBounds(g.curStroke);
    g.curStroke.pts.push_back(pt);
    MarkDirty(UnionOf(before, StrokeBounds(g.curStroke)));
}

void CommitStroke()
{
    if (!g.drawing)
        return;
    g.drawing = false;
    if (g.curStroke.pts.empty())
        return;

    // 笔画数上限：超过后丢最旧一笔并整层重建。长时间连续标注（会议演示）下
    // strokes 会无限增长，RebuildContent 的成本随笔画数线性上升，最终卡顿；
    // 内存也会一直涨。上限取得足够大，正常一场讲解远远到不了
    constexpr size_t kMaxStrokes = 256;
    bool dropped = false;
    while (g.strokes.size() >= kMaxStrokes)
    {
        g.strokes.erase(g.strokes.begin());
        dropped = true;
    }

    const RECT bounds = StrokeBounds(g.curStroke);
    g.strokes.push_back(g.curStroke);

    // 提交后画进笔画层；显示层随后按脏区从笔画层重合成，预览与正式笔迹完全一致
    if (g.gdipReady && g.contentBits)
    {
        if (dropped)
        {
            // 有笔画被丢弃：整层重画（只会在极长标注时发生）。
            // RebuildContent 已经把这根新笔画一起画进去了，不能再单独画一次 ——
            // 半透明的高亮笔叠加两次会明显变深，与预览不一致
            RebuildContent();
        }
        else
        {
            GpCanvas canvas(g.bufW, g.bufH, g.contentBits, g.bufW * 4);
            SetupGraphics(canvas.gfx);
            DrawOp(canvas.gfx, g.strokes.back());
        }
    }
    MarkDirty(bounds);
    g.curStroke = Stroke{};
}

void UpdateSpotlight(const POINT& pt)
{
    if (g.cur.tool != LiveAnnotTool::Spotlight)
        return;
    if (g.spotOn && g.spotPt.x == pt.x && g.spotPt.y == pt.y)
        return;
    const RECT before = g.spotOn ? SpotBounds(g.spotPt) : RECT{ 0, 0, 0, 0 };
    g.spotOn = true;
    g.spotPt = pt;
    MarkDirty(UnionOf(before, SpotBounds(pt)));
}

// ---------------------------------------------------------------------------
// 窗口过程
// ---------------------------------------------------------------------------

void HideInternal();

LRESULT CALLBACK LiveAnnotProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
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
        // 点击标注层不抢焦点：用户可能正在全屏程序/游戏里
        return MA_NOACTIVATE;

    case kMsgAction:
        if (g.onAction)
            g.onAction((LiveAnnotAction)wParam);
        return 0;

    case WM_TIMER:
        if (wParam == kEscTimer)
        {
            // 窗口拿不到焦点，Esc 只能轮询。必须先观察到一次抬起才武装，
            // 否则上一次按下的 Esc 会让重新显示立刻退出
            const bool down = (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0;
            if (!g.escArmed)
            {
                if (!down)
                    g.escArmed = true;
            }
            else if (down)
            {
                // 只发一次：调用方处理完会 Hide，若它没 hide 也不该每 50ms 重复轰炸
                g.escArmed = false;
                FireAction(LiveAnnotAction::Exit);
            }
            return 0;
        }
        break;

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE)
        {
            FireAction(LiveAnnotAction::Exit);
            return 0;
        }
        break;

    case WM_PAINT:
    {
        // 内容全部由 UpdateLayeredWindowIndirect 推送，这里只清掉更新区
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_MOUSEMOVE:
    {
        const POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };

        if (!g.trackingLeave)
        {
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
            if (TrackMouseEvent(&tme))
                g.trackingLeave = true;
        }

        if (g.drawing)
        {
            ExtendStroke(pt);
            Flush();
            return 0;
        }

        if (g.cur.tool == LiveAnnotTool::Spotlight)
        {
            UpdateSpotlight(pt);
            Flush();
        }

        const int hot = HitTest(pt);
        if (hot != g.hot)
        {
            g.hot = hot;
            MarkDirty(g.barRc);
            Flush();
        }

        SetCursor(LoadCursorW(nullptr, InToolbar(pt) ? IDC_ARROW : IDC_CROSS));
        return 0;
    }

    case WM_MOUSELEAVE:
        g.trackingLeave = false;
        if (g.hot != kHitNone)
        {
            g.hot = kHitNone;
            MarkDirty(g.barRc);
            Flush();
        }
        return 0;

    case WM_LBUTTONDOWN:
    {
        const POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        const int hit = HitTest(pt);

        if (hit != kHitNone)
        {
            g.pressed = hit;
            SetCapture(hwnd);
            MarkDirty(g.barRc);
            Flush();
            return 0;
        }

        // 工具条区域（含按钮之间的空隙、圆角外的角落）不落笔
        if (InToolbar(pt))
            return 0;

        if (g.cur.tool == LiveAnnotTool::Spotlight)
        {
            UpdateSpotlight(pt);
            Flush();
            return 0;
        }

        StartStroke(pt);
        SetCapture(hwnd);
        Flush();
        return 0;
    }

    case WM_LBUTTONUP:
    {
        const POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };

        if (g.drawing)
        {
            ExtendStroke(pt);
            CommitStroke();
            if (GetCapture() == hwnd)
                ReleaseCapture();
            Flush();
            return 0;
        }

        const int was = g.pressed;
        g.pressed = kHitNone;
        if (GetCapture() == hwnd)
            ReleaseCapture();

        if (was != kHitNone && HitTest(pt) == was)
        {
            // 松开时仍停在同一个控件上才算点击
            if (was >= kHitTool0 && was < kHitTool0 + kToolCount)
            {
                SetTool((LiveAnnotTool)(was - kHitTool0), true);
            }
            else if (was >= kHitColor0 && was < kHitColor0 + kPaletteCount)
            {
                SetColor(was - kHitColor0, true);
            }
            else if (was == kHitClear)
            {
                g.strokes.clear();
                RebuildContent();
                MarkDirtyAll();
                FireAction(LiveAnnotAction::Clear);
            }
            else if (was == kHitExit)
            {
                FireAction(LiveAnnotAction::Exit);
            }
        }
        Flush();
        return 0;
    }

    case WM_RBUTTONDOWN:
        // 右键退出（与框选遮罩一致）
        FireAction(LiveAnnotAction::Exit);
        return 0;

    case WM_CAPTURECHANGED:
        // 只有「确实有东西要收尾」才整屏重合成。本窗口在一次落笔/点按钮结束后
        // 会自己 ReleaseCapture，系统随即同步派发本消息且 lParam == NULL，
        // 若不判状态，每次松手都会做一遍全屏 memcpy + GDI+ 重合成 + 全量上传
        //（4K 多屏下一次数十毫秒），与「只推脏矩形」的设计直接相悖
        if ((HWND)lParam != hwnd && (g.drawing || g.pressed != kHitNone))
        {
            g.drawing   = false;
            g.pressed   = kHitNone;
            g.curStroke = Stroke{};
            MarkDirtyAll();
            Flush();
        }
        return 0;

    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT)
        {
            POINT pt{};
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            SetCursor(LoadCursorW(nullptr, InToolbar(pt) ? IDC_ARROW : IDC_CROSS));
            return TRUE;
        }
        break;

    case WM_DPICHANGED:
    {
        const UINT dpi = HIWORD(wParam);
        if (dpi >= 96)
            g.dpi = (int)dpi;
        LayoutToolbar();
        MarkDirtyAll();
        Flush();
        return 0;
    }

    case WM_DISPLAYCHANGE:
        // 分辨率变化：重算目标矩形与缓冲，笔画按新坐标重建
        if (g.visible && EnsureWindow())
        {
            EnsureBuffers();
            LayoutToolbar();
            RebuildContent();
            MarkDirtyAll();
            Flush();
        }
        return 0;

    case WM_CLOSE:
        // 无系统菜单、NOACTIVATE 的窗口正常收不到；万一收到也不销毁
        return 0;

    case WM_DESTROY:
        // 绝不能走 DefWindowProc：它会 PostQuitMessage，整个程序跟着退出
        KillTimer(hwnd, kEscTimer);
        g.hwnd    = nullptr;
        g.visible = false;
        return 0;

    case WM_NCDESTROY:
    {
        // 窗口已彻底销毁，此时再释放 DIB，保证没有引用
        const LRESULT r = DefWindowProcW(hwnd, msg, wParam, lParam);
        ReleaseBuffers();
        GdiplusDown();
        g.hwnd     = nullptr;
        g.visible  = false;
        g.drawing  = false;
        g.pressed  = kHitNone;
        g.hot      = kHitNone;
        g.dirtyAny = false;
        g.needFull = false;
        g.strokes.clear();
        return r;
    }

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ---------------------------------------------------------------------------
// 显示 / 隐藏
// ---------------------------------------------------------------------------

void HideInternal()
{
    if (IsWindow(g.hwnd))
    {
        KillTimer(g.hwnd, kEscTimer);
        if (GetCapture() == g.hwnd)
            ReleaseCapture();
        if (g.visible)
            ShowWindow(g.hwnd, SW_HIDE);
    }

    g.visible   = false;
    g.drawing   = false;
    g.spotOn    = false;
    g.pressed   = kHitNone;
    g.hot       = kHitNone;
    g.dirtyAny  = false;
    g.needFull  = false;
    g.curStroke = Stroke{};
    g.strokes.clear();

    // 退出标注模式即释放 14MB 级别的 DIB 与 GDI+，隐藏期间不占内存
    ReleaseBuffers();
    GdiplusDown();
}

bool ShowInternal(LiveAnnotTool tool, int colorIndex)
{
    if (!EnsureWindow())
        return false;

    if (!GdiplusUp())
        return false;

    if (!EnsureBuffers())
    {
        GdiplusDown();
        return false;
    }

    const int tv = (int)tool;
    g.cur.tool  = (tv >= 0 && tv < kToolCount) ? tool : LiveAnnotTool::Pen;
    g.cur.color = (colorIndex >= 0 && colorIndex < kPaletteCount) ? colorIndex : 0;

    g.spotOn = (g.cur.tool == LiveAnnotTool::Spotlight);
    if (g.spotOn)
    {
        POINT cursor{};
        GetCursorPos(&cursor);
        g.spotPt = POINT{ cursor.x - g.vx, cursor.y - g.vy };
    }

    LayoutToolbar();
    RebuildContent();
    MarkDirtyAll();
    Flush();   // 首帧必须全量上传，建立分层窗口表面

    ShowWindow(g.hwnd, SW_SHOWNOACTIVATE);
    SetWindowPos(g.hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);

    // Esc 兜底轮询：本窗口永远没有焦点，收不到 WM_KEYDOWN
    g.escArmed = (GetAsyncKeyState(VK_ESCAPE) & 0x8000) == 0;
    g.firstPushLogged = false;
    SetTimer(g.hwnd, kEscTimer, kEscTimerMs, nullptr);

    g.visible = true;
    LOG_INFO(L"实时标注: 已显示 tool=%d color=%d %dx%d", (int)g.cur.tool, g.cur.color, g.vw, g.vh);
    return true;
}

}   // namespace

// ---------------------------------------------------------------------------
// 对外接口（契约见 live_annot.h）
// ---------------------------------------------------------------------------

void LiveAnnotInit(HINSTANCE hinst, std::function<void(LiveAnnotAction)> onAction)
{
    if (hinst)
        g.hinst = hinst;
    g.onAction = std::move(onAction);
    // 幂等：窗口在首次 Show 时才创建，这里只记回调
}

bool LiveAnnotVisible()
{
    return g.visible;
}

void LiveAnnotShow(LiveAnnotTool tool, int colorIndex)
{
    if (g.visible)
    {
        // 已显示：只更新样式（工具/颜色），不重建笔画
        if (g.cur.tool != tool || g.cur.color != colorIndex)
        {
            SetTool(tool, false);
            SetColor(colorIndex, false);
            Flush();
        }
        return;
    }
    ShowInternal(tool, colorIndex);
}

void LiveAnnotHide()
{
    if (!g.visible && !IsWindow(g.hwnd))
        return;
    LOG_INFO(L"实时标注: 已隐藏");
    HideInternal();
}

void LiveAnnotClear()
{
    g.strokes.clear();
    g.curStroke = Stroke{};
    g.drawing   = false;
    if (g.visible && g.contentBits)
    {
        RebuildContent();
        MarkDirtyAll();
        Flush();
    }
}

bool LiveAnnotToggle(LiveAnnotTool tool, int colorIndex)
{
    if (g.visible)
    {
        HideInternal();
        return false;
    }
    return ShowInternal(tool, colorIndex);
}

LiveAnnotState LiveAnnotCurrent()
{
    LiveAnnotState s = g.cur;
    s.strokeCount = (int)g.strokes.size();
    return s;
}

void LiveAnnotShutdown()
{
    HideInternal();

    if (IsWindow(g.hwnd))
        DestroyWindow(g.hwnd);

    // 兜底（正常路径已在 WM_NCDESTROY 释放干净）
    ReleaseBuffers();
    GdiplusDown();

    g.hwnd     = nullptr;
    g.visible  = false;
    g.drawing  = false;
    g.pressed  = kHitNone;
    g.hot      = kHitNone;
    g.dirtyAny = false;
    g.needFull = false;
    g.escArmed = true;
    g.strokes.clear();
    g.onAction = nullptr;
}
