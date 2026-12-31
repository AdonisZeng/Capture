// 区域框选遮罩实现
//
// 渲染链路：帧 DIB（原尺寸，仅在初始化时填充一次）
//            -> 压暗 DIB（窗口尺寸，初始化时就地压暗一次）
//            -> 合成 DIB（每次重绘：压暗底 + 选区还原 + 边框/角标/文字）
//            -> UpdateLayeredWindow(ULW_OPAQUE)
// 这样鼠标移动时只有两次 Blt，压暗这类逐像素运算不会跟着鼠标走。
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "snipping.h"
#include "screenshot/annotate.h"
#include "screenshot/longshot.h"
#include "screenshot/bar_icons.h"
#include "core/log.h"
#include <windowsx.h>
#include <imm.h>
#include <dwmapi.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace
{

// 按下到抬起的位移小于该值（物理像素）即判定为"单击" -> 整屏
constexpr int   kClickSlopPx = 6;
// 选区二次调整：手柄命中半径（窗口像素，随 dpi 缩放）与选区最小尺寸
constexpr int   kGripHitPx   = 6;
constexpr int   kSelMinPx    = 8;
// 选区外的压暗系数（越小越暗）
constexpr float kDimFactor   = 0.42f;
constexpr int   kBorderPx    = 2;
constexpr int   kLabelPadX   = 8;
constexpr int   kLabelPadY   = 5;
constexpr int   kFontPx      = 14;

const wchar_t   kSnipClass[] = L"CaptureSnipClass";

// 顶部操作提示已全部移除：整块遮罩上只保留选区/窗口的尺寸标签与操作栏，
// 提示条横在画面顶部会挡住用户真正想截的内容。键位说明改在设置页与 README 里

// Esc 兜底轮询定时器：遮罩失焦后 WM_KEYDOWN 收不到 Esc，靠它保证任何焦点状态下都能取消
constexpr UINT_PTR kEscTimerId = 1;
constexpr UINT     kEscTimerMs = 50;
// 底图合成失败时的兜底色（正常多屏下每个显示器都有画面，不会用到）
constexpr COLORREF kOffscreenBg = RGB(14, 16, 20);

constexpr COLORREF kAccent  = RGB(52, 102, 252);   // 与 UI 主题 Accent 同色
constexpr COLORREF kLabelBg = RGB(16, 18, 22);

// 快捷操作栏（尺寸均按 96dpi 书写，绘制时按 c.dpi 缩放）
constexpr int kBarPad     = 10;
constexpr int kBarGap     = 6;
constexpr int kBarBtnH    = 36;
constexpr int kBarMargin  = 10;
constexpr int kBarRadius  = 8;
constexpr COLORREF kBarBg     = RGB(24, 27, 34);
constexpr COLORREF kBarBorder = RGB(62, 68, 82);
constexpr COLORREF kBarBtnBg  = RGB(40, 44, 54);
// 图标操作栏：方形按钮 36、间距 5（比文字按钮紧凑得多），外观与预览图同源
constexpr int kIconBarGap     = 5;
constexpr COLORREF kIconBtnBg = RGB(32, 35, 44);
constexpr ULONGLONG kTipDelayMs = 450;   // 鼠标悬停约 0.45s 后浮现中文提示

// 打码（马赛克）：块大小按选区显示尺寸自适应，约 max(8, min(选宽,选高)/40) 显示像素。
// 太小看不出打码效果，太大丢失位置感
constexpr int kMosaicMinBlockPx = 8;
constexpr int kMosaicBlockDiv   = 40;

struct SnipCtx
{
    HWND  hwnd = nullptr;
    int   winW = 0, winH = 0;      // 遮罩窗口尺寸（覆盖整个虚拟屏的物理像素）
    // 遮罩窗口在屏幕上的原点（虚拟屏左上角）：客户区坐标 + 该原点 = 屏幕坐标
    int   originX = 0, originY = 0;
    // 有底图的矩形在「窗口坐标系」中的位置与尺寸。单显示器时它就是整个窗口；
    // 多屏合成成功后它变成整个虚拟屏（映射退化为恒等）。选区夹取与坐标换算都用它
    int   monX = 0, monY = 0, monW = 0, monH = 0;
    UINT  frameW = 0, frameH = 0;  // 底图尺寸
    // 主显示器在遮罩窗口坐标系中的矩形，以及调用方原帧的尺寸。
    // 多屏时底图是「虚拟屏合成图」（frameW/H = 整个虚拟屏），选区坐标属于合成图；
    // 区域录制要拿主显示器捕获帧里的裁剪矩形，必须用这两个值换算回去
    RECT  primRect{};
    UINT  primFrameW = 0, primFrameH = 0;
    int   dpi = 96;

    HDC     hdcFrame = nullptr, hdcDim = nullptr, hdcWork = nullptr;
    HBITMAP hbmFrame = nullptr, hbmDim = nullptr, hbmWork = nullptr;
    HGDIOBJ oldFrame = nullptr, oldDim = nullptr, oldWork = nullptr;
    BYTE*   dimBits = nullptr;
    BYTE*   workBits = nullptr;          // hdcWork 的 DIB 像素首地址（图标直接 alpha 混合写入）
    HFONT   hFont = nullptr;

    bool  pickWindow = false;       // 是否启用「悬停识别窗口」（截屏启用，区域录制保持原行为）
    bool  hasHover   = false;       // 鼠标下是否有可截取的窗口
    RECT  hover{};                  // 高亮窗口矩形（遮罩坐标）
    HWND  hoverHwnd  = nullptr;     // 上次命中的窗口：鼠标未移出它时免去全量枚举

    bool  dragging = false;
    bool  hasSel   = false;
    bool  movedBeyondSlop = false;  // 本次按下后是否已超过单击阈值（只影响拖动中的视觉状态）
    bool  clickHadHover   = false;  // 按下瞬间是否有高亮窗口
    bool  ctrlDown        = false;  // 按下瞬间 Ctrl 是否按住（Ctrl+单击 = 截整屏）
    RECT  clickRect{};              // 按下瞬间的高亮窗口矩形
    POINT ptDown{}, ptNow{};
    RECT  sel{};

    // ---- 选区二次调整（松手后仍可拖动四角/四边/整体）----
    // 原行为是松手即定死选区，只能 Esc 重来。现在松手后进入「可调整态」：
    // 八个手柄拖缩放、选区内部拖整体平移，操作栏照常显示。
    enum class Grip
    {
        None = 0,
        Left, Right, Top, Bottom,       // 四条边
        TopLeft, TopRight, BottomLeft, BottomRight,  // 四个角
        Move,                            // 选区内部：整体平移
    };
    // 选区锁定：进入标注/打码等编辑流程后，选区尺寸与位置必须冻结。
    // 否则用户回来拖一下手柄，之前烧进帧缓冲的标注图形就与选区错位
    //（虽然 DropAnnotation 会还原像素，但用户看到的是「刚画的图全没了」）。
    // 锁定期间不画手柄、不改指针形状、所有缩放/平移入口直接拒绝
    bool  lockSelection = false;
    bool  resizing   = false;        // 正在拖手柄/整体平移
    Grip  resizeGrip = Grip::None;
    RECT  selDown{};                 // 按下瞬间的选区（缩放时以此为准，避免累积误差）
    POINT resizeDown{};
    Grip  hoverGrip  = Grip::None;   // 光标下的手柄（用于改鼠标指针）
    int   gripPx     = 8;            // 手柄边长（窗口像素，随 dpi 在初始化时放大）
    // 确认态下在选区外按下：只有拖起来才重新框选（单击不动就保留现有选区，
    // 否则想点空白处收起分享菜单时会误清掉调好的选区）
    bool  pendingReselect = false;

    // ---- 快捷操作栏 ----
    // 松手后不立即结束：保留遮罩与选区，在选区右下角显示一排按钮，
    // 用户点按钮才返回对应动作（× = 取消）。区域录制不启用。
    bool actionBar = false;
    bool confirmed = false;          // 选区已确认，正在操作快捷栏
    // 松手后选区仍可调整（拖四角/四边缩放、拖内部平移）。
    // 截图流程（actionBar）松手即进入该态，操作栏照常显示；
    // 区域录制不显示操作栏，松手后同样停在这里，等回车/双击/右键确认
    bool resizable = false;
    SnipAction action = SnipAction::None;
    // 标注：点「标注」后隐藏遮罩、跑标注编辑器，完成后把标注图写回帧缓冲
    // 并重新显示操作栏，让用户继续选复制 / 保存 / 另存为。
    // annotated = true 时调用方应使用 edited 而不是原始裁剪图
    bool pendingAnnotate = false;
    bool annotated = false;
    // 长截屏：点「长截屏」后隐藏遮罩、跑长截屏引擎（内部自建进度窗与捕获会话），
    // 完成后把拼出的长图放进 edited 并重新显示操作栏，让用户继续选复制/保存/另存为。
    // 长图高度与选区不同，绝不能写回帧缓冲，只能走 edited 这条输出路径
    bool pendingLongShot = false;
    bool longShotDone    = false;   // 本次框选里是否已做过长截屏（供提示/日志）
    HWND longShotTarget  = nullptr; // 单击选窗口时记下的目标窗口
    ID3D11Device* device = nullptr; // 共享 D3D11 设备（长截屏要重开捕获会话）
    int  longShotFill    = 0;       // 长截屏静止区填充方式（settings.h 的 LongShotFill）
    // 热键入口：选区一确认就直接跑长截屏，不必再点操作栏按钮
    bool autoLongShot    = false;
    // 截屏翻译热键入口：松手确认选区后直接以 SnipAction::Translate 结束框选
    bool autoTranslate   = false;
    // 长截屏期间停/恢复调用方的预览捕获（同一显示器不能有两个 WGC 会话）
    std::function<void()> suspendPreview;
    std::function<void()> resumePreview;
    ImageBGRA edited;
    RECT annotFrameRect{};           // 标注结果烧进帧缓冲时占据的帧像素矩形
    const ImageBGRA* srcFrame = nullptr;  // 原始帧（未标注版），改动选区时用来还原像素
    AnnotateStyle* annotStyle = nullptr;   // 标注样式（由调用方持有并持久化）
    BYTE* frameBits = nullptr;             // 帧 DIB 的像素首地址（标注时裁剪取像素）
    bool shareOpen = false;          // “分享”子菜单是否展开
    int  barHover  = -1;             // 当前悬停按钮（-1 = 无）
    // 图标按钮的悬停文字提示（直接画在遮罩自己的 DIB 上，不新建置顶窗口，避免输入法/焦点问题）
    int  tipHover  = -1;             // 当前计时对应的目标按钮
    ULONGLONG tipHoverSince = 0;     // 进入该按钮的时刻 GetTickCount64
    bool tipVisible = false;         // 提示标签当前是否显示中
    struct BarLayout
    {
        RECT panel{};
        RECT copy{}, save{}, saveAs{}, mosaic{}, annotate{}, ocr{}, translate{}, share{},
             pin{}, longShot{}, close{};
        RECT sharePanel{};
        RECT wechat{}, qq{};
        bool valid = false;
    } bar;

    // ---- 打码（马赛克）----
    // 点「打码」后不关遮罩，就地进入打码模式：在选区内拖矩形，松手即像素化。
    // 打码作用在帧像素上（frameBits + c.edited 两条数据路径），遮罩只是显示结果。
    bool mosaicMode    = false;      // 是否处于打码模式
    bool mosaicDragging = false;     // 打码模式下正在拖矩形
    POINT mosaicDown{};              // 拖矩形起点（客户区坐标）
    RECT  mosaicRect{};              // 拖动中的预览矩形（客户区坐标，已夹在选区内）
    bool  mosaicHasRect = false;     // 预览矩形是否有效（位移为 0 时不画）
    int   mosaicHover  = -1;         // 打码工具栏的悬停按钮（BarHit 值）
    // 每块打码的撤销记录：只存该矩形在帧里的原始像素，绝不整帧拷贝。
    // 取消 = 依次撤销本模式内的所有块（栈底即进入打码模式前的样子）
    struct MosaicPatch
    {
        RECT rect{};                 // 帧像素矩形（右/下不含）
        std::vector<BYTE> pixels;    // rect 范围内的原始 BGRA（行紧凑，无 padding）
    };
    std::vector<MosaicPatch> mosaicPatches;
    struct MosaicLayout
    {
        RECT panel{};
        RECT done{}, undo{}, cancel{};
        bool valid = false;
    } mosaicBar;

    bool done = false;
    bool canceled = false;
    bool full = false;
    // Esc 兜底轮询的"解锁"标志：标注编辑器也用 Esc 取消，回到遮罩时那一下按键
    // 可能还按着（或刚抬起），若不拦一下，定时器会立刻把整次截图取消掉。
    // 置 false 后必须观察到 Esc 抬起一次才重新武装
    bool escArmed = true;
};

SnipCtx* g_ctx = nullptr;   // 同一时刻只可能有一个框选窗口

// ---------------------------------------------------------------------------
// 工具
// ---------------------------------------------------------------------------
int ClampI(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

// 自上而下的 32bpp DIB（biHeight 取负，首行即画面顶部，与 ImageBGRA 一致）
HBITMAP CreateTopDownDib(HDC ref, int w, int h, void** bits)
{
    BITMAPINFO bi{};
    bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth       = w;
    bi.bmiHeader.biHeight      = -h;
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    return CreateDIBSection(ref, &bi, DIB_RGB_COLORS, bits, nullptr, 0);
}

// ---------------------------------------------------------------------------
// 鼠标下的窗口识别
// ---------------------------------------------------------------------------

struct FindWindowData
{
    POINT pt{};          // 屏幕坐标
    DWORD pid = 0;       // 本进程 ID：跳过遮罩自身与主窗口
    HWND  found = nullptr;
};

// 该窗口是否为点下可截取的候选（Z 序枚举与缓存命中后的向上回溯共用同一套规则）
bool IsPickableWindowAt(HWND hwnd, POINT pt, DWORD selfPid)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == selfPid)
        return false;
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd))
        return false;

    // 点击穿透的浮层（各种游戏/录屏覆盖层）不该挡住下面的真实窗口
    const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (ex & WS_EX_TRANSPARENT)
        return false;
    if (ex & WS_EX_LAYERED)
    {
        // 全透明分层窗口同样视为不可见（UpdateLayeredWindow 的逐像素 alpha 查询不到，保持原样）
        BYTE alpha = 255;
        DWORD flags = 0;
        COLORREF key = 0;
        if (GetLayeredWindowAttributes(hwnd, &key, &alpha, &flags) &&
            (flags & LWA_ALPHA) && alpha == 0)
            return false;
    }

    RECT rc{};
    if (!GetWindowRect(hwnd, &rc))
        return false;
    if (rc.right <= rc.left || rc.bottom <= rc.top)
        return false;
    if (!PtInRect(&rc, pt))
        return false;

    // 桌面窗口不算可截取目标：鼠标在桌面空白处时仍按「单击=整屏」处理
    wchar_t cls[64] = {};
    GetClassNameW(hwnd, cls, 64);
    if (lstrcmpiW(cls, L"Progman") == 0 || lstrcmpiW(cls, L"WorkerW") == 0)
        return false;

    // 被 DWM 隐藏的窗口（UWP 挂起、其他虚拟桌面等）不可见
    BOOL cloaked = FALSE;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked)
        return false;

    return true;
}

// EnumWindows 按 Z 序（从上到下）枚举顶层窗口，第一个命中的即为最上层窗口
BOOL CALLBACK FindWindowProc(HWND hwnd, LPARAM lp)
{
    FindWindowData* d = reinterpret_cast<FindWindowData*>(lp);
    if (!IsPickableWindowAt(hwnd, d->pt, d->pid))
        return TRUE;
    d->found = hwnd;
    return FALSE;
}

// 缓存窗口仍包含光标时，沿 Z 序向上回溯它上面的窗口，取最上层的命中者
// （典型场景：小窗口盖在大窗口上，鼠标移回小窗口区域后必须切回小窗口）。
// 必须扫完整个上方链：中途多个窗口都包含该点时，越靠上的越优先。
HWND FindHigherPickableWindow(HWND cached, POINT pt, DWORD selfPid)
{
    HWND best = cached;
    for (HWND h = GetWindow(cached, GW_HWNDPREV); h; h = GetWindow(h, GW_HWNDPREV))
    {
        if (IsPickableWindowAt(h, pt, selfPid))
            best = h;
    }
    return best;
}

// 取窗口的可见边界：优先用 DWM 的扩展边框（GetWindowRect 含透明外扩，
// Win10 起约 7px 阴影边），失败时回退 GetWindowRect
bool GetVisibleWindowRect(HWND hwnd, RECT& rect)
{
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS,
                                        &rect, sizeof(rect))) &&
        rect.right > rect.left && rect.bottom > rect.top)
        return true;
    return GetWindowRect(hwnd, &rect) &&
           rect.right > rect.left && rect.bottom > rect.top;
}

// 返回屏幕点下最上层的可截取窗口；成功时 rect 为屏幕坐标
HWND TopWindowAtPoint(POINT pt, RECT& rect)
{
    FindWindowData d;
    d.pt  = pt;
    d.pid = GetCurrentProcessId();
    EnumWindows(FindWindowProc, reinterpret_cast<LPARAM>(&d));
    if (!d.found || !GetVisibleWindowRect(d.found, rect))
        return nullptr;
    return d.found;
}

// 遮罩坐标 -> 帧像素坐标。
// 底图对应 monX/monY/monW/monH 这块矩形（单显示器时就是整个窗口；多屏合成后是整个虚拟屏，
// 比例退化为 1），故先减掉该矩形原点，再按该矩形的比例换算
int ToFrameX(const SnipCtx& c, int x)
{
    if (c.monW <= 0) return 0;
    return ClampI((int)((double)(x - c.monX) * c.frameW / c.monW + 0.5), 0, (int)c.frameW);
}

int ToFrameY(const SnipCtx& c, int y)
{
    if (c.monH <= 0) return 0;
    return ClampI((int)((double)(y - c.monY) * c.frameH / c.monH + 0.5), 0, (int)c.frameH);
}

// 遮罩坐标矩形转成帧像素矩形，并保证至少 1x1（缩放取整可能把宽度压成 0）
RECT FrameRectOfRect(const SnipCtx& c, const RECT& s)
{
    RECT r{};
    r.left   = ToFrameX(c, s.left);
    r.top    = ToFrameY(c, s.top);
    r.right  = ToFrameX(c, s.right);
    r.bottom = ToFrameY(c, s.bottom);
    if (r.right  <= r.left)   r.right  = (r.left   + 1 <= (int)c.frameW) ? r.left   + 1 : (int)c.frameW;
    if (r.bottom <= r.top)    r.bottom = (r.top    + 1 <= (int)c.frameH) ? r.top    + 1 : (int)c.frameH;
    if (r.left   >= r.right)  r.left   = r.right - 1;
    if (r.top    >= r.bottom) r.top    = r.bottom - 1;
    return r;
}

RECT FrameRectOf(const SnipCtx& c)
{
    return FrameRectOfRect(c, c.sel);
}

void UpdateSel(SnipCtx& c)
{
    int x0 = c.ptDown.x < c.ptNow.x ? c.ptDown.x : c.ptNow.x;
    int x1 = c.ptDown.x > c.ptNow.x ? c.ptDown.x : c.ptNow.x;
    int y0 = c.ptDown.y < c.ptNow.y ? c.ptDown.y : c.ptNow.y;
    int y1 = c.ptDown.y > c.ptNow.y ? c.ptDown.y : c.ptNow.y;
    // 夹到有底图的矩形内：合成失败时那里没有画面，不能进选区
    x0 = ClampI(x0, c.monX, c.monX + c.monW);
    x1 = ClampI(x1, c.monX, c.monX + c.monW);
    y0 = ClampI(y0, c.monY, c.monY + c.monH);
    y1 = ClampI(y1, c.monY, c.monY + c.monH);
    if (x1 <= x0) x1 = (x0 + 1 <= c.monX + c.monW) ? x0 + 1 : c.monX + c.monW;
    if (y1 <= y0) y1 = (y0 + 1 <= c.monY + c.monH) ? y0 + 1 : c.monY + c.monH;
    if (x0 >= x1) x0 = x1 - 1;
    if (y0 >= y1) y0 = y1 - 1;
    c.sel = RECT{ x0, y0, x1, y1 };
}

// ---------------------------------------------------------------------------
// 选区二次调整：八个手柄的几何、命中测试与缩放
// ---------------------------------------------------------------------------
using Grip = SnipCtx::Grip;

int GripVisualPx(const SnipCtx& c)
{
    return c.gripPx > 0 ? c.gripPx : 8;
}

// 该手柄在当前选区尺寸下是否可用：选区太窄/太矮时收起对应的边手柄，
// 否则边手柄会和角手柄叠在一起，鼠标永远只能命中角。
// 绘制与命中测试共用它，保证"看得见的一定点得到"
bool GripUsable(const SnipCtx& c, Grip g)
{
    if (g == Grip::None)
        return false;
    if (g == Grip::Move)
        return true;
    const int vis = GripVisualPx(c);
    const int w = c.sel.right - c.sel.left;
    const int h = c.sel.bottom - c.sel.top;
    switch (g)
    {
    case Grip::Left:
    case Grip::Right:
        return h > vis * 3;
    case Grip::Top:
    case Grip::Bottom:
        return w > vis * 3;
    default:
        return true;
    }
}

// 手柄中心（遮罩客户区坐标）：角手柄在角点，边手柄在边中点
POINT GripCenter(const SnipCtx& c, Grip g)
{
    const RECT& s = c.sel;
    const int mx = (s.left + s.right) / 2;
    const int my = (s.top + s.bottom) / 2;
    switch (g)
    {
    case Grip::Left:        return POINT{ s.left, my };
    case Grip::Right:       return POINT{ s.right, my };
    case Grip::Top:         return POINT{ mx, s.top };
    case Grip::Bottom:      return POINT{ mx, s.bottom };
    case Grip::TopLeft:     return POINT{ s.left, s.top };
    case Grip::TopRight:    return POINT{ s.right, s.top };
    case Grip::BottomLeft:  return POINT{ s.left, s.bottom };
    case Grip::BottomRight: return POINT{ s.right, s.bottom };
    default:                return POINT{ mx, my };
    }
}

// 命中：角 -> 边 -> 选区内部（整体平移）。命中框比手柄本身略大，方便抓取
Grip HitGrip(const SnipCtx& c, POINT pt)
{
    if (!c.hasSel || c.lockSelection)
        return Grip::None;   // 锁定后手柄与平移都不再命中，光标也回十字
    const int he = std::max(MulDiv(kGripHitPx, c.dpi, 96), GripVisualPx(c) / 2 + 2);
    static const Grip kOrder[8] = {
        Grip::TopLeft, Grip::TopRight, Grip::BottomLeft, Grip::BottomRight,
        Grip::Left, Grip::Right, Grip::Top, Grip::Bottom,
    };
    for (Grip g : kOrder)
    {
        if (!GripUsable(c, g))
            continue;
        const POINT gc = GripCenter(c, g);
        if (pt.x >= gc.x - he && pt.x <= gc.x + he &&
            pt.y >= gc.y - he && pt.y <= gc.y + he)
            return g;
    }
    if (PtInRect(&c.sel, pt))
        return Grip::Move;
    return Grip::None;
}

HCURSOR LoadCursorForGrip(Grip g)
{
    LPCWSTR name = IDC_CROSS;
    switch (g)
    {
    case Grip::Left:
    case Grip::Right:
        name = IDC_SIZEWE;
        break;
    case Grip::Top:
    case Grip::Bottom:
        name = IDC_SIZENS;
        break;
    case Grip::TopLeft:
    case Grip::BottomRight:
        name = IDC_SIZENWSE;
        break;
    case Grip::TopRight:
    case Grip::BottomLeft:
        name = IDC_SIZENESW;
        break;
    case Grip::Move:
        name = IDC_SIZEALL;
        break;
    default:
        break;
    }
    return LoadCursorW(nullptr, name);
}

void RestoreFrameRegion(SnipCtx& c, const RECT& fr);
void RebuildDim(SnipCtx& c);

// 选区几何变了：之前烧进帧缓冲的标注结果与选区已经不对应，必须丢弃并从原始帧
// 还原像素（否则用户看到的是"标注跑到别处去了"或输出里留着错位的图形）
void DropAnnotation(SnipCtx& c)
{
    if (!c.annotated)
        return;
    const RECT fr = c.annotFrameRect;
    c.annotated = false;
    c.edited.Clear();
    if (fr.right > fr.left && fr.bottom > fr.top)
    {
        RestoreFrameRegion(c, fr);
        RebuildDim(c);
    }
    LOG_INFO(L"框选: 选区已改动，丢弃上一次的标注结果");
}

// 按手柄方向把选区拉出 (dx,dy)。base 是按下瞬间的矩形（键盘微调时传当前选区），
// 一律夹进有底图的矩形并保证不小于最小尺寸；不翻转（拉过头就停住），行为可预测
void ResizeSelection(SnipCtx& c, const RECT& base, Grip g, int dx, int dy)
{
    if (!c.hasSel || g == Grip::None || c.lockSelection)
        return;   // 选区已锁定（标注/打码之后）：任何缩放与平移都不生效
    const int minW = MulDiv(kSelMinPx, c.dpi, 96);
    const int minH = minW;
    const int monL = c.monX, monT = c.monY;
    const int monR = c.monX + c.monW, monB = c.monY + c.monH;

    int l = base.left, t = base.top, r = base.right, b = base.bottom;
    if (g == Grip::Move)
    {
        // 整体平移：尺寸不变，撞到显示器边界就停住
        const int w = base.right - base.left;
        const int h = base.bottom - base.top;
        const int maxX = (monR - w > monL) ? monR - w : monL;
        const int maxY = (monB - h > monT) ? monB - h : monT;
        l = ClampI(base.left + dx, monL, maxX);
        t = ClampI(base.top  + dy, monT, maxY);
        r = l + w;
        b = t + h;
    }
    else
    {
        if (g == Grip::Left || g == Grip::TopLeft || g == Grip::BottomLeft)
            l = ClampI(base.left + dx, monL, base.right - minW);
        if (g == Grip::Right || g == Grip::TopRight || g == Grip::BottomRight)
            r = ClampI(base.right + dx, base.left + minW, monR);
        if (g == Grip::Top || g == Grip::TopLeft || g == Grip::TopRight)
            t = ClampI(base.top + dy, monT, base.bottom - minH);
        if (g == Grip::Bottom || g == Grip::BottomLeft || g == Grip::BottomRight)
            b = ClampI(base.bottom + dy, base.top + minH, monB);
    }
    if (r - l < minW) r = l + minW;
    if (b - t < minH) b = t + minH;
    if (r > monR) { r = monR; l = r - minW; }
    if (b > monB) { b = monB; t = b - minH; }

    const RECT next{ l, t, r, b };
    if (EqualRect(&next, &c.sel))
        return;
    c.sel    = next;
    c.hasSel = true;
    c.full   = false;
    DropAnnotation(c);
}

// ---------------------------------------------------------------------------
// 合成一次画面并推给分层窗口
// ---------------------------------------------------------------------------
void DrawTextBox(HDC dc, HFONT font, const wchar_t* text, int boxX, int boxY,
                 const SnipCtx& c, bool centerX = false)
{
    HGDIOBJ oldFont = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));

    RECT tr{};
    DrawTextW(dc, text, -1, &tr, DT_CALCRECT | DT_SINGLELINE);
    int bw = (tr.right - tr.left) + kLabelPadX * 2;
    int bh = (tr.bottom - tr.top) + kLabelPadY * 2;
    // 居中基准取有底图的矩形（多屏合成失败时才可能与虚拟屏中心不同）
    if (centerX)
        boxX = c.monX + (c.monW - bw) / 2;
    // boxY 仍按窗口绝对坐标传入，只把结果夹进有底图的矩形
    int bx = ClampI(boxX, c.monX + 4,
                    (c.monW - 4 - bw > 4) ? c.monX + c.monW - 4 - bw : c.monX + 4);
    int by = ClampI(boxY, c.monY + 4,
                    (c.monH - 4 - bh > 4) ? c.monY + c.monH - 4 - bh : c.monY + 4);

    RECT box{ bx, by, bx + bw, by + bh };
    HBRUSH br = CreateSolidBrush(kLabelBg);
    FillRect(dc, &box, br);
    DeleteObject(br);
    DrawTextW(dc, text, -1, &box, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(dc, oldFont);
}

// 区域内还原原始亮度：按同一比例回到帧坐标取样，避免缩放累积偏差
void RestoreRegion(HDC dc, const SnipCtx& c, const RECT& r)
{
    const int dw = r.right - r.left;
    const int dh = r.bottom - r.top;
    if (dw <= 0 || dh <= 0)
        return;
    const int fx = ToFrameX(c, r.left);
    const int fy = ToFrameY(c, r.top);
    int fw = ToFrameX(c, r.right) - fx;
    int fh = ToFrameY(c, r.bottom) - fy;
    if (fw < 1) fw = 1;
    if (fh < 1) fh = 1;
    StretchBlt(dc, r.left, r.top, dw, dh, c.hdcFrame, fx, fy, fw, fh, SRCCOPY);
}

// 重建「压暗底图」：帧 DIB -> 有底图的矩形拉伸 -> 逐通道乘压暗系数。
// 初始化时算一次；标注改写了帧 DIB 之后必须重跑，否则遮罩上的标注结果是旧的
// 把帧 DIB 的某个帧像素矩形恢复成「原始帧」的像素（丢弃标注时用）
void RestoreFrameRegion(SnipCtx& c, const RECT& fr)
{
    if (!c.frameBits || !c.srcFrame || !c.srcFrame->Valid())
        return;
    const ImageBGRA& src = *c.srcFrame;
    const int x0 = ClampI(fr.left, 0, (int)src.w);
    const int x1 = ClampI(fr.right, 0, (int)src.w);
    const int y0 = ClampI(fr.top, 0, (int)src.h);
    const int y1 = ClampI(fr.bottom, 0, (int)src.h);
    if (x1 <= x0 || y1 <= y0)
        return;
    const size_t rowBytes = (size_t)(x1 - x0) * 4;
    for (int y = y0; y < y1; ++y)
    {
        const BYTE* s = src.pixels.data() + (size_t)y * src.Stride() + (size_t)x0 * 4;
        BYTE* d = c.frameBits + (size_t)y * (size_t)c.frameW * 4 + (size_t)x0 * 4;
        memcpy(d, s, rowBytes);
    }
}

void RebuildDim(SnipCtx& c)
{
    if (!c.hdcDim || !c.hdcFrame)
        return;
    {
        HBRUSH bg = CreateSolidBrush(kOffscreenBg);
        RECT whole{ 0, 0, c.winW, c.winH };
        FillRect(c.hdcDim, &whole, bg);
        DeleteObject(bg);
    }
    if (c.monW <= 0 || c.monH <= 0 || c.frameW == 0 || c.frameH == 0)
        return;
    SetStretchBltMode(c.hdcDim, COLORONCOLOR);
    StretchBlt(c.hdcDim, c.monX, c.monY, c.monW, c.monH,
               c.hdcFrame, 0, 0, (int)c.frameW, (int)c.frameH, SRCCOPY);
    if (!c.dimBits)
        return;
    const size_t stride = (size_t)c.winW * 4;
    const size_t xBegin = (size_t)c.monX * 4;
    const size_t xEnd   = std::min<size_t>((size_t)(c.monX + c.monW) * 4, stride);
    for (int y = c.monY; y < c.monY + c.monH; ++y)
    {
        BYTE* row = c.dimBits + (size_t)y * stride;
        for (size_t i = xBegin; i < xEnd; ++i)
            row[i] = (BYTE)(row[i] * kDimFactor);
    }
}

void DrawAccentBorder(HDC dc, const RECT& r)
{
    HPEN pen = CreatePen(PS_SOLID, kBorderPx, kAccent);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    HGDIOBJ oldBr = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Rectangle(dc, r.left, r.top, r.right, r.bottom);
    SelectObject(dc, oldBr);
    SelectObject(dc, oldPen);
    DeleteObject(pen);
}

// ---------------------------------------------------------------------------
// 快捷操作栏（松手后浮在选区右下角）
// ---------------------------------------------------------------------------
enum BarHit
{
    BarNone = -1,
    BarCopy = 0,
    BarSave,
    BarSaveAs,
    BarMosaic,     // 打码：进入就地打码模式（不关闭遮罩）
    BarAnnotate,
    BarOcr,
    BarShare,
    BarPin,        // 贴图：把选区做成置顶小窗
    BarLongShot,   // 长截屏：滚动截取选区并拼成长图
    BarClose,
    // 打码模式小工具栏的按钮：与操作栏共用 HitBarHover，但矩形来自 c.mosaicBar
    BarMosaicDone,
    BarMosaicUndo,
    BarMosaicCancel,
    BarWeChat,
    BarQQ,
    BarTranslate,   // 追加在末尾，保持原有枚举数值不变
};

int BarScale(const SnipCtx& c, int v)
{
    return MulDiv(v, c.dpi, 96);
}

int MeasureBarText(SnipCtx& c, const wchar_t* text)
{
    if (!c.hdcWork || !c.hFont)
        return 0;
    HGDIOBJ oldFont = SelectObject(c.hdcWork, c.hFont);
    RECT tr{};
    DrawTextW(c.hdcWork, text, -1, &tr, DT_CALCRECT | DT_SINGLELINE);
    SelectObject(c.hdcWork, oldFont);
    return tr.right - tr.left;
}

void LayoutActionBar(SnipCtx& c)
{
    c.bar.valid = false;

    const int pad    = BarScale(c, kBarPad);
    const int gap    = BarScale(c, kIconBarGap);
    const int btnS   = BarScale(c, kBarBtnH);   // 正方形图标按钮 36x36
    const int margin = BarScale(c, kBarMargin);
    const int monR   = c.monX + c.monW;
    const int monB   = c.monY + c.monH;

    // 主栏 11 个图标按钮，顺序即绘制与命中顺序：
    // 复制 / 保存 / 另存为 / 打码 / 标注 / 文字识别 / 翻译 / 分享 / 贴图 / 长截屏 / 关闭
    constexpr int kMainCount = 11;
    const int barW = pad * 2 + kMainCount * btnS + (kMainCount - 1) * gap;
    const int barH = pad * 2 + btnS;

    // 锚点：拖拽/窗口选区用选区本身；整屏截图用有底图的矩形
    RECT anchor{ c.monX, c.monY, c.monX + c.monW, c.monY + c.monH };
    if (!c.full)
        anchor = c.sel;

    int x = anchor.right - barW - margin;
    int y = anchor.bottom + margin;
    if (y + barH > monB - margin)
    {
        const int above = anchor.top - barH - margin;
        y = (above >= c.monY + margin) ? above : (monB - margin - barH);
    }
    if (y < c.monY + margin)
        y = c.monY + margin;
    const int minX = c.monX + margin;
    const int maxX = monR - margin - barW;
    x = ClampI(x, minX, maxX < minX ? minX : maxX);

    c.bar.panel = RECT{ x, y, x + barW, y + barH };
    RECT* slots[kMainCount] = {
        &c.bar.copy, &c.bar.save, &c.bar.saveAs, &c.bar.mosaic, &c.bar.annotate,
        &c.bar.ocr, &c.bar.translate, &c.bar.share, &c.bar.pin, &c.bar.longShot, &c.bar.close,
    };
    for (int i = 0; i < kMainCount; ++i)
    {
        const int bx = x + pad + i * (btnS + gap);
        *slots[i] = RECT{ bx, y + pad, bx + btnS, y + pad + btnS };
    }

    // “分享”子菜单：微信 / QQ 两个图标按钮，与分享按钮左对齐，下方放不下翻到上方
    const int subGap = BarScale(c, kBarGap);
    const int subW = pad * 2 + btnS * 2 + subGap;
    const int subH = pad * 2 + btnS;
    int sx = c.bar.share.left;
    if (sx + subW > monR - margin)
        sx = monR - margin - subW;
    if (sx < minX)
        sx = minX;
    int sy = c.bar.panel.bottom + subGap;
    if (sy + subH > monB - margin)
        sy = c.bar.panel.top - subGap - subH;
    if (sy < c.monY + margin)
        sy = c.monY + margin;
    c.bar.sharePanel = RECT{ sx, sy, sx + subW, sy + subH };
    c.bar.wechat = RECT{ sx + pad, sy + pad, sx + pad + btnS, sy + pad + btnS };
    c.bar.qq     = RECT{ sx + pad + btnS + subGap, sy + pad,
                         sx + pad + btnS * 2 + subGap, sy + pad + btnS };
    c.bar.valid = true;
}

void DrawRoundPanel(HDC dc, const RECT& r, int radius, COLORREF fill, COLORREF border)
{
    HBRUSH br = CreateSolidBrush(fill);
    HPEN   pen = CreatePen(PS_SOLID, 1, border);
    HGDIOBJ oldBr  = SelectObject(dc, br);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, radius, radius);
    SelectObject(dc, oldPen);
    SelectObject(dc, oldBr);
    DeleteObject(pen);
    DeleteObject(br);
}

void DrawBarButton(SnipCtx& c, HDC dc, const RECT& r, const wchar_t* text, bool hovered)
{
    DrawRoundPanel(dc, r, BarScale(c, 6),
                   hovered ? kAccent : kBarBtnBg,
                   hovered ? kAccent : RGB(58, 64, 78));
    HGDIOBJ oldFont = c.hFont ? SelectObject(dc, c.hFont) : nullptr;
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(240, 242, 246));
    RECT tr = r;
    DrawTextW(dc, text, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (oldFont)
        SelectObject(dc, oldFont);
}

// 图标按钮样式：无描边圆角底块，悬停亮蓝（关闭按钮悬停亮红），图标居中
void DrawIconBtnBg(SnipCtx& c, HDC dc, const RECT& r, bool hovered, bool closeStyle = false)
{
    COLORREF fill = kIconBtnBg;
    if (hovered)
        fill = closeStyle ? RGB(204, 58, 58) : kAccent;
    DrawRoundPanel(dc, r, BarScale(c, 6), fill, fill);
}

// 直接在 hdcWork 的 DIB 像素缓冲里绘制染色图标（坐标均为窗口客户区像素）
void DrawIconGlyph(SnipCtx& c, HDC dc, const RECT& r, BarIcons::Id iconId,
                   bool hovered, const wchar_t* fallbackText)
{
    const int box = BarScale(c, 32);   // 64x64 原图（内含 40x40 内容）画到 32x32 -> 实际内容 20x20
    const int ix = (r.left + r.right - box) / 2;
    const int iy = (r.top + r.bottom - box) / 2;
    if (BarIcons::IsAvailable(iconId) && c.workBits)
    {
        const COLORREF tint = hovered ? RGB(255, 255, 255) : RGB(232, 236, 245);
        BarIcons::Draw(c.workBits, c.winW, c.winH, c.winW * 4, iconId,
                       ix, iy, box, box, tint);
        return;
    }
    // 资源万一缺失时的文字兜底（保证功能仍可用、可辨认）
    HGDIOBJ oldFont = c.hFont ? SelectObject(dc, c.hFont) : nullptr;
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, hovered ? RGB(255, 255, 255) : RGB(232, 236, 245));
    RECT tr = r;
    DrawTextW(dc, fallbackText, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (oldFont)
        SelectObject(dc, oldFont);
}

const wchar_t* BarTipLabel(int hit)
{
    switch (hit)
    {
    case BarCopy:      return L"复制到剪贴板";
    case BarSave:      return L"保存图片";
    case BarSaveAs:    return L"另存为…";
    case BarMosaic:    return L"打码（马赛克）";
    case BarAnnotate:  return L"标注";
    case BarOcr:       return L"文字识别（提取原文）";
    case BarTranslate: return L"翻译（OCR + 云端翻译）";
    case BarShare:     return L"分享到微信 / QQ";
    case BarPin:       return L"贴图置顶";
    case BarLongShot:  return L"长截屏（滚动拼接）";
    case BarClose:     return L"关闭（Esc）";
    default:           return L"";
    }
}

// 绘制图标悬停提示（画在遮罩自身的 DIB 上、操作栏最上层，不新建 HWND）
void DrawBarTooltip(SnipCtx& c, HDC dc)
{
    if (!c.tipVisible || c.mosaicMode || c.shareOpen || c.barHover == BarNone)
        return;
    const wchar_t* label = BarTipLabel(c.barHover);
    if (!label || !label[0])
        return;

    // 找到悬停按钮的矩形作锚点
    RECT anchor{};
    bool found = true;
    switch (c.barHover)
    {
    case BarCopy:      anchor = c.bar.copy;     break;
    case BarSave:      anchor = c.bar.save;     break;
    case BarSaveAs:    anchor = c.bar.saveAs;   break;
    case BarMosaic:    anchor = c.bar.mosaic;   break;
    case BarAnnotate:  anchor = c.bar.annotate; break;
    case BarOcr:       anchor = c.bar.ocr;      break;
    case BarTranslate: anchor = c.bar.translate; break;
    case BarShare:     anchor = c.bar.share;    break;
    case BarPin:       anchor = c.bar.pin;      break;
    case BarLongShot:  anchor = c.bar.longShot; break;
    case BarClose:     anchor = c.bar.close;    break;
    default:           found = false;           break;
    }
    if (!found)
        return;

    const int padX = BarScale(c, 10);
    int tw = MeasureBarText(c, label);
    if (tw <= 0)
        tw = BarScale(c, 60);
    const int bw = tw + padX * 2;
    const int bh = BarScale(c, 26);
    const int gap = BarScale(c, 8);
    const int monL = c.monX + BarScale(c, 4);
    const int monR = c.monX + c.monW - BarScale(c, 4);
    const int monT = c.monY + BarScale(c, 4);
    const int monB = c.monY + c.monH - BarScale(c, 4);

    int x = (anchor.left + anchor.right - bw) / 2;
    x = ClampI(x, monL, (monR - bw < monL) ? monL : (monR - bw));

    // 优先放在操作栏上方；上方空间不足时放到下方，并避开分享子面板
    int y = c.bar.panel.top - gap - bh;
    if (y < monT)
        y = anchor.bottom + gap;
    if (y > monB - bh)
        y = monB - bh;
    if (y < monT)
        y = monT;

    const RECT box{ x, y, x + bw, y + bh };
    DrawRoundPanel(dc, box, BarScale(c, 6), kLabelBg, kBarBorder);
    HGDIOBJ oldFont = c.hFont ? SelectObject(dc, c.hFont) : nullptr;
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(240, 242, 246));
    RECT tr = box;
    DrawTextW(dc, label, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (oldFont)
        SelectObject(dc, oldFont);
}

void DrawActionBar(SnipCtx& c, HDC dc)
{
    LayoutActionBar(c);
    if (!c.bar.valid)
        return;

    DrawRoundPanel(dc, c.bar.panel, BarScale(c, kBarRadius), kBarBg, kBarBorder);

    // 1) 先用 GDI 画全部按钮底块与子面板底（图标在底块之后写像素，不被覆盖）
    struct Item { const RECT* r; BarIcons::Id icon; int hit; const wchar_t* fallback; bool closeStyle; };
    const Item items[] = {
        { &c.bar.copy,      BarIcons::Copy,      BarCopy,      L"复", false },
        { &c.bar.save,      BarIcons::Save,      BarSave,      L"存", false },
        { &c.bar.saveAs,    BarIcons::SaveAs,    BarSaveAs,    L"存", false },
        { &c.bar.mosaic,    BarIcons::Mosaic,    BarMosaic,    L"码", false },
        { &c.bar.annotate,  BarIcons::Annotate,  BarAnnotate,  L"标", false },
        { &c.bar.ocr,       BarIcons::Ocr,       BarOcr,       L"识", false },
        { &c.bar.translate, BarIcons::Translate, BarTranslate, L"译", false },
        { &c.bar.share,     BarIcons::Share,     BarShare,     L"享", false },
        { &c.bar.pin,       BarIcons::Pin,       BarPin,       L"钉", false },
        { &c.bar.longShot,  BarIcons::LongShot,  BarLongShot,  L"长", false },
        { &c.bar.close,     BarIcons::Close,     BarClose,     L"×", true },
    };
    for (const auto& it : items)
        DrawIconBtnBg(c, dc, *it.r, c.barHover == it.hit || (it.hit == BarShare && c.shareOpen), it.closeStyle);

    if (c.shareOpen)
    {
        DrawRoundPanel(dc, c.bar.sharePanel, BarScale(c, kBarRadius), kBarBg, kBarBorder);
        DrawIconBtnBg(c, dc, c.bar.wechat, c.barHover == BarWeChat);
        DrawIconBtnBg(c, dc, c.bar.qq, c.barHover == BarQQ);
    }
    // GDI 画完底块后同步一次，随后直接写 DIB 像素不会被 GDI 缓存状态干扰
    GdiFlush();

    // 2) 直接往 DIB 缓冲 alpha 混合图标
    for (const auto& it : items)
        DrawIconGlyph(c, dc, *it.r, it.icon, c.barHover == it.hit || (it.hit == BarShare && c.shareOpen), it.fallback);
    if (c.shareOpen)
    {
        DrawIconGlyph(c, dc, c.bar.wechat, BarIcons::WeChat, c.barHover == BarWeChat, L"微");
        DrawIconGlyph(c, dc, c.bar.qq,     BarIcons::QQ,     c.barHover == BarQQ,     L"Q");
    }
    GdiFlush();

    // 3) Tooltip 永远画在最上层
    DrawBarTooltip(c, dc);
}

int HitActionBar(const SnipCtx& c, POINT pt)
{
    if (!c.bar.valid)
        return BarNone;
    if (PtInRect(&c.bar.copy, pt))      return BarCopy;
    if (PtInRect(&c.bar.save, pt))      return BarSave;
    if (PtInRect(&c.bar.saveAs, pt))    return BarSaveAs;
    if (PtInRect(&c.bar.mosaic, pt))    return BarMosaic;
    if (PtInRect(&c.bar.annotate, pt))  return BarAnnotate;
    if (PtInRect(&c.bar.ocr, pt))       return BarOcr;
    if (PtInRect(&c.bar.translate, pt)) return BarTranslate;
    if (PtInRect(&c.bar.share, pt))     return BarShare;
    if (PtInRect(&c.bar.pin, pt))       return BarPin;
    if (PtInRect(&c.bar.longShot, pt))  return BarLongShot;
    if (PtInRect(&c.bar.close, pt))     return BarClose;
    if (c.shareOpen)
    {
        if (PtInRect(&c.bar.wechat, pt)) return BarWeChat;
        if (PtInRect(&c.bar.qq, pt))     return BarQQ;
    }
    return BarNone;
}

void LayoutMosaicBar(SnipCtx& c);

// 打码小工具栏的命中测试。工具栏可能压在选区内部（选区贴到屏幕底边时会被钳进来），
// 所以「点在按钮上」必须优先于「点在选区内画矩形」，否则大选区下按钮点不动
int HitMosaicBar(SnipCtx& c, POINT pt)
{
    if (!c.mosaicBar.valid)
        LayoutMosaicBar(c);   // 兜底：进模式后还没合成过就收到鼠标消息
    if (!c.mosaicBar.valid)
        return BarNone;
    if (PtInRect(&c.mosaicBar.done, pt))        return BarMosaicDone;
    if (PtInRect(&c.mosaicBar.undo, pt))        return BarMosaicUndo;
    if (PtInRect(&c.mosaicBar.cancel, pt))      return BarMosaicCancel;
    return BarNone;
}

bool UpdateBarHover(SnipCtx& c, POINT pt)
{
    // 打码模式的小工具栏独立于操作栏（此时操作栏不显示），命中测试也走它
    if (c.mosaicMode)
    {
        if (c.tipVisible)
            c.tipVisible = false;
        const int hit = HitMosaicBar(c, pt);
        if (hit == c.mosaicHover)
            return false;
        c.mosaicHover = hit;
        return true;
    }

    const int hit = HitActionBar(c, pt);
    bool repaint = false;
    if (hit != c.barHover)
    {
        c.barHover = hit;
        c.tipHover = hit;
        c.tipHoverSince = GetTickCount64();
        c.tipVisible = false;   // 换到新按钮重新计时，由定时器在 450ms 后再弹出
        repaint = true;
    }
    // 分享子菜单展开时收起提示标签，避免与微信/QQ子面板重叠
    if (c.shareOpen && c.tipVisible)
    {
        c.tipVisible = false;
        repaint = true;
    }
    return repaint;
}

void Compose(SnipCtx& c);   // 定义在下方；点击“分享”展开子菜单后需要立即重绘

// ---------------------------------------------------------------------------
// 打码（马赛克）：就地像素化，不走外部窗口
// 数据只有两份：帧 DIB（frameBits，遮罩显示与还原都用它）与 c.edited（最终输出图）。
// 两条路径必须同步改写，否则会出现「遮罩上看着打码了、存出来还是原图」。
// ---------------------------------------------------------------------------

// 本模式内已打码的帧矩形并集：写入 c.edited 时只需重铺这一块，
// 但撤销/取消后必须整块重铺（可能只剩一部分块还在），故记录并集而非单块
void MosaicUnionRect(const SnipCtx& c, RECT& uni)
{
    uni = RECT{ 0, 0, 0, 0 };
    for (const SnipCtx::MosaicPatch& p : c.mosaicPatches)
    {
        if (p.rect.right <= p.rect.left || p.rect.bottom <= p.rect.top)
            continue;
        if (uni.right <= uni.left || uni.bottom <= uni.top)
        {
            uni = p.rect;
            continue;
        }
        uni.left   = std::min(uni.left, p.rect.left);
        uni.top    = std::min(uni.top, p.rect.top);
        uni.right  = std::max(uni.right, p.rect.right);
        uni.bottom = std::max(uni.bottom, p.rect.bottom);
    }
}

// 把帧 DIB 的一段像素拷进 c.edited 的对应位置：打码 / 撤销 / 取消共用同一条路径，
// 保证「遮罩显示」与「最终输出」永远是同一份像素（edited 就是 FrameRectOf(c) 的裁剪，
// 故两者只差一个选区原点偏移）
void MosaicSyncEdited(SnipCtx& c, const RECT& fr)
{
    if (!c.frameBits || !c.annotated || !c.edited.Valid())
        return;
    const RECT sel = FrameRectOf(c);
    const int ex0 = ClampI(fr.left   - sel.left, 0, (int)c.edited.w);
    const int ex1 = ClampI(fr.right  - sel.left, 0, (int)c.edited.w);
    const int ey0 = ClampI(fr.top    - sel.top,  0, (int)c.edited.h);
    const int ey1 = ClampI(fr.bottom - sel.top,  0, (int)c.edited.h);
    if (ex1 <= ex0 || ey1 <= ey0)
        return;
    const size_t srcStride = (size_t)c.frameW * 4;
    const size_t dstStride = c.edited.Stride();
    const size_t rowBytes  = (size_t)(ex1 - ex0) * 4;
    const int    sx        = sel.left + ex0;
    for (int ey = ey0; ey < ey1; ++ey)
    {
        const int fy = sel.top + ey;
        if (fy < 0 || fy >= (int)c.frameH || sx < 0 || sx >= (int)c.frameW)
            continue;
        const BYTE* s = c.frameBits + (size_t)fy * srcStride + (size_t)sx * 4;
        BYTE* d = c.edited.pixels.data() + (size_t)ey * dstStride + (size_t)ex0 * 4;
        memcpy(d, s, rowBytes);
    }
}

// 帧矩形按块大小像素化：块内取平均色（比取左上角像素更均匀，边界不跳），
// 整块填充。帧是 32bpp top-down BGRA，alpha 必须强制写 255
// （GDI/位图路径都不保证写 alpha，漏写会让存 PNG 整张透明）
void MosaicPixels(BYTE* bits, int frameW, int frameH, const RECT& fr, int blockPx)
{
    if (!bits || blockPx < 1)
        return;
    const int x0 = ClampI(fr.left, 0, frameW);
    const int x1 = ClampI(fr.right, 0, frameW);
    const int y0 = ClampI(fr.top, 0, frameH);
    const int y1 = ClampI(fr.bottom, 0, frameH);
    if (x1 <= x0 || y1 <= y0)
        return;
    const size_t stride = (size_t)frameW * 4;

    for (int by = y0; by < y1; by += blockPx)
    {
        const int ye = std::min(by + blockPx, y1);
        for (int bx = x0; bx < x1; bx += blockPx)
        {
            const int xe = std::min(bx + blockPx, x1);
            unsigned sumB = 0, sumG = 0, sumR = 0;
            const unsigned n = (unsigned)((xe - bx) * (ye - by));
            if (n == 0)
                continue;
            for (int y = by; y < ye; ++y)
            {
                const BYTE* row = bits + (size_t)y * stride + (size_t)bx * 4;
                for (int x = bx; x < xe; ++x, row += 4)
                {
                    sumB += row[0];
                    sumG += row[1];
                    sumR += row[2];
                }
            }
            const BYTE avB = (BYTE)(sumB / n);
            const BYTE avG = (BYTE)(sumG / n);
            const BYTE avR = (BYTE)(sumR / n);
            // alpha 一律 255：源帧可能带 0（例如本来就透明的区域），
            // 不强制写会让存出来的 PNG 整张透明
            for (int y = by; y < ye; ++y)
            {
                BYTE* row = bits + (size_t)y * stride + (size_t)bx * 4;
                for (int x = bx; x < xe; ++x, row += 4)
                {
                    row[0] = avB;
                    row[1] = avG;
                    row[2] = avR;
                    row[3] = 255;
                }
            }
        }
    }
}

// 打码块大小（帧像素）：按选区显示尺寸自适应。
// 选区在屏幕上显示多大，块就占那么多显示像素，缩放后观感一致
int MosaicBlockPx(const SnipCtx& c)
{
    const int sw = c.sel.right - c.sel.left;
    const int sh = c.sel.bottom - c.sel.top;
    int block = std::max(kMosaicMinBlockPx,
                         std::min(sw, sh) / kMosaicBlockDiv);
    // 显示像素 -> 帧像素（按有底图矩形与帧尺寸的比例换算）
    if (c.monW > 0 && c.frameW > 0)
        block = (int)((double)block * c.frameW / c.monW + 0.5);
    return block < 1 ? 1 : block;
}

// 应用一块打码：先存原始像素（只存该矩形），再像素化，最后同步 c.edited
void MosaicApply(SnipCtx& c, const RECT& fr)
{
    if (!c.frameBits)
        return;
    const int x0 = ClampI(fr.left, 0, (int)c.frameW);
    const int x1 = ClampI(fr.right, 0, (int)c.frameW);
    const int y0 = ClampI(fr.top, 0, (int)c.frameH);
    const int y1 = ClampI(fr.bottom, 0, (int)c.frameH);
    if (x1 <= x0 || y1 <= y0)
        return;

    SnipCtx::MosaicPatch patch;
    patch.rect = RECT{ x0, y0, x1, y1 };
    const size_t stride   = (size_t)c.frameW * 4;
    const size_t rowBytes = (size_t)(x1 - x0) * 4;
    // 每块都保存原始像素用于撤销：连续拖几十块全屏矩形时内存可达数百 MB。
    // 分配失败（或已累计过多）不该让整个进程 terminate —— 此时主窗口还处于
    // SW_HIDE，用户只会看到程序直接消失。超预算就拒绝本次打码并留日志
    constexpr size_t kPatchBudget = 256ull * 1024 * 1024;
    const size_t needBytes = rowBytes * (size_t)(y1 - y0);
    size_t usedBytes = 0;
    for (const SnipCtx::MosaicPatch& p : c.mosaicPatches)
        usedBytes += p.pixels.size();
    if (needBytes > kPatchBudget || usedBytes + needBytes > kPatchBudget)
    {
        LOG_WARN(L"打码: 撤销缓冲已达上限(%zu MB), 本次打码未应用；"
                 L"可先点「完成」提交当前结果再继续",
                 (usedBytes + needBytes) / 1024 / 1024);
        return;
    }
    try
    {
        patch.pixels.resize(needBytes);
    }
    catch (...)
    {
        LOG_ERR(L"打码: 撤销缓冲分配失败(%zu MB)", needBytes / 1024 / 1024);
        return;
    }
    for (int y = y0; y < y1; ++y)
    {
        const BYTE* s = c.frameBits + (size_t)y * stride + (size_t)x0 * 4;
        memcpy(patch.pixels.data() + (size_t)(y - y0) * rowBytes, s, rowBytes);
    }

    MosaicPixels(c.frameBits, (int)c.frameW, (int)c.frameH, patch.rect,
                 MosaicBlockPx(c));
    try
    {
        c.mosaicPatches.push_back(std::move(patch));
    }
    catch (...)
    {
        LOG_ERR(L"打码: 撤销记录入栈失败");
        return;
    }
    MosaicSyncEdited(c, c.mosaicPatches.back().rect);

    // 帧缓冲已被改写：把这块矩形并进 annotFrameRect（标注结果用的同一个字段）。
    // 用户之后拖动/缩放选区时 DropAnnotation 要按它从原始帧还原像素，
    // 否则「遮罩上还留着马赛克、输出却是干净的」——正好与打码丢失相反的那种不一致。
    // 已有标注时该矩形通常已覆盖整个选区，取并集即可
    const RECT& pr = c.mosaicPatches.back().rect;
    if (c.annotFrameRect.right <= c.annotFrameRect.left ||
        c.annotFrameRect.bottom <= c.annotFrameRect.top)
    {
        c.annotFrameRect = pr;
    }
    else
    {
        c.annotFrameRect.left   = std::min(c.annotFrameRect.left, pr.left);
        c.annotFrameRect.top    = std::min(c.annotFrameRect.top, pr.top);
        c.annotFrameRect.right  = std::max(c.annotFrameRect.right, pr.right);
        c.annotFrameRect.bottom = std::max(c.annotFrameRect.bottom, pr.bottom);
    }
}

// 撤销最近一块：把保存的原始像素贴回帧，并同步 c.edited
void MosaicUndoLast(SnipCtx& c)
{
    if (c.mosaicPatches.empty() || !c.frameBits)
        return;
    SnipCtx::MosaicPatch patch = std::move(c.mosaicPatches.back());
    c.mosaicPatches.pop_back();
    const size_t stride   = (size_t)c.frameW * 4;
    const size_t rowBytes = (size_t)(patch.rect.right - patch.rect.left) * 4;
    for (int y = patch.rect.top; y < patch.rect.bottom; ++y)
    {
        BYTE* d = c.frameBits + (size_t)y * stride + (size_t)patch.rect.left * 4;
        memcpy(d, patch.pixels.data() + (size_t)(y - patch.rect.top) * rowBytes,
               rowBytes);
    }
    MosaicSyncEdited(c, patch.rect);
}

// 取消本模式内的全部打码：从最新一块往回依次还原（栈底即进入模式前的样子）
void MosaicCancelAll(SnipCtx& c)
{
    while (!c.mosaicPatches.empty())
        MosaicUndoLast(c);
}

// 拖动预览矩形：夹在选区内（打码只作用于选区内的像素，选外没有意义）
void MosaicUpdateRect(SnipCtx& c)
{
    int x0 = c.mosaicDown.x < c.ptNow.x ? c.mosaicDown.x : c.ptNow.x;
    int x1 = c.mosaicDown.x > c.ptNow.x ? c.mosaicDown.x : c.ptNow.x;
    int y0 = c.mosaicDown.y < c.ptNow.y ? c.mosaicDown.y : c.ptNow.y;
    int y1 = c.mosaicDown.y > c.ptNow.y ? c.mosaicDown.y : c.ptNow.y;
    x0 = ClampI(x0, c.sel.left, c.sel.right);
    x1 = ClampI(x1, c.sel.left, c.sel.right);
    y0 = ClampI(y0, c.sel.top, c.sel.bottom);
    y1 = ClampI(y1, c.sel.top, c.sel.bottom);
    if (x1 <= x0) x1 = (x0 + 1 < c.sel.right) ? x0 + 1 : c.sel.right;
    if (y1 <= y0) y1 = (y0 + 1 < c.sel.bottom) ? y0 + 1 : c.sel.bottom;
    c.mosaicRect    = RECT{ x0, y0, x1, y1 };
    c.mosaicHasRect = (x1 > x0 && y1 > y0);
}

// 打码模式下的小工具栏：完成 / 撤销 / 取消。
// 位置固定在选区下方（放不下翻到上方），与操作栏同一套钳位规则，窄选区也不会推出去
void LayoutMosaicBar(SnipCtx& c)
{
    c.mosaicBar.valid = false;
    if (!c.hdcWork)
        return;

    const int pad    = BarScale(c, kBarPad);
    const int gap    = BarScale(c, kBarGap);
    const int btnH   = BarScale(c, kBarBtnH);
    const int margin = BarScale(c, kBarMargin);
    const int monR   = c.monX + c.monW;
    const int monB   = c.monY + c.monH;

    auto btnW = [&](const wchar_t* s, int minW) {
        const int w = MeasureBarText(c, s) + pad * 2;
        return w < minW ? minW : w;
    };
    const int wDone   = btnW(L"完成", BarScale(c, 56));
    const int wUndo   = btnW(L"撤销", BarScale(c, 56));
    const int wCancel = btnW(L"取消", BarScale(c, 56));
    const int barW = pad * 2 + wDone + gap + wUndo + gap + wCancel;
    const int barH = pad * 2 + btnH;

    RECT anchor = c.full ? RECT{ c.monX, c.monY, c.monX + c.monW, c.monY + c.monH }
                         : c.sel;
    int x = anchor.right - barW - margin;
    int y = anchor.bottom + margin;
    if (y + barH > monB - margin)
    {
        const int above = anchor.top - barH - margin;
        y = (above >= c.monY + margin) ? above : (monB - margin - barH);
    }
    if (y < c.monY + margin)
        y = c.monY + margin;
    const int minX = c.monX + margin;
    const int maxX = monR - margin - barW;
    x = ClampI(x, minX, maxX < minX ? minX : maxX);

    c.mosaicBar.panel  = RECT{ x, y, x + barW, y + barH };
    int bx = x + pad;
    c.mosaicBar.done   = RECT{ bx, y + pad, bx + wDone, y + pad + btnH }; bx += wDone + gap;
    c.mosaicBar.undo   = RECT{ bx, y + pad, bx + wUndo, y + pad + btnH }; bx += wUndo + gap;
    c.mosaicBar.cancel = RECT{ bx, y + pad, bx + wCancel, y + pad + btnH };
    c.mosaicBar.valid  = true;
}

void DrawMosaicBar(SnipCtx& c, HDC dc)
{
    LayoutMosaicBar(c);
    if (!c.mosaicBar.valid)
        return;
    DrawRoundPanel(dc, c.mosaicBar.panel, BarScale(c, kBarRadius), kBarBg, kBarBorder);
    // 没有可撤销的块时按钮置灰：避免用户连点后以为撤销没反应
    const bool canUndo = !c.mosaicPatches.empty();
    DrawBarButton(c, dc, c.mosaicBar.done,   L"完成", c.mosaicHover == BarMosaicDone);
    DrawBarButton(c, dc, c.mosaicBar.undo,   L"撤销", canUndo && c.mosaicHover == BarMosaicUndo);
    DrawBarButton(c, dc, c.mosaicBar.cancel, L"取消", c.mosaicHover == BarMosaicCancel);
    if (!canUndo)
    {
        // 灰化：在按钮上盖一层半透明暗色（DrawBarButton 只有悬停/常态两态）
        HBRUSH br = CreateSolidBrush(RGB(24, 27, 34));
        RECT r = c.mosaicBar.undo;
        InflateRect(&r, -1, -1);
        FillRect(dc, &r, br);
        DeleteObject(br);
        HGDIOBJ oldFont = c.hFont ? SelectObject(dc, c.hFont) : nullptr;
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(120, 126, 140));
        RECT tr = c.mosaicBar.undo;
        DrawTextW(dc, L"撤销", -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        if (oldFont)
            SelectObject(dc, oldFont);
    }
}

// 进入打码模式：先确保 c.edited 存在（之后打码以它为底，不能丢掉之前的标注），
// 再清掉一切悬停状态（打码模式下不再做窗口识别，也不该留着操作栏的高亮）
void EnterMosaicMode(SnipCtx& c)
{
    if (!c.frameBits)
        return;
    if (!c.annotated)
    {
        // 第一次打码：按当前选区从帧裁剪出 c.edited，之后的打码都以它为底。
        // 裁剪失败就不进模式（否则打码结果无处可写，遮罩与输出会脱节）
        ImageBGRA crop;
        if (c.srcFrame && CropImage(*c.srcFrame, FrameRectOf(c), crop))
        {
            c.edited    = std::move(crop);
            c.annotated = true;
        }
        else
        {
            LOG_ERR(L"打码: 选区裁剪失败, 无法进入打码模式");
            return;
        }
    }
    c.mosaicMode     = true;
    c.mosaicDragging = false;
    c.mosaicHasRect  = false;
    c.mosaicHover    = BarNone;
    c.barHover       = BarNone;
    c.hasHover       = false;   // 打码模式下不做窗口识别高亮
    c.hoverHwnd      = nullptr;
    c.shareOpen      = false;
    c.hoverGrip      = Grip::None;
    c.mosaicBar.valid = false;
    LayoutMosaicBar(c);   // 先把小工具栏摆好：第一次点击就要能命中按钮
    LOG_INFO(L"打码: 进入打码模式 (块大小 %d px)", MosaicBlockPx(c));
    Compose(c);
}

// 退出打码模式：keep = true 保留打码结果（完成），false 丢弃本次全部修改（取消）。
// 退出后回到普通快捷操作栏，保存/复制/另存为/文字识别/分享 用的都是打码后的图
void ExitMosaicMode(SnipCtx& c, bool keep)
{
    if (!c.mosaicMode)
        return;
    // 打码是就地改像素（与标注结果写进同一份帧缓冲），保留时同样要冻结选区
    const bool hadEdits = !c.mosaicPatches.empty();
    if (c.mosaicDragging)
    {
        c.mosaicDragging = false;
        ReleaseCapture();
    }
    if (!keep)
    {
        // 先记下并集再逐块还原：撤销后 blocks 清空，就没法知道哪些区域被动过了。
        // 取消必须让 c.edited 与 frameBits 一致，故还原完按并集整块重铺一次
        RECT uni{};
        MosaicUnionRect(c, uni);
        MosaicCancelAll(c);   // 逐块还原帧像素，并同步 c.edited
        MosaicSyncEdited(c, uni);
    }
    // 撤销缓冲立即释放，不跨模式累积（每块可能几十 KB，连续打码很容易涨）
    std::vector<SnipCtx::MosaicPatch>().swap(c.mosaicPatches);
    c.mosaicMode    = false;
    c.mosaicHasRect = false;
    c.mosaicHover   = BarNone;
    c.barHover      = BarNone;
    c.hasHover      = false;
    c.hoverHwnd     = nullptr;
    c.hoverGrip     = Grip::None;
    c.escArmed      = false;   // Esc 退出后要等按键抬起，防止兜底定时器立刻取消整次截图
    if (keep && hadEdits)
    {
        c.lockSelection = true;   // 打码结果已落在帧上，选区不能再动
        c.hoverGrip     = Grip::None;
    }
    // 帧已被打码改写，压暗层与选区还原都从帧取样，必须重建后再合成
    RebuildDim(c);
    Compose(c);
    LOG_INFO(L"打码: 退出打码模式 (保留=%d)", keep ? 1 : 0);
}

// 结束一次拖拽/单击：确定选区，然后按是否启用快捷操作栏决定立即返回还是停在操作栏。
// 鼠标松开与（快捷操作栏模式下的）回车确认共用，避免两条入口出现行为差异。
void FinishSelection(SnipCtx& c)
{
    c.dragging = false;
    const int dx = c.ptNow.x - c.ptDown.x;
    const int dy = c.ptNow.y - c.ptDown.y;
    const bool tiny = (dx < 0 ? -dx : dx) <= kClickSlopPx &&
                      (dy < 0 ? -dy : dy) <= kClickSlopPx;
    if (tiny)
    {
        // Ctrl+单击 = 截整屏；否则截按下时高亮的窗口；无高亮窗口（桌面空白）也截整屏
        if (c.pickWindow && !c.ctrlDown && c.clickHadHover)
        {
            c.sel    = c.clickRect;
            c.hasSel = true;
            c.full   = false;
        }
        else
        {
            c.hasSel = false;
            c.full   = true;
        }
    }
    else
    {
        UpdateSel(c);
        c.hasSel = true;
        c.full   = false;
    }

    if (c.actionBar)
    {
        // 松手后保留遮罩与选区，改为显示快捷操作栏。
        // 整屏也把选区设为整块底图，这样画面恢复原亮度、工具栏有明确锚点。
        if (c.full)
        {
            c.sel = RECT{ c.monX, c.monY, c.monX + c.monW, c.monY + c.monH };
            c.hasSel = true;
        }
        c.confirmed = true;
        c.resizable = true;      // 操作栏显示期间选区仍可拖手柄调整
        c.hasHover  = false;
        c.shareOpen = false;
        c.barHover  = BarNone;
        c.tipVisible = false;
        c.tipHover  = -1;
        c.hoverGrip = Grip::None;
        // 热键入口：松手即进长截屏（省去再点一次操作栏按钮）。
        // 置位后由模态循环顶部的 pendingLongShot 分支接管
        if (c.autoLongShot)
        {
            c.autoLongShot = false;   // 只自动跑一次，回来后可手动再点
            c.pendingLongShot = true;
            Compose(c);
        }
        else if (c.autoTranslate)
        {
            // 截屏翻译热键：松手直接返回 Translate 动作交给 DoShot 走 OCR+翻译
            c.autoTranslate = false;
            c.action = SnipAction::Translate;
            c.done   = true;
        }
        else
        {
            Compose(c);
        }
    }
    else
    {
        // 区域录制等：松手不立即返回，停在可调整态，等回车 / 双击 / 右键确认。
        // 这样"框小了/框偏了"不用整轮重来（原行为是松手即定死，只能 Esc 重来）
        if (c.full)
        {
            c.sel = RECT{ c.monX, c.monY, c.monX + c.monW, c.monY + c.monH };
            c.hasSel = true;
        }
        c.confirmed = true;
        c.resizable = true;
        c.hasHover  = false;
        c.hoverGrip = Grip::None;
        Compose(c);
    }
}

void HandleBarClick(SnipCtx& c, int hit)
{
    c.tipVisible = false;   // 点击任何按钮都立即收起悬停提示
    switch (hit)
    {
    case BarCopy:
        c.action = SnipAction::Copy;
        c.done   = true;
        break;
    case BarSave:
        c.action = SnipAction::Save;
        c.done   = true;
        break;
    case BarSaveAs:
        c.action = SnipAction::SaveAs;
        c.done   = true;
        break;
    case BarMosaic:
        // 不立即结束、也不开外部窗口：就地进入打码模式，遮罩与选区保持不变
        EnterMosaicMode(c);
        break;
    case BarAnnotate:
        // 不立即结束：先隐藏遮罩进标注编辑器，完成后回来重新显示操作栏
        c.pendingAnnotate = true;
        break;
    case BarOcr:
        c.action = SnipAction::Ocr;
        c.done   = true;
        break;
    case BarTranslate:
        c.action = SnipAction::Translate;
        c.done   = true;
        break;
    case BarShare:
        c.shareOpen = !c.shareOpen;
        c.barHover  = BarShare;
        c.tipHover  = BarShare;
        c.tipHoverSince = GetTickCount64();
        Compose(c);
        break;
    case BarWeChat:
        c.action = SnipAction::ShareWeChat;
        c.done   = true;
        break;
    case BarQQ:
        c.action = SnipAction::ShareQQ;
        c.done   = true;
        break;
    case BarPin:
        // 贴图：把选区做成置顶小窗（由调用方实现），与复制/保存同样走 c.action
        c.action = SnipAction::Pin;
        c.done   = true;
        break;
    case BarLongShot:
        // 不立即结束：先隐藏遮罩跑长截屏引擎，完成后回来重新显示操作栏，
        // 让用户接着选复制/保存/另存为（与「标注」同一套流程）
        c.pendingLongShot = true;
        break;
    case BarMosaicDone:
        ExitMosaicMode(c, true);
        break;
    case BarMosaicUndo:
        MosaicUndoLast(c);
        RebuildDim(c);
        Compose(c);
        break;
    case BarMosaicCancel:
        ExitMosaicMode(c, false);
        break;
    case BarClose:
        c.canceled = true;
        c.done     = true;
        break;
    default:
        break;
    }
}

void Compose(SnipCtx& c)
{
    HDC dc = c.hdcWork;

    // 1) 压暗后的整屏
    BitBlt(dc, 0, 0, c.winW, c.winH, c.hdcDim, 0, 0, SRCCOPY);

    if (c.hasSel)
    {
        const RECT& s = c.sel;

        // 2) 选区内还原原始亮度
        RestoreRegion(dc, c, s);

        // 3) 边框
        DrawAccentBorder(dc, s);

        // 4) 八个手柄：四角 + 四边中点，提示「这里可以拖」。仅靠 2px 边框在大屏上
        //    容易被忽略，手柄同时提供视觉线索与命中区域（命中测试走 HitGrip）。
        //    选区一旦可调整（含确认态）就常驻显示，用户才知道还能改。
        //    打码模式下选区被冻结（手柄不可拖），画出来会误导，故不画；
        //    标注过之后同理（lockSelection），否则用户会以为还能改
        if (!c.mosaicMode && !c.lockSelection) {
            const int vis = GripVisualPx(c);
            const int hs  = vis / 2 + 1;
            HBRUSH solid = CreateSolidBrush(kAccent);
            HPEN   pen   = CreatePen(PS_SOLID, 1, RGB(255, 255, 255));
            HGDIOBJ oldBr  = SelectObject(dc, solid);
            HGDIOBJ oldPen = SelectObject(dc, pen);
            static const Grip kDrawOrder[8] = {
                Grip::Left, Grip::Right, Grip::Top, Grip::Bottom,
                Grip::TopLeft, Grip::TopRight, Grip::BottomLeft, Grip::BottomRight,
            };
            for (Grip g : kDrawOrder)
            {
                if (!GripUsable(c, g))
                    continue;
                const POINT gc = GripCenter(c, g);
                Rectangle(dc, gc.x - hs, gc.y - hs, gc.x + hs + 1, gc.y + hs + 1);
            }
            SelectObject(dc, oldPen);
            SelectObject(dc, oldBr);
            DeleteObject(pen);
            DeleteObject(solid);
        }

        // 5) 尺寸标签（显示最终输出的像素尺寸）
        const RECT fr = FrameRectOf(c);
        wchar_t text[48];
        swprintf_s(text, L"%ld × %ld", fr.right - fr.left, fr.bottom - fr.top);
        int ly = s.top - 34 * c.dpi / 96;
        if (ly < c.monY + 4)
            ly = (s.bottom + 8 * c.dpi / 96);
        DrawTextBox(dc, c.hFont, text, s.left, ly, c);

        // 6) 放大镜：光标附近 8 倍像素，便于把边框对齐到窗口边缘。
        // 选区确认后不再需要，但拖动手柄缩放时又需要它来精确对齐，
        // 故确认态下仅在 resizing 期间显示（快捷操作栏占用光标附近空间，不动时不画）
        if (!c.confirmed || c.resizing)
        {
            const int scale = c.dpi / 96;
            const int magPx = 144 * (scale > 0 ? scale : 1);
            const int zoom = 8;
            const int srcPx = magPx / zoom > 0 ? magPx / zoom : 1;
            int fx = ToFrameX(c, c.ptNow.x);
            int fy = ToFrameY(c, c.ptNow.y);
            int sx = fx - srcPx / 2;
            int sy = fy - srcPx / 2;
            if (sx < 0) sx = 0;
            if (sy < 0) sy = 0;
            if (sx + srcPx > (int)c.frameW) sx = (int)c.frameW - srcPx;
            if (sy + srcPx > (int)c.frameH) sy = (int)c.frameH - srcPx;
            if (sx < 0) sx = 0;
            if (sy < 0) sy = 0;
            int dx = c.ptNow.x + 24 * (scale > 0 ? scale : 1);
            int dy = c.ptNow.y + 24 * (scale > 0 ? scale : 1);
            if (dx + magPx > c.monX + c.monW) dx = c.ptNow.x - magPx - 12;
            if (dy + magPx > c.monY + c.monH) dy = c.ptNow.y - magPx - 12;
            if (dx < c.monX) dx = c.monX;
            if (dy < c.monY) dy = c.monY;
            const int prevMode = SetStretchBltMode(dc, COLORONCOLOR);
            StretchBlt(dc, dx, dy, magPx, magPx,
                       c.hdcFrame, sx, sy, srcPx, srcPx, SRCCOPY);
            SetStretchBltMode(dc, prevMode);
            HPEN pen = CreatePen(PS_SOLID, 1, kAccent);
            HGDIOBJ oldPen = SelectObject(dc, pen);
            HGDIOBJ oldBr = SelectObject(dc, GetStockObject(NULL_BRUSH));
            Rectangle(dc, dx, dy, dx + magPx, dy + magPx);
            MoveToEx(dc, dx + magPx / 2, dy, nullptr);
            LineTo(dc, dx + magPx / 2, dy + magPx);
            MoveToEx(dc, dx, dy + magPx / 2, nullptr);
            LineTo(dc, dx + magPx, dy + magPx / 2);
            SelectObject(dc, oldBr);
            SelectObject(dc, oldPen);
            DeleteObject(pen);
        }
    }
    else
    {
        // 2) 鼠标下的窗口：还原亮度 + 边框 + 尺寸标签（提示单击即可截取）
        if (c.hasHover)
        {
            const RECT& h = c.hover;
            RestoreRegion(dc, c, h);
            DrawAccentBorder(dc, h);

            const RECT fr = FrameRectOfRect(c, h);
            wchar_t text[64];
            swprintf_s(text, L"窗口 %ld × %ld", fr.right - fr.left, fr.bottom - fr.top);
            int ly = h.top - 34 * c.dpi / 96;
            if (ly < c.monY + 4)
                ly = h.bottom + 8 * c.dpi / 96;
            DrawTextBox(dc, c.hFont, text, h.left, ly, c);
        }

        // 尚未框选：这里刻意不再画顶部操作说明 —— 提示条会横在画面顶部挡住内容，
        // 而遮罩本身的高亮窗口 + 尺寸标签已经说明了「可以单击截这个窗口」。
        // 键位说明统一放在设置页的热键表与 README 里
    }

    // 7) 打码模式的拖动预览：只画虚线框，松手才真正改像素（拖动中不碰帧缓冲，
    //    否则每移动一像素就要像素化一次，大选区会明显卡顿）
    if (c.mosaicMode && c.mosaicDragging && c.mosaicHasRect)
    {
        HPEN pen = CreatePen(PS_DOT, 1, RGB(255, 255, 255));
        HGDIOBJ oldPen = SelectObject(dc, pen);
        HGDIOBJ oldBr  = SelectObject(dc, GetStockObject(NULL_BRUSH));
        Rectangle(dc, c.mosaicRect.left, c.mosaicRect.top,
                  c.mosaicRect.right, c.mosaicRect.bottom);
        SelectObject(dc, oldBr);
        SelectObject(dc, oldPen);
        DeleteObject(pen);
    }

    // 8) 快捷操作栏 / 打码小工具栏：画在选区/整屏的最上层，
    //    命中测试与绘制使用同一份矩形（两者互斥：打码模式下操作栏不显示）
    if (c.mosaicMode)
        DrawMosaicBar(c, dc);
    else if (c.confirmed && c.actionBar)
        DrawActionBar(c, dc);
    POINT ptSrc{ 0, 0 };
    SIZE  winSize{ c.winW, c.winH };
    BLENDFUNCTION bf{};
    // ULW_OPAQUE：忽略每像素 alpha（GDI 绘制不保证 alpha 字节），整窗不透明
    UpdateLayeredWindow(c.hwnd, nullptr, nullptr, &winSize, c.hdcWork, &ptSrc,
                        0, &bf, ULW_OPAQUE);
}

// 更新鼠标下的窗口高亮（pt 为遮罩客户区坐标）；返回状态是否变化，由调用方决定是否重绘
bool UpdateHover(SnipCtx& c, POINT pt)
{
    if (!c.pickWindow)
        return false;

    // 只有有底图的区域做窗口识别（底图合成失败时仅主显示器有画面）
    const RECT mon{ c.monX, c.monY, c.monX + c.monW, c.monY + c.monH };
    const POINT scrPt{ pt.x + c.originX, pt.y + c.originY };
    bool found = false;
    RECT hover{};
    if (PtInRect(&mon, pt))
    {
        // 鼠标仍落在上次命中的窗口内时复用缓存，省掉一次全量 EnumWindows；
        // 但必须沿 Z 序向上回溯，否则大窗口盖住小窗口时会一直复用大窗口。
        // 鼠标按下前会清空缓存，保证单击目标始终按按下时刻的 Z 序重新判定。
        const DWORD selfPid = GetCurrentProcessId();
        HWND hwnd = nullptr;
        RECT scr{};
        if (c.hoverHwnd && IsWindow(c.hoverHwnd) &&
            IsWindowVisible(c.hoverHwnd) && !IsIconic(c.hoverHwnd))
        {
            RECT hit{};
            if (GetWindowRect(c.hoverHwnd, &hit) && PtInRect(&hit, scrPt))
            {
                const HWND top = FindHigherPickableWindow(c.hoverHwnd, scrPt, selfPid);
                if (GetVisibleWindowRect(top, scr))
                    hwnd = top;
            }
        }
        if (!hwnd)
            hwnd = TopWindowAtPoint(scrPt, scr);
        c.hoverHwnd = hwnd;

        if (hwnd)
        {
            const RECT rc{ scr.left - c.originX, scr.top - c.originY,
                           scr.right - c.originX, scr.bottom - c.originY };
            // 窗口可能跨屏或超出显示器，夹到有底图的范围内
            if (IntersectRect(&hover, &rc, &mon) &&
                hover.right > hover.left && hover.bottom > hover.top)
                found = true;
        }
    }

    if (found == c.hasHover && (!found || EqualRect(&hover, &c.hover)))
        return false;
    c.hasHover = found;
    c.hover    = found ? hover : RECT{};
    return true;
}

// ---------------------------------------------------------------------------
// 窗口过程
// ---------------------------------------------------------------------------
LRESULT CALLBACK SnipProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    SnipCtx* c = g_ctx;
    if (!c)
        return DefWindowProcW(hWnd, msg, wParam, lParam);

    switch (msg)
    {
    case WM_LBUTTONDOWN:
        // 打码模式必须排在最前：此时既不拖选区、也不做窗口识别，
        // 只处理小工具栏按钮与选区内的打码矩形。漏掉这条分支就会落进
        // 下面的 confirmed/拖选区逻辑，把用户调好的选区改掉
        if (c->mosaicMode)
        {
            const POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            const int hit = HitMosaicBar(*c, pt);
            if (hit != BarNone)
            {
                HandleBarClick(*c, hit);
                return 0;
            }
            // 只在选区内画打码矩形：选区外是压暗区，打码没有意义
            if (PtInRect(&c->sel, pt))
            {
                SetCapture(hWnd);
                c->mosaicDragging = true;
                c->mosaicDown     = pt;
                c->ptNow          = pt;
                c->mosaicRect     = RECT{ pt.x, pt.y, pt.x, pt.y };
                c->mosaicHasRect  = false;
            }
            return 0;
        }
        if (c->confirmed)
        {
            const POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            // 1) 先看是否点在操作栏上（按钮优先，避免选区覆盖到工具栏时点不到按钮）
            const int hit = HitActionBar(*c, pt);
            if (hit != BarNone)
            {
                HandleBarClick(*c, hit);
                return 0;
            }
            // 2) 再看是否落在选区手柄/内部：确认后仍允许调整大小与位置
            if (c->resizable)
            {
                const Grip g = HitGrip(*c, pt);
                if (g != Grip::None)
                {
                    SetCapture(hWnd);
                    c->resizing    = true;
                    c->resizeGrip  = g;
                    c->resizeDown  = pt;
                    c->selDown     = c->sel;
                    if (c->shareOpen)
                    {
                        c->shareOpen = false;
                        c->barHover  = BarNone;
                    }
                    return 0;
                }
            }
            if (c->shareOpen)
            {
                // 点工具栏外面只收起分享子菜单，不取消截图（避免误触丢失结果）
                c->shareOpen = false;
                c->barHover  = BarNone;
                Compose(*c);
            }
            else if (PtInRect(&c->sel, pt))
            {
                // 点选区内部但没命中手柄（被工具栏挡住等情况）：什么都不做，
                // 避免误把辛苦调好的选区清掉
            }
            else if (c->lockSelection)
            {
                // 锁定态下点选区外也不重开框选：此时标注/打码结果已绑在现有选区上，
                // 拉一个新选区等于静默丢弃全部编辑（用户的原意通常是「再点一下空白」）
            }
            else
            {
                // 点选区外空白：只是"按下了"，真正重新拉选区要等拖动超过阈值。
                // 单纯点一下（常见于想点空白处取消分享菜单）不改变现有选区
                SetCapture(hWnd);
                c->pendingReselect = true;
                c->dragging        = false;
                c->resizing        = false;
                c->ctrlDown        = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
                c->ptDown          = pt;
                c->ptNow           = pt;
            }
            return 0;
        }
        SetCapture(hWnd);
        c->dragging         = true;
        c->hasSel           = false;
        c->movedBeyondSlop  = false;
        c->ctrlDown         = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
        c->ptDown           = POINT{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        c->ptNow            = c->ptDown;
        // 按下瞬间强制重查一次 Z 序（丢弃悬停缓存），避免单击目标受旧缓存影响
        c->hoverHwnd = nullptr;
        if (UpdateHover(*c, c->ptDown))
            Compose(*c);
        c->clickHadHover = c->hasHover;
        c->clickRect     = c->hover;
        // 记下按下瞬间命中的窗口：长截屏要据此判断滚动目标（也便于日志排查）
        c->longShotTarget = c->hasHover ? c->hoverHwnd : nullptr;
        return 0;

    case WM_MOUSEMOVE:
    {
        const POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        // 打码模式：拖动中更新预览矩形；不拖动时只更新小工具栏的悬停高亮。
        // 这里绝不能落到下面的 UpdateHover（窗口识别）或选区缩放分支
        if (c->mosaicMode)
        {
            if (c->mosaicDragging)
            {
                c->ptNow = pt;
                MosaicUpdateRect(*c);
                Compose(*c);
            }
            else if (UpdateBarHover(*c, pt))
            {
                Compose(*c);
            }
            return 0;
        }
        if (c->confirmed)
        {
            if (c->resizing)
            {
                c->ptNow = pt;
                ResizeSelection(*c, c->selDown, c->resizeGrip,
                                pt.x - c->resizeDown.x, pt.y - c->resizeDown.y);
                // 缩放期间光标可能移出手柄，指针形状仍按当前手柄固定
                c->hoverGrip = c->resizeGrip;
                Compose(*c);
                return 0;
            }
            if (c->pendingReselect)
            {
                // 选区外按下后拖动超过阈值 -> 放弃旧选区，转入全新的框选
                const int dx = pt.x - c->ptDown.x;
                const int dy = pt.y - c->ptDown.y;
                if ((dx < 0 ? -dx : dx) > kClickSlopPx ||
                    (dy < 0 ? -dy : dy) > kClickSlopPx)
                {
                    c->pendingReselect = false;
                    c->confirmed       = false;
                    c->resizable       = false;
                    c->dragging        = true;
                    c->movedBeyondSlop = true;
                    c->hasSel          = false;
                    // full 必须一起清：上一次单击得到的是「整屏」（full = true），
                    // 若不清，拉出新选区后返回时仍按整屏处理 —— 区域录制会静默
                    // 变成整屏录制，截图则拿到整帧（用户以为框了个小区域）
                    c->full            = false;
                    c->hasHover        = false;
                    c->hoverHwnd       = nullptr;
                    c->clickHadHover   = false;
                    c->ptNow           = pt;
                    UpdateSel(*c);
                    c->hasSel = true;
                    Compose(*c);
                }
                return 0;
            }
            bool changed = UpdateBarHover(*c, pt);
            // 光标形状：手柄按方向、选区内部按"移动"、其余回十字
            const Grip g = c->resizable ? HitGrip(*c, pt) : Grip::None;
            if (g != c->hoverGrip)
            {
                c->hoverGrip = g;
                // 提示文字里带了"拖动手柄"的说明，但手柄本身已改变指针形状，
                // 不必为它重绘整屏
            }
            if (changed)
                Compose(*c);
            return 0;
        }
        if (c->dragging)
        {
            if (!c->movedBeyondSlop)
            {
                const int dx = pt.x - c->ptDown.x;
                const int dy = pt.y - c->ptDown.y;
                if ((dx < 0 ? -dx : dx) <= kClickSlopPx &&
                    (dy < 0 ? -dy : dy) <= kClickSlopPx)
                    return 0;   // 仍视为单击：窗口高亮保持不变
                // 超过阈值即切换为框选：隐藏窗口高亮，进入拖拽选区。
                // 注意它只影响拖动中的视觉状态，最终是否算单击仍看松开时的位移
                c->movedBeyondSlop = true;
                c->hasHover        = false;
            }
            c->ptNow = pt;
            UpdateSel(*c);
            c->hasSel = true;
            Compose(*c);
        }
        else
        {
            if (UpdateHover(*c, pt))
                Compose(*c);
        }
        return 0;
    }

    case WM_LBUTTONUP:
    {
        // 打码模式：松手即把预览矩形像素化（位移为 0 视为误点，不打码）
        if (c->mosaicMode)
        {
            if (c->mosaicDragging)
            {
                ReleaseCapture();
                c->mosaicDragging = false;
                c->ptNow = POINT{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                MosaicUpdateRect(*c);
                c->mosaicHasRect = false;
                if (c->mosaicRect.right > c->mosaicRect.left &&
                    c->mosaicRect.bottom > c->mosaicRect.top)
                {
                    const RECT fr = FrameRectOfRect(*c, c->mosaicRect);
                    MosaicApply(*c, fr);
                    // 帧已变：压暗层与选区还原都从帧取样，必须重建后再合成，
                    // 否则遮罩上看到的还是打码前的画面
                    RebuildDim(*c);
                    LOG_INFO(L"打码: 应用块 %ld,%ld %ldx%ld (共 %d 块)",
                             fr.left, fr.top, fr.right - fr.left,
                             fr.bottom - fr.top, (int)c->mosaicPatches.size());
                }
                Compose(*c);
            }
            return 0;
        }
        if (c->confirmed)
        {
            if (c->resizing)
            {
                ReleaseCapture();
                c->resizing   = false;
                c->resizeGrip = Grip::None;
                c->hoverGrip  = Grip::None;
                return 0;
            }
            if (c->pendingReselect)
            {
                // 没拖起来：当作普通单击，现有选区保持不变
                ReleaseCapture();
                c->pendingReselect = false;
                return 0;
            }
            return 0;
        }
        if (!c->dragging)
            return 0;
        ReleaseCapture();
        c->ptNow = POINT{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        // 最终结果只由「松开时的位移」决定：拖出去又拖回来仍算单击，
        // 否则会退化成 1~2px 的窄条（movedBeyondSlop 只负责拖动中的视觉切换）
        FinishSelection(*c);
        return 0;
    }

    case WM_LBUTTONDBLCLK:
        // 打码模式下双击无意义（连点两下会被当成两块极小的打码），直接吞掉
        if (c->mosaicMode)
            return 0;
        // 确认后双击选区内部 = 确认（截图流程等价于点"复制"；区域录制直接返回）
        if (c->confirmed && c->hasSel)
        {
            const POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            if (PtInRect(&c->sel, pt))
            {
                c->action = c->actionBar ? SnipAction::Copy : SnipAction::None;
                c->done   = true;
            }
        }
        return 0;

    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
        // 打码模式下右键 = 取消打码（丢弃本次修改并退回操作栏），
        // 不能直接把整次截图取消掉
        if (c->mosaicMode)
        {
            ExitMosaicMode(*c, false);
            return 0;
        }
        if (c->dragging || c->resizing || c->pendingReselect)
            ReleaseCapture();
        c->dragging        = false;
        c->resizing        = false;
        c->pendingReselect = false;
        c->canceled = true;
        c->done = true;
        return 0;

    case WM_KEYDOWN:
        // 打码模式：Esc = 取消打码（不是取消截图）、回车 = 完成。
        // 必须排在下面通用的 Esc 分支之前，否则一按 Esc 整张截图就没了
        if (c->mosaicMode)
        {
            if (wParam == VK_ESCAPE)
            {
                ExitMosaicMode(*c, false);
                return 0;
            }
            if (wParam == VK_RETURN)
            {
                ExitMosaicMode(*c, true);
                return 0;
            }
            return 0;   // 打码模式下不响应方向键微调选区等其它键
        }
        if (wParam == VK_ESCAPE)
        {
            if (c->dragging || c->resizing || c->pendingReselect)
                ReleaseCapture();
            c->dragging        = false;
            c->resizing        = false;
            c->pendingReselect = false;
            c->canceled = true;
            c->done = true;
            return 0;
        }
        if (c->confirmed)
        {
            // 操作栏显示后：回车 = 确认。截图流程等价于"复制"（最常用）；
            // 区域录制没有操作栏，回车即返回当前选区
            if (wParam == VK_RETURN)
            {
                c->action = c->actionBar ? SnipAction::Copy : SnipAction::None;
                c->done   = true;
                return 0;
            }
            // U = 解锁选区（标注 / 打码之后选区被冻结，用户需要显式放弃编辑才能再调整）
            if (c->lockSelection && wParam == 'U')
            {
                c->lockSelection = false;
                c->hoverGrip     = Grip::None;
                LOG_INFO(L"框选: 用户解锁选区，可重新调整（编辑结果将被丢弃）");
                Compose(*c);
                return 0;
            }
            // 方向键在确认态仍然微调选区（Shift = 10px）：框选精度靠它兜底。
            // 锁定态下直接跳过，否则每按一次都会走一遍无效的 ResizeSelection + 整屏重绘
            if (c->resizable && !c->lockSelection)
            {
                const int step = (GetAsyncKeyState(VK_SHIFT) & 0x8000) ? 10 : 1;
                int dx = 0, dy = 0;
                switch (wParam)
                {
                case VK_LEFT:  dx = -step; break;
                case VK_RIGHT: dx =  step; break;
                case VK_UP:    dy = -step; break;
                case VK_DOWN:  dy =  step; break;
                default: break;
                }
                if (dx || dy)
                {
                    // 无手柄按下时方向键微调右下角，等价于拖 BottomRight
                    const Grip g = (c->resizeGrip != Grip::None) ? c->resizeGrip
                                                                : Grip::BottomRight;
                    ResizeSelection(*c, c->sel, g, dx, dy);
                    Compose(*c);
                }
            }
            return 0;
        }
        // 方向键微调选区角点（Shift 步进 10px），回车直接确认
        if (c->dragging || c->hasSel)
        {
            const int step = (GetAsyncKeyState(VK_SHIFT) & 0x8000) ? 10 : 1;
            bool moved = false;
            switch (wParam)
            {
            case VK_LEFT:  c->ptNow.x -= step; moved = true; break;
            case VK_RIGHT: c->ptNow.x += step; moved = true; break;
            case VK_UP:    c->ptNow.y -= step; moved = true; break;
            case VK_DOWN:  c->ptNow.y += step; moved = true; break;
            case VK_RETURN:
                if (c->actionBar)
                {
                    // 快捷操作栏模式：回车与松开鼠标同义，先确认选区再显示操作栏
                    if (c->dragging)
                        ReleaseCapture();
                    FinishSelection(*c);
                }
                else if (c->hasSel && !c->dragging)
                {
                    c->full = false;
                    c->done = true;
                }
                return 0;
            default: break;
            }
            if (moved)
            {
                UpdateSel(*c);
                c->hasSel = true;
                Compose(*c);
            }
        }
        return 0;

    case WM_TIMER:
        if (wParam == kEscTimerId)
        {
            // 兜底：遮罩失焦后（用户点了其他窗口）WM_KEYDOWN 收不到 Esc，
            // 遮罩会卡住只能右键退出。用异步按键状态轮询，保证任何焦点下都能取消。
            // 不用 WH_KEYBOARD_LL：那会全局拦截键盘，风险与权限要求都高得多。
            const bool escDown = (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0;
            if (!escDown)
            {
                // 必须见到一次抬起才重新武装：从标注编辑器按 Esc 回来时按键可能
                // 还按着，不拦这一下会把刚画好的截图整张丢掉
                c->escArmed = true;
            }
            else if (c->escArmed)
            {
                // 打码模式下 Esc 只取消打码：兜底定时器同样要遵守，
                // 否则遮罩失焦时按 Esc 会直接丢掉整张截图
                if (c->mosaicMode)
                {
                    ExitMosaicMode(*c, false);
                    return 0;
                }
                if (c->dragging || c->resizing || c->pendingReselect)
                    ReleaseCapture();
                c->dragging        = false;
                c->resizing        = false;
                c->pendingReselect = false;
                c->canceled = true;
                c->done = true;
            }
        }

        // 图标按钮悬停文字提示：停留满 450ms 才显示，状态翻转时才重绘一次（不每秒空刷）
        if (!c->done)
        {
            const bool wantShow =
                (!c->mosaicMode && c->confirmed && c->actionBar &&
                 !c->dragging && !c->resizing && !c->pendingReselect &&
                 !c->shareOpen && c->barHover != BarNone &&
                 c->barHover == c->tipHover &&
                 (GetTickCount64() - c->tipHoverSince >= kTipDelayMs));
            if (wantShow != c->tipVisible)
            {
                c->tipVisible = wantShow;
                Compose(*c);
            }
        }
        return 0;

    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT && c->mosaicMode)
        {
            POINT pt{};
            if (GetCursorPos(&pt))
            {
                ScreenToClient(hWnd, &pt);
                if (HitMosaicBar(*c, pt) != BarNone)
                {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                    return TRUE;
                }
            }
            break;   // 其余位置用窗口类的十字光标（打码是拖矩形，不是移动选区）
        }
        if (LOWORD(lParam) == HTCLIENT && c->confirmed)
        {
            POINT pt{};
            if (GetCursorPos(&pt))
            {
                ScreenToClient(hWnd, &pt);
                if (HitActionBar(*c, pt) != BarNone)
                {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                    return TRUE;
                }
                if (c->resizable)
                {
                    const Grip g = c->resizing ? c->resizeGrip : HitGrip(*c, pt);
                    if (g != Grip::None)
                    {
                        SetCursor(LoadCursorForGrip(g));
                        return TRUE;
                    }
                }
            }
        }
        break;

    case WM_IME_SETCONTEXT:
    case WM_IME_NOTIFY:
    case WM_IME_STARTCOMPOSITION:
    case WM_IME_COMPOSITION:
    case WM_IME_ENDCOMPOSITION:
        // 遮罩永不输入文字：直接吞掉，不建 IME 组字/候选窗口。
        // 豆包输入法 tsf-oime-core.dll 曾在本机窗口取焦点时崩溃（0xc0000005@0x1df48），
        // 解绑后可降低其介入概率（缓解，非根治；根治需输入法方修复或用户侧切换输入法）。
        return 0;

    case WM_PAINT:
    {
        PAINTSTRUCT ps{};
        BeginPaint(hWnd, &ps);
        Compose(*c);
        EndPaint(hWnd, &ps);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_DESTROY:
        // 兜底：窗口被任何路径销毁（Alt+F4 走 WM_CLOSE → DestroyWindow）都必须让
        // 模态循环看到「已结束」。原先这里直接 return，c.done 仍为 false，
        // 而定时器随窗口消失，循环会永久卡在 WaitMessage()，表现为程序假死。
        // 且外部销毁没有经过正常结束路径，此时 c.sel 往往还是空矩形：若只置
        // done 不置 canceled，RunSnipping 会按「用户已确认」返回，截图存下一张
        // 1x1 的图、区域录制退化成整屏。正常结束都先置了 done，故按 done 判断
        if (c)
        {
            if (!c->done)
                c->canceled = true;
            c->done = true;
        }
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

void ReleaseGdi(SnipCtx& c)
{
    if (c.hFont)    { DeleteObject(c.hFont);    c.hFont = nullptr; }
    if (c.hdcWork)  { SelectObject(c.hdcWork, c.oldWork);  DeleteDC(c.hdcWork);  c.hdcWork = nullptr; }
    if (c.hdcDim)   { SelectObject(c.hdcDim, c.oldDim);    DeleteDC(c.hdcDim);   c.hdcDim = nullptr; }
    if (c.hdcFrame) { SelectObject(c.hdcFrame, c.oldFrame); DeleteDC(c.hdcFrame); c.hdcFrame = nullptr; }
    if (c.hbmWork)  { DeleteObject(c.hbmWork);  c.hbmWork = nullptr; }
    if (c.hbmDim)   { DeleteObject(c.hbmDim);   c.hbmDim = nullptr; }
    if (c.hbmFrame) { DeleteObject(c.hbmFrame); c.hbmFrame = nullptr; }
}

}   // namespace

// ---------------------------------------------------------------------------
// 对外入口
// ---------------------------------------------------------------------------
bool RunSnipping(HINSTANCE hinst, const ImageBGRA& frame, SnipSelection& out,
                 bool windowPick, bool actionBar, AnnotateStyle* annotStyle,
                 const RECT* srcRect, ID3D11Device* device, int longShotFill,
                 bool autoLongShot, std::function<void()> suspendPreview,
                 std::function<void()> resumePreview, bool autoTranslate)
{
    out = SnipSelection{};
    BarIcons::EnsureLoaded();   // 幂等：首次进框选时从 exe 资源解码图标并缓存 alpha
    // 没有传标注样式时用一个临时对象：样式只用于预选工具/颜色/线宽，
    // 截图流程会传配置里的持久化样式，区域录制等传 nullptr 也不影响功能
    AnnotateStyle localStyle;
    if (!annotStyle)
        annotStyle = &localStyle;
    if (!frame.Valid())
    {
        LOG_ERR(L"框选: 底图无效, 无法进入框选");
        return false;
    }

    // 遮罩铺满整个虚拟屏，让所有显示器一起压暗（原先只盖主显示器，多屏时其他屏毫无变化，
    // 观感割裂）。底图不一定来自主显示器：捕获源可以是任意显示器，也可以是某个窗口，
    // 故这里优先用调用方给的真实来源矩形，取不到才退回主显示器（旧行为）
    MONITORINFO mi{ sizeof(mi) };
    HMONITOR hmon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    if (!GetMonitorInfoW(hmon, &mi))
        mi.rcMonitor = RECT{ 0, 0, GetSystemMetrics(SM_CXSCREEN),
                                GetSystemMetrics(SM_CYSCREEN) };
    RECT mon = mi.rcMonitor;
    if (srcRect && srcRect->right > srcRect->left && srcRect->bottom > srcRect->top)
        mon = *srcRect;   // 冻结帧的真实屏幕位置（显示器矩形，或窗口的可见矩形）

    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 0 || vh <= 0)   // 取不到虚拟屏参数时退回主显示器：单显示器环境下完全等价
    {
        vx = mon.left;
        vy = mon.top;
        vw = mon.right - mon.left;
        vh = mon.bottom - mon.top;
    }
    // 来源界面可能超出虚拟屏（窗口跨屏/落在负坐标），把遮罩扩到能覆盖两者，
    // 否则窗口的一部分会落在遮罩外，既看不到也框不到
    {
        const int x0 = std::min(vx, (int)mon.left);
        const int y0 = std::min(vy, (int)mon.top);
        const int x1 = std::max(vx + vw, (int)mon.right);
        const int y1 = std::max(vy + vh, (int)mon.bottom);
        vx = x0;
        vy = y0;
        vw = x1 - x0;
        vh = y1 - y0;
    }
    if (vw <= 0 || vh <= 0)
    {
        LOG_ERR(L"框选: 显示器矩形无效 %dx%d", vw, vh);
        return false;
    }

    static bool clsReady = false;
    if (!clsReady)
    {
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.style         = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;   // 双击确认需要 CS_DBLCLKS
        wc.lpfnWndProc   = SnipProc;
        wc.hInstance     = hinst;
        wc.hCursor       = LoadCursor(nullptr, IDC_CROSS);
        wc.lpszClassName = kSnipClass;
        if (!RegisterClassExW(&wc))
        {
            LOG_ERR(L"框选: 注册窗口类失败(0x%08lX)", GetLastError());
            return false;
        }
        clsReady = true;
    }

    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED,
                                kSnipClass, L"Capture - 框选截图",
                                WS_POPUP, vx, vy, vw, vh,
                                nullptr, nullptr, hinst, nullptr);
    if (!hwnd)
    {
        LOG_ERR(L"框选: 创建遮罩窗口失败(0x%08lX)", GetLastError());
        return false;
    }

    // 遮罩不需要任何文字输入：解绑 IME（IMM），避免第三方输入法在取焦点时介入。
    // 仅缓解：豆包 tsf-oime-core.dll 的崩溃发生在 TSF 侧，IMM 解绑不能保证掐断；
    // 线程级 ImmDisableTextFrameService 已实测不可用（本机恒返回 FALSE），故未采用。
    ImmAssociateContext(hwnd, nullptr);

    // 多屏：先合成一张「整个虚拟屏」的底图，让每个显示器都有真实画面。
    // 主显示器那块用调用方给的冻结帧（它是唯一保证不含本程序窗口的画面），
    // 其余显示器抓一份桌面快照（GDI 抓不到的窗口区域会是黑的，可接受）。
    // 合成后 monX/Y/W/H 与 frameW/H 都变成虚拟屏，坐标映射因此退化为恒等，
    // RebuildDim / 放大镜 / 打码 / 标注全都不需要改
    ImageBGRA virtualFrame;
    const ImageBGRA* srcFramePtr = &frame;
    bool multiMon = (vw != (mon.right - mon.left) || vh != (mon.bottom - mon.top) ||
                     vx != mon.left || vy != mon.top);
    // 多屏合成要一次性分配 3~4 张虚拟屏大小的缓冲（三屏 4K 约 265MB）。分配失败
    // 会抛 bad_alloc 直接 terminate，而此时主窗口已 SW_HIDE，用户只看到程序消失。
    // 故先试分配一次当「预检」：失败就退回「只有来源那块底图」的单屏路径。
    // 真正的像素由下面 GetDIBits 填进来（这块预分配只是把失败提前到可控处）
    if (multiMon)
    {
        try
        {
            virtualFrame.pixels.assign((size_t)vw * (size_t)vh * 4, 0);
        }
        catch (...)
        {
            LOG_WARN(L"多屏底图分配失败(%dx%d), 回退为仅来源显示器底图", vw, vh);
            virtualFrame.Clear();
            multiMon = false;
        }
    }
    if (multiMon)
    {
        virtualFrame.w = (UINT)vw;
        virtualFrame.h = (UINT)vh;
        HDC screen = GetDC(nullptr);
        HDC mem = CreateCompatibleDC(screen);
        // 先铺桌面快照：整块虚拟屏一次 BitBlt（负坐标由源点参数处理）
        HDC desk = GetDC(nullptr);
        HBITMAP bmp = CreateCompatibleBitmap(screen, vw, vh);
        if (bmp)
        {
            HGDIOBJ oldBmp = SelectObject(mem, bmp);
            BitBlt(mem, 0, 0, vw, vh, desk, vx, vy, SRCCOPY);
            // 主显示器那块改用冻结帧覆盖（1:1 拷贝，尺寸一致时不做缩放）
            HDC frameDc = CreateCompatibleDC(screen);
            void* fb = nullptr;
            HBITMAP fbm = CreateTopDownDib(screen, (int)frame.w, (int)frame.h, &fb);
            if (fbm && fb && frame.Stride() == (size_t)frame.w * 4)
            {
                memcpy(fb, frame.pixels.data(), frame.pixels.size());
                HGDIOBJ oldF = SelectObject(frameDc, fbm);
                // 冻结帧按「来源矩形」摆放（mon 已替换成真实来源），窗口来源时
                // 这里是窗口的屏幕矩形；尺寸与帧不一致才缩放（窗口跨屏被夹过时）
                const int dstX = mon.left - vx;
                const int dstY = mon.top - vy;
                const int dstW = mon.right - mon.left;
                const int dstH = mon.bottom - mon.top;
                SetStretchBltMode(mem, COLORONCOLOR);
                if (dstW == (int)frame.w && dstH == (int)frame.h)
                    BitBlt(mem, dstX, dstY, dstW, dstH, frameDc, 0, 0, SRCCOPY);
                else
                    StretchBlt(mem, dstX, dstY, dstW, dstH,
                               frameDc, 0, 0, (int)frame.w, (int)frame.h, SRCCOPY);
                SelectObject(frameDc, oldF);
            }
            if (fbm) DeleteObject(fbm);
            DeleteDC(frameDc);
            // GetDIBits 要求位图「没有被选进任何 DC」，必须先解选再取像素
            SelectObject(mem, oldBmp);
            BITMAPINFO bi{};
            bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth       = vw;
            bi.bmiHeader.biHeight      = -vh;   // 自上而下，与 ImageBGRA 一致
            bi.bmiHeader.biPlanes      = 1;
            bi.bmiHeader.biBitCount    = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            if (GetDIBits(mem, bmp, 0, (UINT)vh, virtualFrame.pixels.data(), &bi,
                          DIB_RGB_COLORS) == 0)
            {
                LOG_WARN(L"框选: 虚拟屏底图取像素失败，回退主显示器底图");
                virtualFrame.Clear();
            }
            else
            {
                // BI_RGB 的 32bpp DIB 不保证 alpha 字节：为 0 时存 PNG 会整张透明
                // （剪贴板 CF_DIB 不看 alpha，所以「复制正常、保存全透明」）
                for (size_t i = 3; i < virtualFrame.pixels.size(); i += 4)
                    virtualFrame.pixels[i] = 255;
            }
        }
        if (desk) ReleaseDC(nullptr, desk);
        DeleteDC(mem);
        if (bmp) DeleteObject(bmp);
        if (screen) ReleaseDC(nullptr, screen);
        if (virtualFrame.Valid())
            srcFramePtr = &virtualFrame;
        else
            LOG_WARN(L"框选: 多屏底图合成失败，仅主显示器有底图");
    }

    SnipCtx c;
    c.hwnd       = hwnd;
    c.winW       = vw;
    c.winH       = vh;
    c.originX    = vx;
    c.originY    = vy;
    c.pickWindow = windowPick;
    c.actionBar  = actionBar;
    c.annotStyle = annotStyle;
    c.srcFrame   = srcFramePtr;
    c.device     = device;
    c.longShotFill = longShotFill;
    c.autoLongShot = autoLongShot;
    c.autoTranslate = autoTranslate;
    c.suspendPreview = std::move(suspendPreview);
    c.resumePreview  = std::move(resumePreview);
    // 主显示器矩形换算到窗口坐标系（区域录制返回时换算回原帧坐标要用）
    c.primRect    = RECT{ mon.left - vx, mon.top - vy,
                          mon.right - vx, mon.bottom - vy };
    c.primFrameW  = frame.w;
    c.primFrameH  = frame.h;
    if (srcFramePtr == &virtualFrame)
    {
        // 合成底图 = 整个虚拟屏：坐标映射变成恒等，下面所有逻辑无需感知多屏
        c.frameW = (UINT)vw;
        c.frameH = (UINT)vh;
        c.monX = 0;
        c.monY = 0;
        c.monW = vw;
        c.monH = vh;
    }
    else
    {
        c.frameW = frame.w;
        c.frameH = frame.h;
        // 单显示器：主显示器矩形即整个窗口，与原逻辑完全等价
        c.monX   = mon.left - vx;
        c.monY   = mon.top  - vy;
        c.monW   = mon.right - mon.left;
        c.monH   = mon.bottom - mon.top;
    }

    HDC ref = GetDC(nullptr);
    c.dpi = GetDeviceCaps(ref, LOGPIXELSY);
    if (c.dpi < 96)
        c.dpi = 96;
    c.gripPx = std::max(MulDiv(8, c.dpi, 96), 6);

    void* bits = nullptr;
    c.hbmFrame = CreateTopDownDib(ref, (int)c.frameW, (int)c.frameH, &bits);
    c.frameBits = (BYTE*)bits;
    if (bits && c.srcFrame && c.srcFrame->Stride() == (size_t)c.frameW * 4)
        memcpy(bits, c.srcFrame->pixels.data(), c.srcFrame->pixels.size());

    void* bitsWork = nullptr;
    c.hbmDim  = CreateTopDownDib(ref, vw, vh, (void**)&c.dimBits);
    c.hbmWork = CreateTopDownDib(ref, vw, vh, &bitsWork);
    c.workBits = (BYTE*)bitsWork;

    if (c.hbmFrame) { c.hdcFrame = CreateCompatibleDC(ref); c.oldFrame = SelectObject(c.hdcFrame, c.hbmFrame); }
    if (c.hbmDim)   { c.hdcDim   = CreateCompatibleDC(ref); c.oldDim   = SelectObject(c.hdcDim,   c.hbmDim); }
    if (c.hbmWork)  { c.hdcWork  = CreateCompatibleDC(ref); c.oldWork  = SelectObject(c.hdcWork,  c.hbmWork); }
    ReleaseDC(nullptr, ref);

    if (!c.hdcFrame || !c.hdcDim || !c.hdcWork)
    {
        LOG_ERR(L"框选: 创建位图/DC 失败");
        DestroyWindow(hwnd);
        ReleaseGdi(c);
        return false;
    }

    // 压暗底图只在初始化时算一次：先把帧拉伸到「有底图的矩形」，
    // 其余区域（合成失败时才有）填同色深底，再只对有底图的区域逐通道乘系数。
    // 这样鼠标移动时只有两次 Blt，压暗这类逐像素运算不会跟着鼠标走。
    // 标注会改写帧 DIB，故这一段提成 RebuildDim，标注完成后要重跑一次
    RebuildDim(c);

    const int fontPx = -MulDiv(kFontPx, c.dpi, 96);
    c.hFont = CreateFontW(fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                          DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                          CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                          L"Microsoft YaHei");

    g_ctx = &c;
    // 遮罩一出现就识别光标下的窗口，用户不动鼠标也能看到高亮目标
    POINT cur{};
    if (GetCursorPos(&cur))
        UpdateHover(c, POINT{ cur.x - c.originX, cur.y - c.originY });
    Compose(c);   // UpdateHover 只更新状态，这里保证首帧一定推送
    ShowWindow(hwnd, SW_SHOW);
    // Esc 兜底轮询：遮罩失焦后 WM_KEYDOWN 收不到 Esc，靠定时器里的异步按键状态取消
    SetTimer(hwnd, kEscTimerId, kEscTimerMs, nullptr);
    SetForegroundWindow(hwnd);
    SetFocus(hwnd);
    LOG_INFO(L"框选: 遮罩已显示 %dx%d (底图 %ux%u%s)", vw, vh, c.frameW, c.frameH,
             (srcFramePtr == &virtualFrame) ? L", 多屏合成" : L"");

    // ---- 模态消息循环 ----
    // 只处理遮罩窗口自身的消息：主窗口已隐藏，且要避免嵌套分发主窗口的
    // 热键/托盘消息导致重入（WM_QUIT 必须放行，否则退出会被吞掉）
    MSG msg{};
    while (!c.done)
    {
        // 点「标注」后先进标注编辑器：遮罩必须先隐藏（否则编辑器会被它盖住），
        // 编辑完成再把标注图写回帧缓冲、重新显示操作栏。
        // 放在循环顶部而不是消息处理里，是为了避免在 WndProc 里再开一层模态循环
        if (c.pendingAnnotate)
        {
            c.pendingAnnotate = false;
            ShowWindow(hwnd, SW_HIDE);
            // 进标注前解除 Esc 兜底：标注里按 Esc 是"取消标注"，那一下不该被
            // 遮罩的定时器当成"取消整次截图"
            c.escArmed = false;

            ImageBGRA crop;
            // 二次标注要以「上一次的标注结果」为底，否则第二次会把第一遍的图形全丢掉
            // 底图可能是多屏合成图，必须从 c.srcFrame 裁（不能再用调用方的主显示器帧）
            bool haveCrop = c.annotated
                                ? (crop = c.edited, true)
                                : (c.srcFrame ? CropImage(*c.srcFrame, FrameRectOf(c), crop)
                                              : false);
            if (!haveCrop)
            {
                LOG_ERR(L"标注: 选区裁剪失败");
            }
            else
            {
                ImageBGRA marked;
                if (RunAnnotator(hinst, crop, marked, *c.annotStyle))
                {
                    c.edited    = std::move(marked);
                    c.annotated = true;
                    // 标注结果与当前选区尺寸一一对应：此后必须冻结选区，
                    // 否则用户拖一下手柄就会让图形与画面错位（DropAnnotation 虽然会还原，
                    // 但用户看到的是「刚画好的图突然全没了」）
                    c.lockSelection = true;
                    // 标注图替换帧缓冲里对应区域：之后选复制/保存/另存为都直接
                    // 用调用方从 edited 取像素，遮罩画面也同步显示标注结果
                    if (c.frameBits)
                    {
                        const RECT fr = FrameRectOf(c);
                        for (int y = fr.top; y < fr.bottom; ++y)
                        {
                            const BYTE* s = c.edited.pixels.data() +
                                            (size_t)(y - fr.top) * c.edited.Stride();
                            BYTE* d = c.frameBits + (size_t)y * (size_t)c.frameW * 4 +
                                      (size_t)fr.left * 4;
                            memcpy(d, s, (size_t)c.edited.w * 4);
                        }
                        // 记下标注结果在帧里占的位置：之后用户若拖动选区，
                        // 要按这块矩形把原始像素还原回去（见 DropAnnotation）
                        c.annotFrameRect = fr;
                        // 压暗层与选区还原都从帧 DIB 取样，帧已变，需重建压暗层
                        RebuildDim(c);
                    }
                    LOG_INFO(L"标注: 完成 %ux%u", c.edited.w, c.edited.h);
                }
                else
                {
                    LOG_INFO(L"标注: 用户取消");
                }
            }

            c.hasHover = false;
            c.shareOpen = false;
            c.barHover  = BarNone;
            ShowWindow(hwnd, SW_SHOW);
            SetForegroundWindow(hwnd);
            SetFocus(hwnd);
            Compose(c);
        }

        // 点「长截屏」后进长截屏引擎：遮罩隐藏（否则长图里会拍进压暗层），
        // 引擎自己开捕获会话并逐屏滚动取帧。结果尺寸与选区不同，只能放 edited
        if (c.pendingLongShot)
        {
            c.pendingLongShot = false;
            ShowWindow(hwnd, SW_HIDE);
            // 进长截屏前解除 Esc 兜底：引擎自己也用 Esc 取消，那一下不该被
            // 遮罩的定时器重复处理（回来后会重新武装）
            c.escArmed = false;

            // 选区在虚拟屏坐标系里的矩形（= 遮罩客户区坐标 + 窗口原点）。
            // 引擎要拿它去开「选区所在显示器」的捕获会话并裁剪
            RECT selScreen{};
            if (c.full)
            {
                selScreen = RECT{ c.originX + c.monX, c.originY + c.monY,
                                  c.originX + c.monX + c.monW,
                                  c.originY + c.monY + c.monH };
            }
            else
            {
                selScreen = RECT{ c.originX + c.sel.left, c.originY + c.sel.top,
                                  c.originX + c.sel.right, c.originY + c.sel.bottom };
            }

            if (!c.device)
            {
                LOG_ERR(L"长截屏: 未提供 D3D 设备，无法启动");
                MessageBoxW(hwnd, L"长截屏不可用：缺少图形设备。", L"长截屏",
                            MB_OK | MB_ICONWARNING);
            }
            else
            {
                // 首屏：从冻结帧裁（引擎拿到捕获首帧前先用它兜底，也保证
                // 结果图第一屏与用户框选时看到的完全一致）
                ImageBGRA firstView;
                if (c.srcFrame)
                {
                    const RECT fr = c.full ? RECT{ c.monX, c.monY,
                                                   c.monX + c.monW, c.monY + c.monH }
                                           : FrameRectOf(c);
                    if (!CropImage(*c.srcFrame, fr, firstView))
                        LOG_WARN(L"长截屏: 首屏裁剪失败，将由捕获首帧代替");
                }

                LongShotOptions opt;
                opt.fillMode    = c.longShotFill;
                opt.interactive = true;

                // 同一台显示器不能有两个 WGC 会话：先让调用方停掉预览，
                // 跑完（无论成败）必须恢复，否则主界面预览就再也不动了
                if (c.suspendPreview)
                    c.suspendPreview();

                ImageBGRA shot;
                std::wstring lsErr;
                const bool okLs = RunLongShot(hinst, c.device, firstView, selScreen,
                                              opt, shot, lsErr);

                if (c.resumePreview)
                    c.resumePreview();

                if (okLs && shot.Valid())
                {
                    c.edited      = std::move(shot);
                    c.annotated   = true;   // 调用方据此直接用 edited
                    c.longShotDone = true;
                    // 长图高度与选区不同，绝不能写回帧缓冲（尺寸对不上），
                    // 也不能解锁选区——它已与结果图无关，锁住避免误拖
                    c.lockSelection = true;
                    LOG_INFO(L"长截屏: 结果 %ux%u", c.edited.w, c.edited.h);
                    if (!lsErr.empty())
                        MessageBoxW(hwnd, lsErr.c_str(), L"长截屏", MB_OK | MB_ICONINFORMATION);
                }
                else
                {
                    LOG_INFO(L"长截屏: 未生成结果 (%ls)",
                             lsErr.empty() ? L"用户取消" : lsErr.c_str());
                    if (!lsErr.empty())
                        MessageBoxW(hwnd, lsErr.c_str(), L"长截屏", MB_OK | MB_ICONWARNING);
                }
            }

            c.hasHover  = false;
            c.shareOpen = false;
            c.barHover  = BarNone;
            ShowWindow(hwnd, SW_SHOW);
            SetForegroundWindow(hwnd);
            SetFocus(hwnd);
            Compose(c);
        }

        if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            if (msg.message == WM_QUIT)
            {
                c.canceled = true;
                c.done = true;
                PostQuitMessage((int)msg.wParam);
                break;
            }
            if (msg.hwnd == hwnd)
            {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            // 注意：别的窗口的消息（托盘/热键/第二个实例唤醒）在这里被丢弃是
            // 有意的——不能直接 PostMessage 重投，那会被下一轮 PeekMessage 立刻
            // 取走再重投，形成死循环把 CPU 占满。用户点托盘「退出」需要先结束
            // 框选（Esc/右键），这一点与改动前一致，属于既有取舍
        }
        else
        {
            WaitMessage();
        }
    }

    KillTimer(hwnd, kEscTimerId);
    DestroyWindow(hwnd);
    g_ctx = nullptr;
    ReleaseGdi(c);

    if (c.canceled)
    {
        LOG_INFO(L"框选: 用户取消");
        return false;
    }

    out.ok = true;
    out.fullScreen = c.full;
    out.action = c.action;
    out.annotated = c.annotated;
    out.targetWnd = c.longShotTarget;
    if (c.annotated)
        out.edited = std::move(c.edited);

    // 选区当前处于「底图坐标」：多屏时底图是整个虚拟屏，单屏时就是主显示器帧。
    // 截图流程的调用方看到 annotated 就直接用 edited，否则要按 px 自己从主显示器
    // 帧裁剪——所以跨屏选区必须在这里现裁一张、按 annotated 返回，否则它裁不出来。
    // 区域录制（actionBar == false）拿的是主显示器帧坐标，必须换算回去（跨屏则夹回）。
    const RECT selRect = c.full ? RECT{ c.monX, c.monY, c.monX + c.monW, c.monY + c.monH }
                                : FrameRectOf(c);
    const bool fromVirtual = (c.frameW != c.primFrameW || c.frameH != c.primFrameH);

    // 选区在虚拟屏坐标系里的矩形：长截屏要拿它去重开捕获会话并裁剪，
    // 而 px 只是「相对帧左上角」的偏移，换算不出屏幕位置。
    // 底图坐标 + 遮罩原点 = 屏幕坐标（单屏时底图原点就是主显示器原点）
    out.screenPx = RECT{ c.originX + selRect.left,  c.originY + selRect.top,
                         c.originX + selRect.right, c.originY + selRect.bottom };

    if (!actionBar)
    {
        // 区域录制：夹回主显示器矩形后按原始映射换算成帧像素
        RECT r = selRect;
        if (!IntersectRect(&r, &r, &c.primRect) || r.right <= r.left || r.bottom <= r.top)
            r = c.primRect;
        if (r.left < c.primRect.left || r.top < c.primRect.top ||
            r.right > c.primRect.right || r.bottom > c.primRect.bottom)
        {
            r.left   = ClampI(r.left,   c.primRect.left, c.primRect.right);
            r.top    = ClampI(r.top,    c.primRect.top,  c.primRect.bottom);
            r.right  = ClampI(r.right,  c.primRect.left, c.primRect.right);
            r.bottom = ClampI(r.bottom, c.primRect.top,  c.primRect.bottom);
            LOG_WARN(L"区域录制: 选区跨到其他显示器，已夹回主显示器范围");
        }
        const int pw = (int)c.primRect.right - (int)c.primRect.left;
        const int ph = (int)c.primRect.bottom - (int)c.primRect.top;
        const double sx = pw > 0 ? (double)c.primFrameW / pw : 1.0;
        const double sy = ph > 0 ? (double)c.primFrameH / ph : 1.0;
        out.px.left   = ClampI((int)((r.left   - c.primRect.left) * sx + 0.5), 0, (int)c.primFrameW);
        out.px.top    = ClampI((int)((r.top    - c.primRect.top)  * sy + 0.5), 0, (int)c.primFrameH);
        out.px.right  = ClampI((int)((r.right  - c.primRect.left) * sx + 0.5), 0, (int)c.primFrameW);
        out.px.bottom = ClampI((int)((r.bottom - c.primRect.top)  * sy + 0.5), 0, (int)c.primFrameH);
        if (out.px.right <= out.px.left || out.px.bottom <= out.px.top)
            out.px = RECT{ 0, 0, (LONG)c.primFrameW, (LONG)c.primFrameH };
        out.fullScreen = (out.px.left == 0 && out.px.top == 0 &&
                          out.px.right == (LONG)c.primFrameW &&
                          out.px.bottom == (LONG)c.primFrameH);
    }
    else
    {
        out.px = selRect;
        if (c.full)
            out.px = RECT{ 0, 0, (LONG)c.frameW, (LONG)c.frameH };
        // 多屏底图：调用方手里的主显示器帧裁不出这块选区，必须这里现裁一张。
        // 标注过的话 edited 已经是最终图，不要覆盖
        if (fromVirtual && !out.annotated && c.srcFrame)
        {
            ImageBGRA crop;
            if (CropImage(*c.srcFrame, out.px, crop))
            {
                out.edited    = std::move(crop);
                out.annotated = true;
            }
            else
            {
                LOG_ERR(L"框选: 多屏选区裁剪失败");
            }
        }
    }

    LOG_INFO(L"框选: 结果 %ld,%ld %ldx%ld (整屏=%d, 动作=%d, 标注=%d)",
             out.px.left, out.px.top, out.px.right - out.px.left,
             out.px.bottom - out.px.top, c.full ? 1 : 0, (int)out.action,
             out.annotated ? 1 : 0);
    return true;
}
