#include "ocr_window.h"
#include "core/log.h"

#include <commctrl.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <cstring>
#include <cwchar>

namespace
{

const wchar_t kOcrWndClass[] = L"CaptureOcrResultClass";
constexpr int kIdEdit      = 1001;
constexpr int kIdToggle    = 1002;   // 翻译模式：查看原文 / 查看译文
constexpr int kIdCopy      = 1003;
constexpr int kIdClose     = 1004;
constexpr UINT_PTR kCopyFeedbackTimer = 1;
constexpr COLORREF kBgColor = RGB(24, 27, 34);

HWND g_ocrWnd   = nullptr;
HWND g_transWnd = nullptr;

struct ResultWin
{
    HWND hwnd = nullptr;
    HWND edit = nullptr;
    HWND btnToggle = nullptr;
    HWND btnCopy = nullptr;
    HWND btnClose = nullptr;
    HFONT font = nullptr;
    HBRUSH bgBrush = nullptr;
    int   dpi = 96;

    bool  isTranslate = false;
    bool  busy = false;
    bool  copyEnabled = false;
    bool  okResult = false;
    bool  showOrig = false;
    bool  copyFeedback = false;   // 「已复制」按钮提示反馈中（防其它重绘提前盖掉）

    std::wstring plainText;       // OCR 模式正文 / 错误提示正文
    std::wstring origText;        // 翻译原文
    std::wstring transText;       // 翻译译文
    std::wstring busyText;        // 进行中阶段提示
};

ResultWin* GetState(HWND hwnd)
{
    return reinterpret_cast<ResultWin*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
}

int ScaleOf(int dpi, int v)
{
    return MulDiv(v, dpi, 96);
}

void Layout(ResultWin* w)
{
    if (!w || !w->edit || !w->btnToggle || !w->btnCopy || !w->btnClose)
        return;

    RECT rc{};
    GetClientRect(w->hwnd, &rc);
    const int W = rc.right - rc.left;
    const int H = rc.bottom - rc.top;

    const int margin = ScaleOf(w->dpi, 14);
    const int gap    = ScaleOf(w->dpi, 10);
    const int btnH   = ScaleOf(w->dpi, 32);
    const int btnW   = ScaleOf(w->dpi, w->isTranslate ? 98 : 104);

    int editH = H - margin * 2 - btnH - gap;
    if (editH < ScaleOf(w->dpi, 60))
        editH = ScaleOf(w->dpi, 60);
    MoveWindow(w->edit, margin, margin, W - margin * 2, editH, TRUE);

    const int by = H - margin - btnH;
    MoveWindow(w->btnClose, W - margin - btnW, by, btnW, btnH, TRUE);
    MoveWindow(w->btnCopy, W - margin - btnW * 2 - gap, by, btnW, btnH, TRUE);
    if (w->isTranslate)
    {
        ShowWindow(w->btnToggle, SW_SHOW);
        MoveWindow(w->btnToggle, W - margin - btnW * 3 - gap * 2, by, btnW, btnH, TRUE);
    }
    else
    {
        ShowWindow(w->btnToggle, SW_HIDE);
    }
}

void ApplyFont(ResultWin* w)
{
    if (!w || !w->font)
        return;
    HWND ctrls[] = { w->edit, w->btnToggle, w->btnCopy, w->btnClose };
    for (HWND h : ctrls)
    {
        if (h)
            SendMessageW(h, WM_SETFONT, (WPARAM)w->font, TRUE);
    }
    if (w->edit)
        SendMessageW(w->edit, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN,
                     MAKELONG(ScaleOf(w->dpi, 8), ScaleOf(w->dpi, 8)));
}

void RebuildFont(ResultWin* w)
{
    HFONT next = CreateFontW(-ScaleOf(w->dpi, 14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                             L"Microsoft YaHei");
    if (!next)
        return;
    HFONT old = w->font;
    w->font = next;
    ApplyFont(w);
    if (old)
        DeleteObject(old);
}

void RefreshLabels(ResultWin* w)
{
    if (!w)
        return;
    if (w->btnToggle)
    {
        SetWindowTextW(w->btnToggle, w->showOrig ? L"查看译文" : L"查看原文");
        EnableWindow(w->btnToggle, !w->busy && w->okResult &&
                     !w->origText.empty() && !w->transText.empty());
    }
    if (w->btnCopy)
    {
        if (!w->copyFeedback)
        {
            const wchar_t* label = L"复制文字";
            if (w->isTranslate)
            {
                if (w->busy)
                    label = L"请稍候";
                else if (w->okResult)
                    label = w->showOrig ? L"复制原文" : L"复制译文";
                else
                    label = L"复制文字";
            }
            else if (w->busy)
            {
                label = L"请稍候";
            }
            SetWindowTextW(w->btnCopy, label);
        }
        EnableWindow(w->btnCopy, !w->busy && w->copyEnabled);
    }
}

void RefreshView(ResultWin* w)
{
    if (!w || !w->edit)
        return;
    std::wstring text;
    if (w->busy)
        text = w->busyText;
    else if (w->isTranslate && w->okResult)
        text = w->showOrig ? w->origText : w->transText;
    else
        text = w->plainText;
    SetWindowTextW(w->edit, text.c_str());
    RefreshLabels(w);
}

void SetOcrContent(ResultWin* w, const std::wstring& text, bool busy, bool copyEnabled)
{
    w->busy = busy;
    w->copyEnabled = copyEnabled && !text.empty();
    w->plainText = text;
    RefreshView(w);
}

bool CopyTextToClipboard(const std::wstring& text, HWND hwnd)
{
    if (text.empty())
        return false;
    if (!OpenClipboard(hwnd))
        return false;

    bool ok = false;
    if (EmptyClipboard())
    {
        const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
        HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (mem)
        {
            void* dst = GlobalLock(mem);
            if (dst)
            {
                memcpy(dst, text.c_str(), bytes);
                GlobalUnlock(mem);
                if (SetClipboardData(CF_UNICODETEXT, mem))
                    ok = true;
                else
                    GlobalFree(mem);
            }
            else
            {
                GlobalFree(mem);
            }
        }
    }
    CloseClipboard();
    return ok;
}

LRESULT CALLBACK EditKeyProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                             UINT_PTR, DWORD_PTR)
{
    // 只读文本框永不输入文字：吞掉 IME 消息
    switch (msg)
    {
    case WM_IME_SETCONTEXT:
    case WM_IME_NOTIFY:
    case WM_IME_STARTCOMPOSITION:
    case WM_IME_COMPOSITION:
    case WM_IME_ENDCOMPOSITION:
        return 0;
    default:
        break;
    }
    if (msg == WM_KEYDOWN && wParam == VK_ESCAPE)
    {
        HWND parent = GetParent(hwnd);
        if (parent)
            PostMessageW(parent, WM_CLOSE, 0, 0);
        return 0;
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK ResultProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    ResultWin* w = GetState(hwnd);
    switch (msg)
    {
    case WM_NCCREATE:
    {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        w = reinterpret_cast<ResultWin*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(w));
        if (w)
            w->hwnd = hwnd;
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    case WM_DPICHANGED:
    {
        if (!w)
            break;
        const UINT dpi = HIWORD(wParam);
        if (dpi >= 96)
            w->dpi = (int)dpi;
        RebuildFont(w);
        const RECT* suggested = reinterpret_cast<const RECT*>(lParam);
        if (suggested)
        {
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                         suggested->right - suggested->left,
                         suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        Layout(w);
        InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
    }

    case WM_SIZE:
        if (w)
            Layout(w);
        return 0;

    case WM_ERASEBKGND:
    {
        RECT rc{};
        GetClientRect(hwnd, &rc);
        FillRect((HDC)wParam, &rc, (w && w->bgBrush) ? w->bgBrush : (HBRUSH)GetStockObject(BLACK_BRUSH));
        return 1;
    }

    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
    {
        HDC dc = (HDC)wParam;
        SetTextColor(dc, RGB(232, 234, 238));
        SetBkColor(dc, kBgColor);
        return (LRESULT)((w && w->bgBrush) ? w->bgBrush : (HBRUSH)GetStockObject(BLACK_BRUSH));
    }

    case WM_COMMAND:
        if (!w)
            break;
        switch (LOWORD(wParam))
        {
        case kIdCopy:
        {
            const int len = GetWindowTextLengthW(w->edit);
            std::wstring text((size_t)len + 1, L'\0');
            GetWindowTextW(w->edit, text.data(), len + 1);
            text.resize((size_t)len);
            if (CopyTextToClipboard(text, hwnd))
            {
                SetWindowTextW(w->btnCopy, L"已复制");
                w->copyFeedback = true;
                SetTimer(hwnd, kCopyFeedbackTimer, 1500, nullptr);
            }
            else
            {
                MessageBoxW(hwnd, L"复制到剪贴板失败", L"Capture", MB_ICONWARNING);
            }
            return 0;
        }
        case kIdToggle:
            if (w->isTranslate && !w->busy && w->okResult)
            {
                w->showOrig = !w->showOrig;
                RefreshView(w);
            }
            return 0;
        case kIdClose:
            DestroyWindow(hwnd);
            return 0;
        default:
            break;
        }
        break;

    case WM_TIMER:
        if (w && wParam == kCopyFeedbackTimer)
        {
            KillTimer(hwnd, kCopyFeedbackTimer);
            w->copyFeedback = false;
            RefreshLabels(w);
            return 0;
        }
        break;

    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (w)
            KillTimer(hwnd, kCopyFeedbackTimer);
        if (w && w->edit)
            RemoveWindowSubclass(w->edit, EditKeyProc, 1);
        if (g_ocrWnd == hwnd)   g_ocrWnd = nullptr;
        if (g_transWnd == hwnd) g_transWnd = nullptr;
        return 0;

    case WM_NCDESTROY:
    {
        // 子控件已全部销毁后再释放字体/画刷，最后释放状态结构体
        ResultWin* self = w;
        if (self)
        {
            if (self->font)     { DeleteObject(self->font);     self->font = nullptr; }
            if (self->bgBrush)  { DeleteObject(self->bgBrush);  self->bgBrush = nullptr; }
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        LRESULT ret = DefWindowProcW(hwnd, msg, wParam, lParam);
        delete self;
        return ret;
    }

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool EnsureClass()
{
    static bool ready = []() {
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc   = ResultProc;
        wc.hInstance     = GetModuleHandleW(nullptr);
        wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kOcrWndClass;
        return RegisterClassExW(&wc) != 0;
    }();
    return ready;
}

HWND CreateResultWnd(bool translate)
{
    if (!EnsureClass())
    {
        LOG_ERR(L"结果窗: 注册窗口类失败(0x%08lX)", GetLastError());
        return nullptr;
    }

    ResultWin* state = new ResultWin();
    state->isTranslate = translate;
    state->bgBrush = CreateSolidBrush(kBgColor);

    HDC ref = GetDC(nullptr);
    state->dpi = GetDeviceCaps(ref, LOGPIXELSY);
    ReleaseDC(nullptr, ref);
    if (state->dpi < 96)
        state->dpi = 96;

    const int scaleBaseW = translate ? 600 : 560;
    const int scaleBaseH = translate ? 460 : 420;
    int winW = ScaleOf(state->dpi, scaleBaseW);
    int winH = ScaleOf(state->dpi, scaleBaseH);

    POINT cur{};
    GetCursorPos(&cur);
    HMONITOR mon = MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    if (!GetMonitorInfoW(mon, &mi))
        mi.rcWork = RECT{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };

    int x = mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - winW) / 2;
    int y = mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top - winH) / 2;

    // 如果另一种结果窗已打开，稍微错开一点避免完全盖住
    HWND other = translate ? g_ocrWnd : g_transWnd;
    if (other && IsWindowVisible(other))
    {
        x += ScaleOf(state->dpi, 28);
        y += ScaleOf(state->dpi, 28);
        if (x + winW > mi.rcWork.right - ScaleOf(state->dpi, 8))
            x = mi.rcWork.right - winW - ScaleOf(state->dpi, 8);
        if (y + winH > mi.rcWork.bottom - ScaleOf(state->dpi, 8))
            y = mi.rcWork.bottom - winH - ScaleOf(state->dpi, 8);
        if (x < mi.rcWork.left) x = mi.rcWork.left;
        if (y < mi.rcWork.top)  y = mi.rcWork.top;
    }

    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kOcrWndClass,
                                translate ? L"截图翻译" : L"文字识别",
                                WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_SIZEBOX,
                                x, y, winW, winH, nullptr, nullptr,
                                GetModuleHandleW(nullptr), state);
    if (!hwnd)
    {
        LOG_ERR(L"结果窗: 创建窗口失败(0x%08lX)", GetLastError());
        delete state;
        return nullptr;
    }

    const UINT actualDpi = GetDpiForWindow(hwnd);
    if (actualDpi >= 96 && (int)actualDpi != state->dpi)
    {
        state->dpi = (int)actualDpi;
        winW = ScaleOf(state->dpi, scaleBaseW);
        winH = ScaleOf(state->dpi, scaleBaseH);
        x = mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - winW) / 2;
        y = mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top - winH) / 2;
        SetWindowPos(hwnd, nullptr, x, y, winW, winH, SWP_NOZORDER | SWP_NOACTIVATE);
    }

    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));

    HINSTANCE hinst = GetModuleHandleW(nullptr);
    state->edit = CreateWindowExW(0, L"EDIT", L"",
                                  WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE |
                                  ES_READONLY | ES_AUTOVSCROLL | ES_LEFT,
                                  0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)kIdEdit, hinst, nullptr);
    state->btnToggle = CreateWindowExW(0, L"BUTTON", L"查看原文",
                                       WS_CHILD | BS_PUSHBUTTON,
                                       0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)kIdToggle, hinst, nullptr);
    state->btnCopy = CreateWindowExW(0, L"BUTTON", translate ? L"复制译文" : L"复制文字",
                                     WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                     0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)kIdCopy, hinst, nullptr);
    state->btnClose = CreateWindowExW(0, L"BUTTON", L"关闭",
                                      WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                      0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)kIdClose, hinst, nullptr);

    RebuildFont(state);
    SetWindowSubclass(state->edit, EditKeyProc, 1, 0);
    ImmAssociateContext(hwnd, nullptr);
    if (state->edit)
        ImmAssociateContext(state->edit, nullptr);

    Layout(state);
    return hwnd;
}

}   // namespace

// ---------------------------------------------------------------------------
// 文字识别结果窗（原有接口语义保持不变）
// ---------------------------------------------------------------------------
void SetOcrResultWindowText(const std::wstring& text, bool busy, bool copyEnabled)
{
    if (!IsWindow(g_ocrWnd))
        return;
    ResultWin* w = GetState(g_ocrWnd);
    if (!w)
        return;
    SetOcrContent(w, text, busy, copyEnabled);
}

void ShowOcrResultWindow(HWND owner, const std::wstring& text, bool busy, bool copyEnabled)
{
    (void)owner;
    if (IsWindow(g_ocrWnd))
    {
        SetOcrResultWindowText(text, busy, copyEnabled);
        ShowWindow(g_ocrWnd, SW_SHOW);
        SetForegroundWindow(g_ocrWnd);
        return;
    }
    g_ocrWnd = CreateResultWnd(false);
    if (!g_ocrWnd)
        return;
    SetOcrResultWindowText(text, busy, copyEnabled);
    ShowWindow(g_ocrWnd, SW_SHOW);
    SetForegroundWindow(g_ocrWnd);
    LOG_INFO(L"文字识别: 结果窗已显示");
}

bool OcrResultWindowVisible()
{
    return IsWindow(g_ocrWnd) && IsWindowVisible(g_ocrWnd);
}

void CloseOcrResultWindow()
{
    if (IsWindow(g_ocrWnd))
        DestroyWindow(g_ocrWnd);
    g_ocrWnd = nullptr;
}

// ---------------------------------------------------------------------------
// 截图翻译结果窗
// ---------------------------------------------------------------------------
void ShowTranslateResultWindow(HWND owner, const std::wstring& busyText)
{
    (void)owner;
    if (!IsWindow(g_transWnd))
        g_transWnd = CreateResultWnd(true);
    if (!IsWindow(g_transWnd))
        return;
    ResultWin* w = GetState(g_transWnd);
    if (w)
    {
        w->busy = true;
        w->busyText = busyText.empty() ? L"正在处理…" : busyText;
        w->okResult = false;
        w->showOrig = false;
        w->copyFeedback = false;
        RefreshView(w);
    }
    ShowWindow(g_transWnd, SW_SHOW);
    SetForegroundWindow(g_transWnd);
}

void SetTranslateResultStage(const std::wstring& busyText)
{
    if (!IsWindow(g_transWnd))
        return;
    ResultWin* w = GetState(g_transWnd);
    if (!w || !w->busy)
        return;
    if (w->busyText != busyText)
    {
        w->busyText = busyText;
        RefreshView(w);
    }
}

void SetTranslateResultOutcome(bool ok, const std::wstring& orig, const std::wstring& bodyOrErr)
{
    if (!IsWindow(g_transWnd))
        return;
    ResultWin* w = GetState(g_transWnd);
    if (!w)
        return;
    w->busy = false;
    w->okResult = ok;
    w->showOrig = false;
    w->copyFeedback = false;
    w->origText = orig;
    if (ok)
    {
        w->transText = bodyOrErr;
        w->copyEnabled = !bodyOrErr.empty();
        w->plainText.clear();
    }
    else
    {
        w->plainText = bodyOrErr;
        w->transText.clear();
        w->origText.clear();
        w->copyEnabled = false;   // 错误说明不鼓励一键复制，避免用户误当译文粘贴
    }
    RefreshView(w);
}

void ShowTranslateResultError(HWND owner, const std::wstring& errText)
{
    (void)owner;
    ShowTranslateResultWindow(owner, L"处理中…");
    SetTranslateResultOutcome(false, L"", errText);
}

bool TranslateResultWindowVisible()
{
    return IsWindow(g_transWnd) && IsWindowVisible(g_transWnd);
}

void CloseTranslateResultWindow()
{
    if (IsWindow(g_transWnd))
        DestroyWindow(g_transWnd);
    g_transWnd = nullptr;
}
