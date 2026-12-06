#include "pin_window.h"
#include "core/log.h"
#include <imm.h>
#include <new>          // std::nothrow
#include <cstring>      // memcpy
#include <vector>

namespace {

const wchar_t kPinClass[] = L"CapturePinWindowClass";
constexpr int kMinZoomPct = 25;
constexpr int kMaxZoomPct = 400;
constexpr int kCascadeStep = 24;     // 新贴图相对上一个的偏移
constexpr int kBorderPx    = 1;      // 描边宽度（暗色，避免白底图糊在白色窗口上）

// 每个贴图窗口一份状态，挂在 GWLP_USERDATA 上
struct PinState
{
    HDC     memDC  = nullptr;   // 选中 hbm 的内存 DC
    HBITMAP hbm    = nullptr;   // 图像 DIB（始终是原尺寸）
    int     imgW   = 0, imgH   = 0;
    int     zoomPct = 100;
    int     cascade = 0;        // 级联序号，仅用于初始摆放
};

std::vector<HWND> g_pins;        // 仅 UI 线程访问
HINSTANCE g_hinst = nullptr;
bool g_classRegistered = false;

PinState* StateOf(HWND hwnd)
{
    return reinterpret_cast<PinState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
}

void DestroyPin(HWND hwnd)
{
    PinState* st = StateOf(hwnd);
    if (st)
    {
        if (st->memDC) { DeleteDC(st->memDC); st->memDC = nullptr; }
        if (st->hbm)   { DeleteObject(st->hbm); st->hbm = nullptr; }
        delete st;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    }
    for (size_t i = 0; i < g_pins.size(); ++i)
    {
        if (g_pins[i] == hwnd)
        {
            g_pins.erase(g_pins.begin() + i);
            break;
        }
    }
    DestroyWindow(hwnd);
}

// 按 zoom 算出窗口客户区尺寸（不含描边）
void ClientSizeOf(const PinState& st, int& w, int& h)
{
    w = (int)((long long)st.imgW * st.zoomPct / 100);
    h = (int)((long long)st.imgH * st.zoomPct / 100);
    if (w < 32) w = 32;
    if (h < 32) h = 32;
}

// 窗口总尺寸 = 客户区 + 两侧描边
void WindowSizeOf(const PinState& st, int& w, int& h)
{
    ClientSizeOf(st, w, h);
    w += kBorderPx * 2;
    h += kBorderPx * 2;
}

// 以光标位置为基准调整缩放：缩放后光标下的图像内容保持不动。
// 早前绕窗口中心缩放，放大 200%/400% 时光标下的内容会漂走，用户得重新找位置
void ApplyZoom(HWND hwnd, PinState* st, int newPct)
{
    if (newPct < kMinZoomPct) newPct = kMinZoomPct;
    if (newPct > kMaxZoomPct) newPct = kMaxZoomPct;
    if (newPct == st->zoomPct)
        return;

    RECT wr{};
    GetWindowRect(hwnd, &wr);
    const int oldW = wr.right - wr.left;
    const int oldH = wr.bottom - wr.top;

    // 光标在旧窗口内的相对比例；光标不在窗口内时退回中心缩放
    double fx = 0.5, fy = 0.5;
    POINT cur{};
    const bool cursorInside = GetCursorPos(&cur) != FALSE &&
                              cur.x >= wr.left && cur.x < wr.right &&
                              cur.y >= wr.top && cur.y < wr.bottom &&
                              oldW > 0 && oldH > 0;
    if (cursorInside)
    {
        fx = (double)(cur.x - wr.left) / (double)oldW;
        fy = (double)(cur.y - wr.top) / (double)oldH;
    }

    st->zoomPct = newPct;
    int ww = 0, wh = 0;
    WindowSizeOf(*st, ww, wh);
    const int left = cursorInside ? (int)(cur.x - fx * ww)
                                  : (wr.left + wr.right) / 2 - ww / 2;
    const int top  = cursorInside ? (int)(cur.y - fy * wh)
                                  : (wr.top + wr.bottom) / 2 - wh / 2;
    SetWindowPos(hwnd, HWND_TOPMOST, left, top, ww, wh,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(hwnd, nullptr, FALSE);
}

LRESULT CALLBACK PinProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    // 本窗口不输入文字：解绑 IMM 并吞掉 IME 消息（与框选遮罩/标注窗口同策略）
    case WM_IME_SETCONTEXT:
    case WM_IME_NOTIFY:
    case WM_IME_STARTCOMPOSITION:
    case WM_IME_COMPOSITION:
    case WM_IME_ENDCOMPOSITION:
        return 0;

    case WM_NCHITTEST:
    {
        // 客户区整块当作标题栏：直接调用系统的拖动循环，无需自己跟踪鼠标。
        // 双击的「最大化」由下面的 WM_NCLBUTTONDBLCLK 拦掉（改为关闭）
        const LRESULT hit = DefWindowProcW(hwnd, msg, wp, lp);
        return (hit == HTCLIENT) ? HTCAPTION : hit;
    }

    case WM_NCLBUTTONDBLCLK:
        DestroyPin(hwnd);   // 双击关闭（不进入最大化）
        return 0;

    // 客户区被 HTCAPTION 接管后，右键/中键走的是非客户区消息（WM_NCRBUTTONUP…），
    // 下面那对 WM_RBUTTONUP/WM_MBUTTONUP 永远收不到——右键关闭此前是死代码
    case WM_NCRBUTTONDOWN:
    case WM_NCMBUTTONDOWN:
        return 0;

    case WM_NCRBUTTONUP:
    case WM_NCMBUTTONUP:
        DestroyPin(hwnd);
        return 0;

    case WM_RBUTTONUP:
    case WM_MBUTTONUP:
        DestroyPin(hwnd);
        return 0;

    case WM_MOUSEWHEEL:
    {
        PinState* st = StateOf(hwnd);
        if (!st)
            return 0;
        const int delta = GET_WHEEL_DELTA_WPARAM(wp);
        // 每格 10%，Ctrl 按住时 2%（微调）
        const bool fine = (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL) != 0;
        const int step = (delta > 0 ? 1 : -1) * (fine ? 2 : 10);
        ApplyZoom(hwnd, st, st->zoomPct + step);
        return 0;
    }

    case WM_KEYDOWN:
        if (wp == VK_ESCAPE)
        {
            DestroyPin(hwnd);
            return 0;
        }
        break;

    case WM_PAINT:
    {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);

        PinState* st = StateOf(hwnd);
        if (st && st->memDC && st->hbm)
        {
            // 描边：先铺一层暗色底，再把图像画在内缩 kBorderPx 的矩形里
            HBRUSH br = CreateSolidBrush(RGB(52, 58, 72));
            FillRect(dc, &rc, br);
            DeleteObject(br);

            SetStretchBltMode(dc, HALFTONE);
            SetBrushOrgEx(dc, 0, 0, nullptr);
            StretchBlt(dc, kBorderPx, kBorderPx, rc.right - kBorderPx * 2,
                       rc.bottom - kBorderPx * 2, st->memDC, 0, 0,
                       st->imgW, st->imgH, SRCCOPY);
        }
        else
        {
            FillRect(dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
        }
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;   // 全部在 WM_PAINT 里画，避免闪烁

    case WM_DESTROY:
        DestroyPin(hwnd);
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}   // namespace

bool CreatePinWindow(HINSTANCE hinst, const ImageBGRA& img)
{
    if (!img.Valid())
        return false;

    if (!g_classRegistered)
    {
        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.style         = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc   = PinProc;
        wc.hInstance     = hinst;
        wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kPinClass;
        if (!RegisterClassExW(&wc))
        {
            LOG_ERR(L"贴图: 窗口类注册失败");
            return false;
        }
        g_classRegistered = true;
        g_hinst = hinst;
    }

    // 图像 DIB（top-down 32bpp，与 ImageBGRA 内存同构，整块 memcpy 即可）
    BITMAPINFO bi{};
    bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth       = (LONG)img.w;
    bi.bmiHeader.biHeight      = -(LONG)img.h;
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC screen = GetDC(nullptr);
    HBITMAP hbm = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HDC memDC = hbm ? CreateCompatibleDC(screen) : nullptr;
    if (screen)
        ReleaseDC(nullptr, screen);
    if (!hbm || !memDC)
    {
        if (memDC) DeleteDC(memDC);
        if (hbm)   DeleteObject(hbm);
        LOG_ERR(L"贴图: 创建图像位图失败 (%ux%u)", img.w, img.h);
        return false;
    }
    SelectObject(memDC, hbm);
    memcpy(bits, img.pixels.data(), (size_t)img.w * img.h * 4);
    // 贴图窗口不做透明合成，alpha 一律不透明（否则部分驱动下会显示成黑块）
    {
        BYTE* p = (BYTE*)bits;
        const size_t n = (size_t)img.w * img.h;
        for (size_t i = 0; i < n; ++i)
            p[i * 4 + 3] = 255;
    }

    PinState* st = new (std::nothrow) PinState();
    if (!st)
    {
        DeleteDC(memDC);
        DeleteObject(hbm);
        return false;
    }
    st->memDC  = memDC;
    st->hbm    = hbm;
    st->imgW   = (int)img.w;
    st->imgH   = (int)img.h;
    st->zoomPct = 100;
    st->cascade = (int)g_pins.size();

    // 初始缩放：超过工作区 85% 时等比缩小，保证整张贴图一眼能看全
    RECT work{ 0, 0, 1920, 1080 };
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int workW = work.right - work.left;
    const int workH = work.bottom - work.top;
    int pctW = workW * 85 / 100 * 100 / (st->imgW > 0 ? st->imgW : 1);
    int pctH = workH * 85 / 100 * 100 / (st->imgH > 0 ? st->imgH : 1);
    int pct  = pctW < pctH ? pctW : pctH;
    if (pct > 100) pct = 100;
    if (pct < kMinZoomPct) pct = kMinZoomPct;
    st->zoomPct = pct;

    int ww = 0, wh = 0;
    WindowSizeOf(*st, ww, wh);
    int x = work.left + (workW - ww) / 2 + st->cascade * kCascadeStep;
    int y = work.top + (workH - wh) / 2 + st->cascade * kCascadeStep;
    if (x + ww > work.right) x = work.right - ww;
    if (y + wh > work.bottom) y = work.bottom - wh;
    if (x < work.left) x = work.left;
    if (y < work.top) y = work.top;

    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
                                kPinClass, L"贴图",
                                WS_POPUP, x, y, ww, wh,
                                nullptr, nullptr, hinst, nullptr);
    if (!hwnd)
    {
        delete st;
        DeleteDC(memDC);
        DeleteObject(hbm);
        LOG_ERR(L"贴图: 创建窗口失败");
        return false;
    }

    SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)st);
    // 本窗口不输入文字：解绑 IMM（与框选遮罩/标注窗口同策略，见 AGENTS.md）
    ImmAssociateContext(hwnd, nullptr);

    g_pins.push_back(hwnd);
    // 用 SW_SHOW 而非 SW_SHOWNOACTIVATE：WM_MOUSEWHEEL 只发给「有焦点」的窗口，
    // 不激活的话鼠标滚轮会被别的窗口吃掉，贴图缩放要先把窗口点一下才生效。
    // 此刻本进程刚完成截图、持有前台权限，不会抢走用户正在打字的焦点
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
    UpdateWindow(hwnd);
    LOG_INFO(L"贴图: 已创建 %ux%u, 缩放 %d%%, 共 %d 张", img.w, img.h, st->zoomPct,
             (int)g_pins.size());
    return true;
}

void CloseAllPinWindows()
{
    // DestroyPin 会从 g_pins 里摘除，故从后往前遍历
    while (!g_pins.empty())
    {
        HWND hwnd = g_pins.back();
        if (IsWindow(hwnd))
            DestroyPin(hwnd);
        else
            g_pins.pop_back();
    }
}

int PinWindowCount()
{
    return (int)g_pins.size();
}
