#include "ui_app.h"
#include "page_capture.h"
#include "page_record.h"
#include "ui_widgets.h"
#include "app_state.h"
#include "settings/settings.h"
#include "core/util.h"
#include "core/log.h"
#include "core/hotkey.h"
#include "core/autostart.h"
#include "core/update.h"
#include "translate/translate.h"
#include "ocr/ocr.h"
#include <windows.h>
#include <shellapi.h>
#include <vector>
#include <string>
#include <cstdlib>
#include <mfapi.h>
#include <shlobj_core.h>
#include <shobjidl_core.h>

#include <cstdio>

namespace {

constexpr float kNavWidth  = Control::NavWidth;
constexpr float kStatusH   = Control::StatusBar;
constexpr int   kPageCount = 3;
const char* const kPageNames[kPageCount] = { "截屏", "录屏", "设置" };

// 热键编辑缓冲（与设置页共用，SetHotkeyText 会同步实际生效值）
constexpr int kHotkeyCount = 7;   // 截图 / 录制 / 显示 / 暂停 / 实时标注 / 长截屏 / 截图翻译
char g_hkEdit[kHotkeyCount][64] = {};
// 正在捕获按键的热键行（-1 = 无）。点「更改」后进入，捕获成功自动应用，
// Esc/切页/再点取消。主循环据此吞掉 WM_HOTKEY，避免按到旧组合误触
int g_hkCapturing = -1;

void CopyToBuf(char* dst, size_t cap, const std::wstring& s)
{
    std::string utf8 = WideToUtf8Str(s);
    strncpy_s(dst, cap, utf8.c_str(), _TRUNCATE);
}

// ---- 截图翻译设置卡的输入缓冲（明文只在内存缓冲，落盘由 SyncTransBuffers 走 DPAPI）----
constexpr size_t kKeyBufCap   = 512;
constexpr size_t kSmallBufCap = 192;
constexpr size_t kUrlBufCap   = 512;
char g_zhipuKeyBuf[kKeyBufCap]     = {};
char g_zhipuModelBuf[kSmallBufCap] = {};
char g_baiduAppIdBuf[kSmallBufCap] = {};
char g_baiduKeyBuf[kKeyBufCap]     = {};
char g_niuAppIdBuf[kSmallBufCap]   = {};
char g_niuKeyBuf[kKeyBufCap]       = {};
char g_customUrlBuf[kUrlBufCap]    = {};
char g_customKeyBuf[kKeyBufCap]    = {};
char g_customModelBuf[kSmallBufCap] = {};
char g_transLimitBuf[32]           = {};
bool g_transBufInit = false;
bool g_showSecret[4] = {};
int  g_guideProvider = 0;
bool g_openTransGuide = false;

void LoadTransBuffers(const Settings& cfg);
void SyncTransBuffers(Settings& cfg, bool save);
void DrawTranslateCard(AppState& st, Settings& cfg);
void DrawTranslateGuideModal(Settings& cfg);

}   // namespace

// ---------------------------------------------------------------------------
// 目录选择对话框
// ---------------------------------------------------------------------------
// SHBrowseForFolder 的"初始目录"只能经回调设置：BROWSEINFOW::lParam 只透传给
// lpfn，没有回调时它会被忽略（此前初始目录从未生效，每次都是桌面）
static int CALLBACK BrowseDirCallback(HWND hwnd, UINT uMsg, LPARAM, LPARAM lpData)
{
    if (uMsg == BFFM_INITIALIZED && lpData)
        SendMessageW(hwnd, BFFM_SETSELECTIONW, TRUE, lpData);
    return 0;
}

bool PickFolderDialog(HWND owner, std::wstring& dir)
{
    std::wstring init = dir.empty() ? DesktopDir() : dir;

    BROWSEINFOW bi = {};
    bi.hwndOwner = owner;
    bi.lpszTitle = L"选择输出目录";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_EDITBOX;
    bi.lpfn = BrowseDirCallback;
    bi.lParam = (LPARAM)init.c_str();

    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl)
        return false;
    wchar_t chosen[MAX_PATH] = {};
    bool ok = SUCCEEDED(SHGetPathFromIDListW(pidl, chosen));
    CoTaskMemFree(pidl);
    if (ok)
        dir = chosen;
    return ok;
}

// ---------------------------------------------------------------------------
// 生命周期
// ---------------------------------------------------------------------------
void UiApp::Init(AppState* st, Settings* cfg, HWND ownerHwnd)
{
    st_ = st;
    cfg_ = cfg;
    page_ = cfg ? cfg->lastPage : 0;
    if (page_ < 0 || page_ >= kPageCount)
        page_ = 0;

    ctx_.st = st;
    ctx_.cfg = cfg;
    ctx_.ownerHwnd = ownerHwnd;
    ctx_.hotkeyDirty = &hotkeyDirty_;

    for (int i = 0; i < kHotkeyCount; ++i)
        g_hkEdit[i][0] = '\0';
    g_transBufInit = false;   // 首次进入设置页时再从配置填充
}

void UiApp::Shutdown()
{
    if (cfg_ && g_transBufInit)
        SyncTransBuffers(*cfg_, true);
    st_ = nullptr;
    cfg_ = nullptr;
    ctx_ = UiContext();
}

void UiApp::SetHotkeyText(const std::wstring& capture, const std::wstring& record,
                          const std::wstring& show, const std::wstring& pause,
                          const std::wstring& annot, const std::wstring& longShot,
                          const std::wstring& translate)
{
    ctx_.hotkeyCapture = capture;
    ctx_.hotkeyRecord = record;
    ctx_.hotkeyShow = show;
    ctx_.hotkeyPause = pause;
    ctx_.hotkeyAnnot = annot;
    ctx_.hotkeyLongShot = longShot;
    ctx_.hotkeyTranslate = translate;
    CopyToBuf(g_hkEdit[0], sizeof(g_hkEdit[0]), capture);
    CopyToBuf(g_hkEdit[1], sizeof(g_hkEdit[1]), record);
    CopyToBuf(g_hkEdit[2], sizeof(g_hkEdit[2]), show);
    CopyToBuf(g_hkEdit[3], sizeof(g_hkEdit[3]), pause);
    CopyToBuf(g_hkEdit[4], sizeof(g_hkEdit[4]), annot);
    CopyToBuf(g_hkEdit[5], sizeof(g_hkEdit[5]), longShot);
    CopyToBuf(g_hkEdit[6], sizeof(g_hkEdit[6]), translate);
}

bool UiApp::ConsumeHotkeyDirty()
{
    bool v = hotkeyDirty_;
    hotkeyDirty_ = false;
    return v;
}

void UiApp::SetPage(int page)
{
    if (page < 0 || page >= kPageCount)
        return;
    if (page != page_)
    {
        g_hkCapturing = -1;   // 切页作废未完成的按键捕获（否则热键被一直吞掉）
        if (page_ == 2 && cfg_ && g_transBufInit)
            SyncTransBuffers(*cfg_, true);
    }
    page_ = page;
    if (cfg_)
        cfg_->lastPage = page;
}

bool UiApp::IsCapturingHotkey() const
{
    return g_hkCapturing != -1;
}

// ---------------------------------------------------------------------------
// 设置页：版本与更新
// ---------------------------------------------------------------------------
// 用户主动点过检查/下载/重试/安装后才允许失败弹模态框：
// 开机自动检查在无网络时失败是常态，那种只能写状态行，否则每次启动都弹框.
// 注意 armed 是进程内一次性的武装：成功落地（UpToDate）或用户明确放弃
// （忽略版本/稍后）时必须解除，否则手动成功一次就会让之后某次自动失败误弹。
// Available/Ready 成功态不自动解除——下载/安装的武装靠下一步用户动作重新置位，
// 若在此清零，StartDownload 工作线程尚未把状态切到 Downloading 的窗口期内
// 武装会被误清（仍停在 Available 的 1~3 帧），下载失败就弹不出来了。
// 文件作用域 static：匿名命名空间内的卡片/弹窗与对外的 ArmUpdateFailurePopup
// （托盘手动入口用）共用同一份，避免内外两份标记漂移。
static bool g_updateFailedArmed = false;

// 对外：托盘等 UI 之外的手动入口先武装再 CheckNow（见 ui_app.h 注释）
void ArmUpdateFailurePopup()
{
    g_updateFailedArmed = true;
}

namespace {

// Release 正文是 Markdown 原文，直接塞进弹窗会很长；这里截断到 kNotesMaxChars
constexpr size_t kNotesMaxChars = 700;

// 去掉 CR，并截断超长正文（弹窗高度不可控，正文必须自己收口）
std::string ClipNotes(const std::string& notes)
{
    std::string s;
    s.reserve(notes.size());
    for (char c : notes)
        if (c != '\r')
            s += c;
    // 去掉首尾空行
    size_t b = s.find_first_not_of(" \n");
    if (b == std::string::npos)
        return std::string();
    size_t e = s.find_last_not_of(" \n");
    s = s.substr(b, e - b + 1);
    if (s.size() > kNotesMaxChars)
    {
        // 截到 UTF-8 字符边界再截断：直接 resize 会拦腰砍断多字节序列，
        // 留下的半个汉字会被 ImGui 渲染成乱码方块
        size_t cut = kNotesMaxChars;
        while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80)
            --cut;   // 落在续字节上：回退到该字符的首字节
        s.resize(cut);
        s += "…";
    }
    return s;
}

// 「版本与更新」卡片。高度按内容实际结束位置反算（与上方热键卡片同一手法），
// 不写死数值：状态行在「检查中 / 有新版本 / 下载进度 / 已就绪」之间切换，
// 行数会变，写死必然溢出（武装标记见文件作用域 g_updateFailedArmed）

// 确认替换：先武装（Apply 的三条 SetError 失败都会进 Failed 弹窗），再拉起助手。
// Apply 失败已由 Update 置 Failed 并写 ErrorText，失败弹窗会展示，不再叠 errPopup
// （两个模态框会叠在一起）；仅当状态未进 Failed（Apply 前置拒绝且未写错误，
// 理论上 UI 已按 Ready 设防、走不到）才 fallback 到 errPopup，避免静默无反应。
bool TryApplyUpdate(AppState& st)
{
    g_updateFailedArmed = true;
    if (Update::Apply())
    {
        st.wantApplyUpdate = true;
        return true;
    }
    if (Update::CurrentState() != Update::State::Failed)
    {
        const std::string e = Update::ErrorText();
        st.errPopup = e.empty() ? "无法启动更新助手" : e;
    }
    return false;
}

void DrawUpdateCard(const UiContext& ctx, float cardW)
{
    Settings& cfg = *ctx.cfg;
    AppState& st = *ctx.st;
    const Update::State us = Update::CurrentState();
    const Update::Info info = Update::LatestInfo();
    const bool busy = st.IsBusy();   // 录制/保存中不允许换文件

    const float pad = Control::CardPad;
    ImVec2 cardMin = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    dl->ChannelsSplit(2);
    dl->ChannelsSetCurrent(1);
    ImGui::SetCursorScreenPos(ImVec2(cardMin.x + pad, cardMin.y + pad));
    ImGui::Indent(pad);
    SectionTitle("版本与更新");

    // ---- 当前版本 ----
    ImGui::TextUnformatted("当前版本");
    ImGui::SameLine(120.0f);
    ImGui::TextColored(Pal::Text(), "%s（%s）", Update::VersionDisplay(), Update::ArchName());

    // ---- 状态行 ----
    const std::string status = Update::StatusText();
    if (us == Update::State::Failed)
        HintTextColored(status.c_str(), Pal::Danger());
    else if (us == Update::State::Available || us == Update::State::Ready)
        HintTextColored(status.c_str(), Pal::Accent());
    else
        HintText(status.c_str());

    // ---- 下载进度 ----
    if (us == Update::State::Downloading)
    {
        // 内缩必须写进 size_arg，不能用 SetNextItemWidth：
        // ProgressBar 走 CalcItemSize(size_arg, CalcItemWidth(), ...)，
        // 而 CalcItemSize 只在 size.x == 0 时才取 CalcItemWidth 的值；
        // 传 -1 之类的负值是「相对内容区宽度」语义，SetNextItemWidth 完全不起作用
        // （表现为右缘仍压在卡片描边上，少扣了 CardPad）
        // 本卡片内容区右缘即卡片描边，扣 CardPad 留白、再扣 EdgeInset 防裁剪线削掉半像素
        ImGui::ProgressBar((float)Update::Progress(),
                           ImVec2(-(pad + Control::EdgeInset), 0.0f));
    }

    // ---- 操作按钮 ----
    // 录制/保存期间一律禁用：换文件必须等程序完全空闲，否则助手要等主进程退出，
    // 而主进程此时还在等 Finalize，用户看到的是「点了没反应」
    ImGui::BeginDisabled(busy || Update::Busy());
    if (us == Update::State::Available)
    {
        if (SecondaryButton("up_dl", "下载更新", ImVec2(110.0f, Control::Button)))
        {
            g_updateFailedArmed = true;
            // StartDownload 起线程失败时保持 Available（调用方据返回值决定提示），
            // 不关任何东西、不误报“已开始”，用户可直接再点一次
            if (Update::StartDownload())
                st.SetToast(L"开始下载新版本，下载完成后请点击「重启安装」");
            else
                st.SetToast(L"下载任务启动失败，请重试");
        }
        ImGui::SameLine();
        if (SecondaryButton("up_ignore", "忽略此版本", ImVec2(120.0f, Control::Button)))
        {
            Update::SkipVersion();
            // 立刻落盘：忽略状态只存 settings.json，而主入口只在正常退出时回写，
            // 进程被强杀/崩溃就把这次忽略丢了（同一卡片里的自动检查开关是立即保存的，
            // 两处行为不一致会让用户觉得「忽略」不生效）
            cfg.updateSkipTag = Update::SkipTag();
            SaveSettings(cfg);
            // 用户明确放弃本轮更新：解除武装，避免之后某次自动失败误弹
            g_updateFailedArmed = false;
            st.SetToast(L"已忽略该版本，可在 24 小时后或手动再次检查");
        }
    }
    else if (us == Update::State::Ready)
    {
        if (PrimaryButton("up_install", "重启安装", ImVec2(130.0f, Control::Button),
                          Pal::Accent()))
        {
            // Apply() 只是拉起替换助手并返回 true，真正的换文件与重启由助手完成，
            // 故此处必须让主循环退出（wantApplyUpdate）；失败进 Failed 弹窗，
            // 不再叠 errPopup（见 TryApplyUpdate）
            TryApplyUpdate(st);
        }
        ImGui::SameLine();
        if (SecondaryButton("up_later", "稍后", ImVec2(90.0f, Control::Button)))
        {
            // 暂不安装：解除武装（安装按钮会重新武装），之后自动失败不打扰
            g_updateFailedArmed = false;
            st.SetToast(L"已下载，可在设置页随时点击「重启安装」");
        }
    }
    else
    {
        // 检查中时 Update::Busy() 为真，上面那个 BeginDisabled 已经把按钮禁掉了，
        // 文案同步改成「检查中…」让禁用原因可见
        const bool checking = (us == Update::State::Checking);
        if (SecondaryButton("up_check", checking ? "检查中…" : "检查更新",
                            ImVec2(120.0f, Control::Button)))
        {
            g_updateFailedArmed = true;
            // 起线程失败（上一轮线程未回收）时保持原状态并提示，不静默吞掉点击
            if (!Update::CheckNow())
                st.SetToast(L"已有更新任务在进行中，请稍后再试");
        }
        ImGui::SameLine();
        if (SecondaryButton("up_web", "打开发布页", ImVec2(120.0f, Control::Button)))
            Update::OpenReleasePage();
    }
    ImGui::EndDisabled();

    // ---- 自动检查开关 ----
    // 必须显式传 rightInset：本卡片是手动布局（背景走通道 0，内容画在页面 child 里），
    // 自身没有 WindowPadding，内容区右缘即卡片描边；不内缩开关会紧贴卡片右缘，
    // 与上方 BeginChild 卡片里的开关对不齐
    bool autoChk = cfg.updateAutoCheck;
    if (ToggleRow("up_auto", "启动时自动检查更新", &autoChk, pad))
    {
        cfg.updateAutoCheck = autoChk;
        Update::SetAutoCheck(autoChk);
        SaveSettings(cfg);
        st.SetToast(autoChk ? L"已开启启动自动检查（最短间隔 24 小时）"
                            : L"已关闭启动自动检查");
    }
    HintText("更新包来自本项目的 GitHub Releases（HTTPS 下载）；"
             "程序未做代码签名，请只从官方 Release 获取");

    ImGui::Unindent(pad);   // 与开头 Indent 配对

    ImVec2 cardMax(cardMin.x + cardW,
                   ImGui::GetCursorScreenPos().y - ImGui::GetStyle().ItemSpacing.y + pad);
    dl->ChannelsSetCurrent(0);
    DrawCard(cardMin, cardMax, Radius::Card, Pal::CardBg(), pad);
    dl->ChannelsMerge();
}

// 发现新版本的模态弹窗。latch 保证同一次发现只弹一次，
// 「稍后」关闭后要等状态离开 Available（下载/忽略/重新检查）才允许再弹
bool g_updatePopupLatch = false;
// 「已就绪」保证同一结果只提示一次，离开 Ready 即复位；
// 「失败」按错误文本去重（新的失败原因才再弹），离开 Failed 即清空——
// 否则重试后报同样的错弹不出来
bool g_updateReadyLatch = false;
std::string g_updateFailedSeen;

// 下载中的全页面浮层进度。设置页卡片里也有进度条，但用户若停在其他页
// （尤其是从发现弹窗一点就关的路径），没有任何可见反馈，会以为“点了没反应”
// 标题全阶段统一为一个；NoFocusOnAppearing 避免录制中突然抢走录制按钮的焦点；
// NoFocusOnAppearing 避免录制中突然抢走录制按钮的焦点；位置用 Appearing 而非
// FirstUseEver——主窗口移动/缩放后下一次下载能重新居中，而不是沿用首次的老坐标
void DrawUpdateProgressOverlay()
{
    const Update::State us = Update::CurrentState();
    if (us != Update::State::Downloading)
        return;
    const ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    // 宽度固定 380、高度（0 值轴）自动适配内容。不要开 AlwaysAutoResize：
    // 那会把宽度也交给内容决定，而 ProgressBar(-1) 又要"填满窗口宽"，
    // 两者互相依赖，宽度会逐帧抖动
    ImGui::SetNextWindowSize(ImVec2(380.0f, 0.0f), ImGuiCond_Appearing);
    if (!ImGui::Begin("正在更新", nullptr,
                      ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
                      ImGuiWindowFlags_NoSavedSettings |
                      ImGuiWindowFlags_NoFocusOnAppearing))
    {
        ImGui::End();
        return;
    }
    ImGui::TextWrapped("%s", Update::StatusText().c_str());
    if (us == Update::State::Downloading)
        ImGui::ProgressBar((float)Update::Progress(), ImVec2(-1.0f, 0.0f));
    HintText("下载在后台进行，完成后会提示安装（窗口可拖开，不影响录制按钮）");
    ImGui::End();
}

void DrawUpdatePopup(const UiContext& ctx)
{
    AppState& st = *ctx.st;

    DrawUpdateProgressOverlay();

    const Update::State us = Update::CurrentState();

    // 成功落地即解除武装：本轮手动操作已有结果，之后若出现自动失败不应误弹。
    // 只清 UpToDate——Available/Ready 不清：下载/安装的武装靠下一步用户动作重建，
    // 若在此清零，StartDownload 工作线程尚未切到 Downloading 的窗口期内武装会被误清。
    if (us == Update::State::UpToDate)
        g_updateFailedArmed = false;

    // ---- 已就绪：之前只在设置页出现按钮，不切过去就永远不知道下完了 ----
    // 注意该弹窗是一次性的（latch）：点「稍后」关闭后不再自动重开，
    // 用户可到设置页随时「重启安装」——避免每帧重开骚扰用户
    if (us == Update::State::Ready)
    {
        if (!g_updateReadyLatch)
        {
            g_updateReadyLatch = true;
            ImGui::OpenPopup("更新已就绪");
            st.SetToast(L"新版本已下载完成，可随时重启安装");
        }
        if (!ImGui::BeginPopupModal("更新已就绪", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
            return;
        const Update::Info info = Update::LatestInfo();
        ImGui::TextColored(Pal::Accent(), "%s", info.tag.c_str());
        ImGui::SameLine();
        ImGui::TextDisabled("当前 %s", Update::VersionDisplay());
        ImGui::Dummy(ImVec2(0.0f, Space::Sm));
        ImGui::TextWrapped("%s 已下载完成，重启后生效", info.tag.c_str());
        ImGui::Dummy(ImVec2(0.0f, Space::Md));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0.0f, Space::Sm));
        // 录制/保存中不允许换文件：与设置页卡片一致，主循环里 wantApplyUpdate 也有兜底
        constexpr float kBW = 118.0f, kBH = Control::Button;
        ImGui::BeginDisabled(st.IsBusy());
        if (PrimaryButton("upr_install", "重启安装", ImVec2(kBW, kBH), Pal::Accent()))
        {
            // 失败进 Failed 弹窗，不叠 errPopup（见 TryApplyUpdate）；成功才关本弹窗
            if (TryApplyUpdate(st))
                ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (SecondaryButton("upr_later", "稍后", ImVec2(70.0f, kBH)))
        {
            g_updateFailedArmed = false;
            ImGui::CloseCurrentPopup();
        }
        if (st.IsBusy())
            HintText("录制/保存期间暂不能替换，可稍后再来安装");
        ImGui::EndPopup();
        return;
    }
    g_updateReadyLatch = false;

    // ---- 失败：之前只写设置页状态行，不在设置页就完全看不到 ----
    if (us == Update::State::Failed)
    {
        // ErrorText 理论上非空（所有 SetError 都带文案），但防御性给 fallback：
        // 空串会与 g_updateFailedSeen 初始值撞车导致永不弹框，且弹窗正文不能空
        const std::string rawErr = Update::ErrorText();
        const std::string err = rawErr.empty() ? "更新失败（未知错误）" : rawErr;
        if (g_updateFailedSeen != err)
        {
            g_updateFailedSeen = err;
            // 开机自动检查的失败不打扰：无网络时每次启动都弹框比不弹更糟
            if (g_updateFailedArmed)
            {
                g_updateFailedArmed = false;
                ImGui::OpenPopup("更新失败");
            }
        }
        if (!ImGui::BeginPopupModal("更新失败", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
            return;
        ImGui::PushStyleColor(ImGuiCol_Text, Pal::Danger());
        ImGui::TextWrapped("%s", err.c_str());
        ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(0.0f, Space::Md));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0.0f, Space::Sm));
        constexpr float kBW = 118.0f, kBH = Control::Button;
        // 下载阶段的失败可按原发布信息直接重下（省一次检查往返）；
        // 检查阶段的失败只能重新检查（旧信息不可信）。按钮文案据此区分
        const bool canDl = Update::CanRetryDownload();
        if (SecondaryButton("upf_retry", canDl ? "重试下载" : "重试", ImVec2(kBW, kBH)))
        {
            g_updateFailedArmed = true;
            // 返回值决定关不关弹窗：起线程失败（上一轮线程未回收）时保持 Failed，
            // 此时关了弹窗就再也弹不回来了，必须留着让用户再点一次
            const bool started = canDl ? Update::RetryDownload() : Update::CheckNow();
            if (started)
                ImGui::CloseCurrentPopup();
            else
                st.SetToast(L"已有更新任务在进行中，请稍后再试");
        }
        ImGui::SameLine();
        if (SecondaryButton("upf_web", "打开发布页", ImVec2(kBW, kBH)))
        {
            Update::OpenReleasePage();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (SecondaryButton("upf_close", "关闭", ImVec2(70.0f, kBH)))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    g_updateFailedSeen.clear();

    if (us != Update::State::Available)
    {
        g_updatePopupLatch = false;
        return;
    }
    if (!g_updatePopupLatch)
    {
        ImGui::OpenPopup("发现新版本");
        g_updatePopupLatch = true;
    }
    if (!ImGui::BeginPopupModal("发现新版本", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        return;

    const Update::Info info = Update::LatestInfo();
    ImGui::TextColored(Pal::Accent(), "%s", info.tag.c_str());
    ImGui::SameLine();
    ImGui::TextDisabled("当前 %s", Update::VersionDisplay());
    ImGui::Dummy(ImVec2(0.0f, Space::Sm));

    // 发布说明：可能为空（没写 Release 正文），此时不占位
    const std::string notes = ClipNotes(info.notes);
    if (!notes.empty())
        ImGui::TextWrapped("%s", notes.c_str());
    if (!info.assetName.empty())
    {
        ImGui::Dummy(ImVec2(0.0f, Space::Xs));
        ImGui::TextDisabled("安装包：%s", info.assetName.c_str());
    }

    ImGui::Dummy(ImVec2(0.0f, Space::Md));
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0.0f, Space::Sm));

    constexpr float kBW = 118.0f, kBH = Control::Button;
    if (SecondaryButton("upd_dl", "下载更新", ImVec2(kBW, kBH)))
    {
        // 之前这里点了就关弹窗且无任何提示，下载进度又只在设置页看得见——
        // “点了没反应”的观感就从这来的
        g_updateFailedArmed = true;
        // 起线程失败时不关弹窗不报开始，用户可直接再点（见卡片同名按钮注释）
        if (Update::StartDownload())
        {
            st.SetToast(L"开始下载新版本，完成后会提示安装");
            ImGui::CloseCurrentPopup();
        }
        else
            st.SetToast(L"下载任务启动失败，请重试");
    }
    ImGui::SameLine();
    if (SecondaryButton("upd_web", "打开发布页", ImVec2(kBW, kBH)))
    {
        Update::OpenReleasePage();
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (SecondaryButton("upd_ignore", "忽略此版本", ImVec2(kBW, kBH)))
    {
        Update::SkipVersion();
        // 立即落盘，与设置页「忽略此版本」保持一致（详解见该处注释）
        ctx.cfg->updateSkipTag = Update::SkipTag();
        SaveSettings(*ctx.cfg);
        g_updateFailedArmed = false;
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (SecondaryButton("upd_later", "稍后", ImVec2(70.0f, kBH)))
    {
        g_updateFailedArmed = false;
        ImGui::CloseCurrentPopup();
    }

    ImGui::EndPopup();
}

}   // namespace

// ---------------------------------------------------------------------------
// 设置页（热键）
// ---------------------------------------------------------------------------
namespace {

// 全部热键统一应用：校验 -> 写配置 -> 通知主循环重注册 -> 落盘。
// 手动输入的「应用并保存」与按键捕获的自动应用走同一入口
bool ApplyAllHotkeys(const UiContext& ctx)
{
    Settings& cfg = *ctx.cfg;
    AppState& st = *ctx.st;
    // 目标字段与 g_hkEdit 必须逐项对齐；按 kHotkeyCount 循环而不是手写初始化列表，
    // 否则新增一项热键时漏写一个元素，空串会在这里校验失败、整页热键都保存不了
    std::wstring* dst[kHotkeyCount] = {
        &cfg.hotkeyCapture, &cfg.hotkeyRecord, &cfg.hotkeyShow,
        &cfg.hotkeyPause,   &cfg.hotkeyAnnot,  &cfg.hotkeyLongShot,
        &cfg.hotkeyTranslate,
    };
    std::wstring texts[kHotkeyCount];
    for (int i = 0; i < kHotkeyCount; ++i)
    {
        texts[i] = Utf8ToWide(g_hkEdit[i]);
        if (!HotkeyManager::IsValidText(texts[i]))
        {
            st.errPopup = "热键格式无法识别，请参照下方说明";
            return false;
        }
    }
    for (int i = 0; i < kHotkeyCount; ++i)
        *dst[i] = texts[i];
    *ctx.hotkeyDirty = true;
    SaveSettings(cfg);
    st.SetToast(L"热键设置已保存，正在重新注册…");
    return true;
}

// 捕获行每帧轮询：Esc 取消；主键按下 + 修饰键 -> 组装 -> 填入 -> 自动应用。
// 注意先按住修饰键再按主键：主键先落下那一刻修饰键还没就位，会提示重按一次
void PollHotkeyCapture(const UiContext& ctx, int row)
{
    AppState& st = *ctx.st;

    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false))
    {
        g_hkCapturing = -1;
        st.SetToast(L"已取消更改热键");
        return;
    }

    UINT hitVk = 0;
    for (int c = 0; c < 26 && !hitVk; ++c)   // A-Z（枚举连续，见 imgui.h）
        if (ImGui::IsKeyPressed((ImGuiKey)(ImGuiKey_A + c), false))
            hitVk = (UINT)('A' + c);
    for (int c = 0; c < 10 && !hitVk; ++c)   // 0-9
        if (ImGui::IsKeyPressed((ImGuiKey)(ImGuiKey_0 + c), false))
            hitVk = (UINT)('0' + c);
    for (int c = 0; c < 24 && !hitVk; ++c)   // F1-F24
        if (ImGui::IsKeyPressed((ImGuiKey)(ImGuiKey_F1 + c), false))
            hitVk = (UINT)(VK_F1 + c);
    if (!hitVk)
    {
        // 其余主键只收 Parse 支持集内的（与 KeyFromName 同源），无关按键直接忽略
        static const struct { ImGuiKey key; UINT vk; } kSpecial[] = {
            { ImGuiKey_Space,       VK_SPACE    },
            { ImGuiKey_Insert,      VK_INSERT   },
            { ImGuiKey_Delete,      VK_DELETE   },
            { ImGuiKey_Pause,       VK_PAUSE    },
            { ImGuiKey_Tab,         VK_TAB      },
            { ImGuiKey_Home,        VK_HOME     },
            { ImGuiKey_End,         VK_END       },
            { ImGuiKey_PrintScreen, VK_SNAPSHOT },
        };
        for (const auto& s : kSpecial)
        {
            if (ImGui::IsKeyPressed(s.key, false))
            {
                hitVk = s.vk;
                break;
            }
        }
    }
    if (!hitVk)
        return;   // 纯修饰键或无关按键：继续等

    const ImGuiIO& io = ImGui::GetIO();
    std::wstring composed;
    if (!HotkeyManager::Compose(io.KeyCtrl, io.KeyAlt, io.KeyShift, io.KeySuper,
                                hitVk, composed))
    {
        st.SetToast(L"组合键至少需要一个修饰键（Ctrl/Alt/Shift/Win），请重新按键");
        return;
    }
    CopyToBuf(g_hkEdit[row], sizeof(g_hkEdit[row]), composed);
    g_hkCapturing = -1;
    ApplyAllHotkeys(ctx);   // 成功则 toast「已保存…」，失败（别行非法）弹格式说明
}

// ---------------------------------------------------------------------------
// 设置页：截图翻译卡片 + 「?」申请教程模态弹窗
// ---------------------------------------------------------------------------
std::wstring TrimTransStr(std::wstring s)
{
    const size_t b = s.find_first_not_of(L" \t\r\n");
    if (b == std::wstring::npos)
        return L"";
    const size_t e = s.find_last_not_of(L" \t\r\n");
    return s.substr(b, e - b + 1);
}

std::wstring SafeEncryptOrKeep(const std::wstring& plain, const std::wstring& oldEnc)
{
    if (plain.empty())
        return L"";
    const std::wstring enc = ProtectSecretB64(plain);
    return enc.empty() ? oldEnc : enc;
}

void LoadTransBuffers(const Settings& cfg)
{
    CopyToBuf(g_zhipuKeyBuf, sizeof(g_zhipuKeyBuf), UnprotectSecretB64(cfg.transZhipuKeyEnc));
    CopyToBuf(g_zhipuModelBuf, sizeof(g_zhipuModelBuf), cfg.transZhipuModel);
    CopyToBuf(g_baiduAppIdBuf, sizeof(g_baiduAppIdBuf), cfg.transBaiduAppId);
    CopyToBuf(g_baiduKeyBuf, sizeof(g_baiduKeyBuf), UnprotectSecretB64(cfg.transBaiduKeyEnc));
    CopyToBuf(g_niuAppIdBuf, sizeof(g_niuAppIdBuf), cfg.transNiuAppId);
    CopyToBuf(g_niuKeyBuf, sizeof(g_niuKeyBuf), UnprotectSecretB64(cfg.transNiuKeyEnc));
    CopyToBuf(g_customUrlBuf, sizeof(g_customUrlBuf), cfg.transCustomUrl);
    CopyToBuf(g_customKeyBuf, sizeof(g_customKeyBuf), UnprotectSecretB64(cfg.transCustomKeyEnc));
    CopyToBuf(g_customModelBuf, sizeof(g_customModelBuf), cfg.transCustomModel);
    snprintf(g_transLimitBuf, sizeof(g_transLimitBuf), "%d", cfg.transMonthlyLimitK);
}

void SyncTransBuffers(Settings& cfg, bool save)
{
    cfg.transZhipuKeyEnc  = SafeEncryptOrKeep(TrimTransStr(Utf8ToWide(g_zhipuKeyBuf)), cfg.transZhipuKeyEnc);
    cfg.transZhipuModel   = TrimTransStr(Utf8ToWide(g_zhipuModelBuf));
    if (cfg.transZhipuModel.empty()) cfg.transZhipuModel = L"glm-4.7-flash";
    cfg.transBaiduAppId   = TrimTransStr(Utf8ToWide(g_baiduAppIdBuf));
    cfg.transBaiduKeyEnc  = SafeEncryptOrKeep(TrimTransStr(Utf8ToWide(g_baiduKeyBuf)), cfg.transBaiduKeyEnc);
    cfg.transNiuAppId     = TrimTransStr(Utf8ToWide(g_niuAppIdBuf));
    cfg.transNiuKeyEnc    = SafeEncryptOrKeep(TrimTransStr(Utf8ToWide(g_niuKeyBuf)), cfg.transNiuKeyEnc);
    cfg.transCustomUrl    = TrimTransStr(Utf8ToWide(g_customUrlBuf));
    cfg.transCustomKeyEnc = SafeEncryptOrKeep(TrimTransStr(Utf8ToWide(g_customKeyBuf)), cfg.transCustomKeyEnc);
    cfg.transCustomModel  = TrimTransStr(Utf8ToWide(g_customModelBuf));
    if (save)
        SaveSettings(cfg);
}

bool SecretInputRow(const char* id, const char* label, float labelW,
                    char* buf, size_t cap, bool& showSecret, bool* commitOut = nullptr)
{
    ImGui::PushID(id);
    FieldLabel(label, labelW);
    const float btnW = 64.0f;
    const float avail = ImGui::GetContentRegionAvail().x;
    float inputW = avail - btnW - ImGui::GetStyle().ItemSpacing.x - Control::EdgeInset;
    if (inputW < 80.0f) inputW = 80.0f;
    ImGui::SetNextItemWidth(inputW);
    const ImGuiInputTextFlags flags = showSecret ? ImGuiInputTextFlags_None
                                                : ImGuiInputTextFlags_Password;
    const bool edited = ImGui::InputText("##sec", buf, cap, flags);
    const bool commit = ImGui::IsItemDeactivatedAfterEdit();
    if (commitOut) *commitOut = commit;
    ImGui::SameLine(0.0f, Space::Sm);
    if (SecondaryButton("show_btn", showSecret ? "隐藏" : "显示",
                        ImVec2(btnW, ImGui::GetFrameHeight())))
        showSecret = !showSecret;
    ImGui::PopID();
    return edited;
}

bool PlainInputRow(const char* id, const char* label, float labelW,
                   char* buf, size_t cap, bool* commitOut = nullptr,
                   ImGuiInputTextFlags extraFlags = ImGuiInputTextFlags_None)
{
    ImGui::PushID(id);
    FieldLabel(label, labelW);
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - Control::EdgeInset);
    const bool edited = ImGui::InputText("##plain", buf, cap, extraFlags);
    if (commitOut) *commitOut = ImGui::IsItemDeactivatedAfterEdit();
    ImGui::PopID();
    return edited;
}

struct GuideInfo
{
    const char* title;
    const char* siteUrl;
    const char* quotaText;
    std::vector<std::string> steps;
    const char* tipsText;
};

const GuideInfo& GetGuideFor(int provider)
{
    static const GuideInfo guides[TransProviderCount] = {
        {
            "智谱 GLM 免费 API 申请指南",
            "https://open.bigmodel.cn/",
            "免费政策：免费模型 glm-4.7-flash 0 元调用，不按字符计费、每月不限总量（仅限制调用频率，约 1 并发）。翻译质量是几家里最好的，长期免费。需要实名认证，但不需要绑银行卡。",
            {
                "1. 打开智谱开放平台 https://open.bigmodel.cn/ ，用手机号注册或登录。",
                "2. 按提示完成「个人实名认证」（身份证或人脸核验即可，无需绑定银行卡；免费模型必须实名后才可调）。",
                "3. 进入右上角「控制台」（个人中心），在左侧找到「API Key 管理」。直达网址：https://bigmodel.cn/usercenter/proj-mgmt/apikeys",
                "4. 点击「创建新的 API Key」，名字随意（如 Capture），创建后复制那串 Key（形如 xxxx.xxxx）。",
                "5. 回到本软件设置页，选择「智谱 GLM」，把 Key 粘贴进「API Key」框；模型名保持默认 glm-4.7-flash。",
                "6. 点下方「测试翻译」按钮，看到绿色「测试成功」就可以去框选翻译了。",
            },
            "注意：免费模型会不定期换代（例如上一代 glm-4.5-flash 已于 2026-01 下线并自动路由到 glm-4.7-flash）。若以后遇到「模型不存在」，把「模型名」改成智谱当前免费的 Flash 型号即可。弹窗报错提示限流（1302/429）时稍等几秒再试。"
        },
        {
            "百度翻译 API 申请指南",
            "https://api.fanyi.baidu.com/",
            "免费政策：标准版每月仅免 5 万字符（QPS=1、单次上限 1000 字符）；完成个人实名认证后切换为「高级版」，每月免 100 万字符（QPS=10、单次上限 6000 字符）。超出免费额度若账户有余额会按 49 元/百万字符扣费，建议配合下方月度上限使用。",
            {
                "1. 打开百度翻译开放平台 https://api.fanyi.baidu.com/ ，登录百度账号，点「管理控制台」。",
                "2. 开发者类型选「个人开发者」，填基本资料提交（即刻开通），再按引导完成「个人实名认证」（身份证信息即可，不需要绑银行卡）。",
                "3. 在产品服务/开通服务里找到「通用文本翻译」并开通；开通后在控制台顶部的版本下拉里，把「标准版」切换为「高级版」（个人认证后可切）。",
                "4. 在控制台页面底部的「申请信息」区域，复制 APP ID 和 密钥（注意不是百度智能云里的 AccessKey）。",
                "5. 回到本软件选「百度翻译」，分别填入 APP ID 与密钥；若你已在百度控制台切到高级版，勾选「已是高级版」。",
                "6. 点「测试翻译」确认成功。",
            },
            "注意：没切高级版前请务必不要勾「已是高级版」，否则软件按 QPS=10 发请求会触发百度 54003 频率超限。若报 54004（余额不足），说明超出当月免费额度或欠费，请去百度控制台查看用量与版本。"
        },
        {
            "小牛翻译 API 申请指南",
            "https://niutrans.com/",
            "免费政策：每天免费赠送 100 积分（可翻译约 20 万字符），每天自动重置、长期有效；按天计算对截图翻译非常够用。未充值账户在免费额度用完后只会报错不会扣现金。",
            {
                "1. 打开小牛翻译云平台 https://niutrans.com/ ，注册账号并登录。",
                "2. 进入「控制台」，按提示完成实名认证（以平台当前要求为准）。",
                "3. 在左侧菜单点击「API 应用」，在列表里找到「文本 API」，点击「开通」按钮（是「文本 API」，不要开通成别的文档/语音接口）。",
                "4. 开通后在该「文本 API」应用的详情里，可以看到 APPID 和 API-KEY。",
                "5. 回到本软件选「小牛翻译」，把 APPID 填进「AppId」框、API-KEY 填进「APIKey」框（不要填反）。",
                "6. 点「测试翻译」确认通过。",
            },
            "注意：v2 接口的鉴权与 timestamp（毫秒时间戳）强相关，若遇到偶发鉴权报错请先重试一次；若持续报 20001/21000 鉴权失败，多半是 AppId 与 APIKey 填错或未开通「文本 API」。"
        },
        {
            "自定义 OpenAI 兼容接口配置指南",
            "https://ollama.com/",
            "说明：这是一套通用通道（OpenAI /chat/completions 兼容格式），填什么服务由你决定，费用/免费政策取决于该服务方本身。",
            {
                "【方式一：本地 Ollama（完全免费、离线）】",
                "1. 官网 https://ollama.com/ 下载安装 Ollama 并启动（安装后后台自动运行，或命令行执行 ollama serve）。",
                "2. 用命令行拉一个模型，例如：ollama pull qwen2.5:7b 。",
                "3. 本软件接口地址填：http://127.0.0.1:11434/v1 （只填到 /v1 会自动补上 /chat/completions）；模型名填 qwen2.5:7b；API Key 留空即可。",
                "【方式二：在线大模型平台（DeepSeek 等，按平台自身计费）】",
                "1. 去对应平台（如 DeepSeek 开放平台 https://platform.deepseek.com/ ）注册并创建 API Key。",
                "2. 接口地址填平台文档的 chat completions 完整地址（DeepSeek：https://api.deepseek.com/chat/completions ；阿里百炼：https://dashscope.aliyuncs.com/compatible-mode/v1 ）。",
                "3. 模型名按平台要求填（如 deepseek-chat），API Key 粘贴你申请的 Key。",
            },
            "注意：本地 Ollama 走 http 本机回环不经过外网；若连接失败（12029）请确认 Ollama 客户端正在运行且模型已 pull 完成。"
        },
    };
    if (provider < 0 || provider >= TransProviderCount)
        provider = 0;
    return guides[provider];
}

void DrawTranslateGuideModal(Settings& cfg)
{
    if (g_openTransGuide)
    {
        g_guideProvider = cfg.translateProvider;
        ImGui::OpenPopup("翻译 API 申请指南");
        g_openTransGuide = false;
    }

    const float dispW = ImGui::GetIO().DisplaySize.x;
    const float dispH = ImGui::GetIO().DisplaySize.y;
    float maxW = dispW * 0.86f;
    if (maxW > 640.0f) maxW = 640.0f;
    float minW = maxW < 440.0f ? maxW : 440.0f;
    ImGui::SetNextWindowSizeConstraints(ImVec2(minW, 0.0f), ImVec2(maxW, dispH * 0.86f));

    if (!ImGui::BeginPopupModal("翻译 API 申请指南", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        return;

    const GuideInfo& g = GetGuideFor(g_guideProvider);
    PushFontSlot(FontTitle);
    ImGui::TextUnformatted(g.title);
    PopFontSlot();

    const float wrapW = ImGui::GetContentRegionAvail().x;
    const float wrapX = ImGui::GetCursorPos().x + wrapW;
    ImGui::PushTextWrapPos(wrapX);

    ImGui::TextColored(Pal::Success(), "%s", "免费额度说明");
    ImGui::TextUnformatted(g.quotaText);
    ImGui::Spacing();
    ImGui::TextColored(Pal::Accent(), "%s", "申请与填写步骤");
    for (const auto& s : g.steps)
    {
        ImGui::TextUnformatted(s.c_str());
        ImGui::Dummy(ImVec2(0.0f, 2.0f));
    }
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, Pal::Warning());
    ImGui::TextUnformatted(g.tipsText);
    ImGui::PopStyleColor();

    ImGui::PopTextWrapPos();

    ImGui::Dummy(ImVec2(0.0f, Space::Md));
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0.0f, Space::Sm));

    if (SecondaryButton("guide_open", "打开申请网站",
                        ImVec2(140.0f, Control::Button)))
    {
        ShellExecuteW(nullptr, L"open", Utf8ToWide(g.siteUrl).c_str(),
                      nullptr, nullptr, SW_SHOWNORMAL);
    }
    ImGui::SameLine(0.0f, Space::Sm);
    if (SecondaryButton("guide_copy", "复制网址",
                        ImVec2(110.0f, Control::Button)))
    {
        ImGui::SetClipboardText(g.siteUrl);
    }
    ImGui::SameLine(0.0f, Space::Sm);
    if (SecondaryButton("guide_close", "我知道了",
                        ImVec2(110.0f, Control::Button)))
    {
        ImGui::CloseCurrentPopup();
    }

    ImGui::EndPopup();
}

void DrawTranslateCard(AppState& st, Settings& cfg)
{
    if (!g_transBufInit)
    {
        LoadTransBuffers(cfg);
        g_transBufInit = true;
    }

    PushCardStyle(Control::CardPad);
    ImGui::BeginChild("trans_card", ImVec2(0.0f, 0.0f),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    PopCardStyle();

    SectionTitle("截图翻译");

    const char* labels[] = { "服务商", "OCR 识别语言", "目标语言", "月度上限" };
    const float labelW = MeasureLabelColumn(labels, 4);

    const char* provItems[TransProviderCount] = {
        "智谱 GLM（免费，推荐）", "百度翻译", "小牛翻译", "自定义 OpenAI 兼容"
    };
    const float rowAvail = ImGui::GetContentRegionAvail().x;
    const float qBtnW = 32.0f;
    float comboW = rowAvail - labelW - qBtnW - ImGui::GetStyle().ItemSpacing.x - Control::EdgeInset;
    if (comboW < 120.0f) comboW = 120.0f;
    if (ComboRow("trans_provider", "服务商", labelW, provItems, TransProviderCount,
                 &cfg.translateProvider, comboW))
    {
        SyncTransBuffers(cfg, true);
        st.transTestText.clear();
    }
    ImGui::SameLine(0.0f, Space::Sm);
    if (SecondaryButton("trans_prov_q", "?", ImVec2(qBtnW, ImGui::GetFrameHeight())))
        g_openTransGuide = true;
    HintText("不知道选哪个就用默认的「智谱 GLM」：免费大模型、长期免费；选好服务商后点右边的「?」查看对应申请网址与步骤");

    if (cfg.translateProvider == TransProviderZhipu)
    {
        bool commit = false;
        if (SecretInputRow("z_key", "API Key", labelW, g_zhipuKeyBuf, sizeof(g_zhipuKeyBuf),
                           g_showSecret[0], &commit) || commit)
            SyncTransBuffers(cfg, commit);
        commit = false;
        if (PlainInputRow("z_model", "模型名", labelW, g_zhipuModelBuf, sizeof(g_zhipuModelBuf), &commit) || commit)
            SyncTransBuffers(cfg, commit);
        HintText("免费模型默认 glm-4.7-flash；Key 默认星号隐藏，点「显示」可核对粘贴内容");
    }
    else if (cfg.translateProvider == TransProviderBaidu)
    {
        bool commit = false;
        if (PlainInputRow("b_id", "APP ID", labelW, g_baiduAppIdBuf, sizeof(g_baiduAppIdBuf), &commit) || commit)
            SyncTransBuffers(cfg, commit);
        commit = false;
        if (SecretInputRow("b_key", "密钥", labelW, g_baiduKeyBuf, sizeof(g_baiduKeyBuf),
                           g_showSecret[1], &commit) || commit)
            SyncTransBuffers(cfg, commit);
        if (ToggleRow("b_adv", "已是高级版（已完成个人实名认证）", &cfg.transBaiduAdvanced))
        {
            SyncTransBuffers(cfg, true);
        }
        if (cfg.transBaiduAdvanced)
            HintText("高级版：每月免 100 万字符，单次 6000 字符、QPS=10（软件自动按快速档位分段请求）");
        else
            HintText("标准版：每月仅免 5 万字符、单次 1000 字符、QPS=1（软件自动按 900 字符分段并限速，长文本会稍慢）");
    }
    else if (cfg.translateProvider == TransProviderNiuTrans)
    {
        bool commit = false;
        if (PlainInputRow("n_id", "AppId", labelW, g_niuAppIdBuf, sizeof(g_niuAppIdBuf), &commit) || commit)
            SyncTransBuffers(cfg, commit);
        commit = false;
        if (SecretInputRow("n_key", "APIKey", labelW, g_niuKeyBuf, sizeof(g_niuKeyBuf),
                           g_showSecret[2], &commit) || commit)
            SyncTransBuffers(cfg, commit);
        HintText("每日免费 20 万字符按天重置；从控制台「API 应用 → 文本 API」里复制 AppId 与 APIKey");
    }
    else
    {
        bool commit = false;
        if (PlainInputRow("c_url", "接口地址", labelW, g_customUrlBuf, sizeof(g_customUrlBuf), &commit) || commit)
            SyncTransBuffers(cfg, commit);
        commit = false;
        if (SecretInputRow("c_key", "API Key", labelW, g_customKeyBuf, sizeof(g_customKeyBuf),
                           g_showSecret[3], &commit) || commit)
            SyncTransBuffers(cfg, commit);
        commit = false;
        if (PlainInputRow("c_model", "模型名", labelW, g_customModelBuf, sizeof(g_customModelBuf), &commit) || commit)
            SyncTransBuffers(cfg, commit);
        HintText("填完整 chat/completions 地址，或只填到 /v1（自动补全）；本地 Ollama 地址填 http://127.0.0.1:11434/v1 且 Key 留空");
    }

    const wchar_t* targetCodes[] = { L"zh-Hans", L"zh-Hant", L"en", L"ja", L"ko" };
    const char* targetItems[] = { "简体中文", "繁体中文", "英语", "日语", "韩语" };
    int curTarget = 0;
    for (int i = 0; i < 5; ++i)
        if (cfg.translateTargetLang == targetCodes[i])
            curTarget = i;
    if (ComboRow("trans_target", "目标语言", labelW, targetItems, 5, &curTarget))
    {
        cfg.translateTargetLang = targetCodes[curTarget];
        SaveSettings(cfg);
    }

    std::vector<std::wstring> tags;
    std::vector<std::string> labelsUtf8;
    tags.push_back(L"");
    labelsUtf8.push_back("自动 / 默认（中文优先，未装中文则跟随系统）");
    for (const auto& t : GetInstalledOcrLanguageTags())
    {
        tags.push_back(t);
        std::string friendly;
        if (t.rfind(L"zh-Hans", 0) == 0) friendly = "中文（简体）";
        else if (t.rfind(L"zh-Hant", 0) == 0) friendly = "中文（繁体）";
        else if (t.rfind(L"en", 0) == 0) friendly = "英语";
        else if (t.rfind(L"ja", 0) == 0) friendly = "日语";
        else if (t.rfind(L"ko", 0) == 0) friendly = "韩语";
        else friendly = WideToUtf8Str(t);
        const std::string tag8 = WideToUtf8Str(t);
        if (friendly.find(tag8) == std::string::npos)
            friendly += " (" + tag8 + ")";
        labelsUtf8.push_back(friendly);
    }
    int curOcr = 0;
    bool foundOcr = false;
    for (size_t i = 0; i < tags.size(); ++i)
    {
        if (tags[i] == cfg.ocrLangTag)
        {
            curOcr = (int)i;
            foundOcr = true;
            break;
        }
    }
    if (!foundOcr && !cfg.ocrLangTag.empty())
    {
        tags.push_back(cfg.ocrLangTag);
        labelsUtf8.push_back("(当前设置的语言包未安装) " + WideToUtf8Str(cfg.ocrLangTag));
        curOcr = (int)tags.size() - 1;
    }
    std::vector<const char*> itemPtrs;
    for (const auto& s : labelsUtf8)
        itemPtrs.push_back(s.c_str());
    if (ComboRow("trans_ocr_lang", "OCR 识别语言", labelW, itemPtrs.data(),
                 (int)itemPtrs.size(), &curOcr))
    {
        if (curOcr >= 0 && curOcr < (int)tags.size())
            cfg.ocrLangTag = tags[curOcr];
        SaveSettings(cfg);
    }
    HintText("文字识别与截图翻译共用此项；翻英文/日文截图请对应选英语/日语（下拉只列本机已装 OCR 语言包）");

    bool commitLimit = false;
    if (PlainInputRow("t_limit", "月度上限", labelW, g_transLimitBuf, sizeof(g_transLimitBuf),
                      &commitLimit, ImGuiInputTextFlags_CharsDecimal) || commitLimit)
    {
        long v = strtol(g_transLimitBuf, nullptr, 10);
        if (v < 0) v = 0;
        if (v > 1000000) v = 1000000;
        cfg.transMonthlyLimitK = (int)v;
        if (commitLimit)
        {
            snprintf(g_transLimitBuf, sizeof(g_transLimitBuf), "%d", (int)v);
            SaveSettings(cfg);
        }
    }
    long long usedChars = 0;
    {
        SYSTEMTIME stNow{};
        GetLocalTime(&stNow);
        char mbuf[16]{};
        snprintf(mbuf, sizeof(mbuf), "%04d-%02d", (int)stNow.wYear, (int)stNow.wMonth);
        if (WideToUtf8Str(cfg.transUsageMonth) == mbuf)
            usedChars = cfg.transUsageChars;
    }
    char usageLine[256]{};
    snprintf(usageLine, sizeof(usageLine),
             "单位：千字符（填 0 表示不限制）。本月本机累计估算已用 %lld 字符（仅统计本机成功请求，实际账单以云控制台为准）",
             usedChars);
    HintText(usageLine);

    ImGui::Dummy(ImVec2(0.0f, Space::Xs));
    if (SecondaryButton("trans_save_btn", "保存配置", ImVec2(110.0f, Control::Button)))
    {
        SyncTransBuffers(cfg, true);
        st.SetToast(L"翻译配置已保存（密钥已加密存储）");
    }
    ImGui::SameLine(0.0f, Space::Sm);
    if (SecondaryButton("trans_test_btn", "测试翻译", ImVec2(110.0f, Control::Button)))
    {
        SyncTransBuffers(cfg, true);
        std::wstring verr;
        if (!ValidateTranslateConfig(cfg, verr))
        {
            st.transTestText = verr;
            st.transTestOk = false;
        }
        else if (TranslateBusy())
        {
            st.transTestText = L"当前有翻译任务正在进行，请等它完成后再测试。";
            st.transTestOk = false;
        }
        else if (StartTranslateTest(cfg))
        {
            st.transTestText = L"正在请求翻译接口进行测试，请稍候…";
            st.transTestOk = false;
        }
        else
        {
            st.transTestText = L"测试任务启动失败，请查看日志或稍后重试。";
            st.transTestOk = false;
        }
    }
    HintText("测试按钮会直接翻译一句固定测试句，用来验证 Key、实名与接口是否可用；会自动保存上方填写内容");

    if (!st.transTestText.empty())
    {
        ImVec4 col = st.transTestOk ? Pal::Success() : Pal::Danger();
        if (!st.transTestOk && st.transTestText.rfind(L"正在", 0) == 0)
            col = Pal::Warning();
        const float wrapX = ImGui::GetCursorPos().x + ImGui::GetContentRegionAvail().x;
        ImGui::PushTextWrapPos(wrapX);
        ImGui::TextColored(col, "%s", WideToUtf8Str(st.transTestText).c_str());
        ImGui::PopTextWrapPos();
    }

    ImGui::EndChild();

    ImGui::Dummy(ImVec2(0.0f, Space::Sm));
    DrawTranslateGuideModal(cfg);
}

void DrawSettingsPage(const UiContext& ctx)
{
    Settings& cfg = *ctx.cfg;
    AppState& st = *ctx.st;

    if (g_hkEdit[0][0] == '\0')
    {
        CopyToBuf(g_hkEdit[0], sizeof(g_hkEdit[0]), cfg.hotkeyCapture);
        CopyToBuf(g_hkEdit[1], sizeof(g_hkEdit[1]), cfg.hotkeyRecord);
        CopyToBuf(g_hkEdit[2], sizeof(g_hkEdit[2]), cfg.hotkeyShow);
        CopyToBuf(g_hkEdit[3], sizeof(g_hkEdit[3]), cfg.hotkeyPause);
        CopyToBuf(g_hkEdit[4], sizeof(g_hkEdit[4]), cfg.hotkeyAnnot);
        CopyToBuf(g_hkEdit[5], sizeof(g_hkEdit[5]), cfg.hotkeyLongShot);
        CopyToBuf(g_hkEdit[6], sizeof(g_hkEdit[6]), cfg.hotkeyTranslate);
    }

    PageTitle("设置", "全局快捷键在窗口隐藏时依然生效；与应用冲突时会自动回退");

    float pad = Control::CardPad;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 cardMin = ImGui::GetCursorScreenPos();
    float cardW = ImGui::GetContentRegionAvail().x;

    // 卡片高度随内容自适应：内容画在通道 1，背景/边框画在通道 0 垫底。
    // 固定高度过小时内容会溢出卡片，下方按钮再按固定底缘定位就会压在溢出文字上。
    dl->ChannelsSplit(2);
    dl->ChannelsSetCurrent(1);
    ImGui::SetCursorScreenPos(ImVec2(cardMin.x + pad, cardMin.y + pad));
    // 卡片不是独立 child，没有 WindowPadding：换行后光标会退回内容区左缘（贴卡片边）。
    // 缩进一个 pad，让循环内每组的标题/输入框/说明、以及底部格式说明都保持同一左缘留白
    ImGui::Indent(pad);

    // 右侧需留出「更改按钮 + 实际生效文本」的位置，输入宽度据此反推。
    // 按钮高传 0：SecondaryButton 会回退到 GetFrameHeight()，与输入框同高
    float fieldW = cardW - pad * 2.0f - 150.0f;
    constexpr float kChangeBtnW = 76.0f;
    const float hkInputW = fieldW - kChangeBtnW - ImGui::GetStyle().ItemSpacing.x;
    constexpr size_t kHotkeyBufSize = sizeof(g_hkEdit[0]);
    struct Row
    {
        const char* label;
        const char* desc;
        const wchar_t* eff;
        char* buf;
    };
    const Row rows[kHotkeyCount] = {
        { "区域截图", "移动选窗口 / 拖拽选区域", ctx.hotkeyCapture.c_str(), g_hkEdit[0] },
        { "开始 / 停止录制", "再次按下则结束当前录制", ctx.hotkeyRecord.c_str(),  g_hkEdit[1] },
        { "显示主窗口", "从托盘恢复窗口",           ctx.hotkeyShow.c_str(),    g_hkEdit[2] },
        { "暂停 / 继续录制", "仅在录制中有效",       ctx.hotkeyPause.c_str(),   g_hkEdit[3] },
        { "实时标注", "录制中显示/隐藏屏幕标注层", ctx.hotkeyAnnot.c_str(),   g_hkEdit[4] },
        { "长截屏", "滚动截取整个页面（自动滚动）", ctx.hotkeyLongShot.c_str(), g_hkEdit[5] },
        { "截图翻译", "框选松手即自动识别并翻译（需配置下方翻译 API）", ctx.hotkeyTranslate.c_str(), g_hkEdit[6] },
    };

    for (int i = 0; i < kHotkeyCount; ++i)
    {
        ImGui::PushID(i);
        SectionTitle(rows[i].label);

        const bool capturing = (g_hkCapturing == i);
        bool valid = true;
        if (capturing)
        {
            // 捕获态：输入框只做提示展示（禁用防编辑），按键轮询见 PollHotkeyCapture
            char prompt[96] = {};
            strncpy_s(prompt, "请按下组合键…（Esc 取消）", _TRUNCATE);
            ImGui::BeginDisabled();
            ImGui::SetNextItemWidth(hkInputW);
            ImGui::InputText("##hkcap", prompt, sizeof(prompt),
                             ImGuiInputTextFlags_ReadOnly);
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (SecondaryButton("hk_cancel", "取消", ImVec2(kChangeBtnW, 0.0f)))
            {
                g_hkCapturing = -1;
                st.SetToast(L"已取消更改热键");
            }
            PollHotkeyCapture(ctx, i);
        }
        else
        {
            valid = HotkeyManager::IsValidText(Utf8ToWide(rows[i].buf));
            // 别行捕获中：本行输入框禁用（按键只进捕获行），「更改」可点（切换捕获目标）
            const bool locked = (g_hkCapturing != -1);
            if (locked)
                ImGui::BeginDisabled();
            if (!valid)
                ImGui::PushStyleColor(ImGuiCol_FrameBg, Pal::ErrorFieldBg());
            ImGui::SetNextItemWidth(hkInputW);
            ImGui::InputText("##hk", rows[i].buf, kHotkeyBufSize);
            if (!valid)
                ImGui::PopStyleColor();
            if (locked)
                ImGui::EndDisabled();
            ImGui::SameLine();
            if (SecondaryButton("hk_change", "更改", ImVec2(kChangeBtnW, 0.0f)))
            {
                // 点下按钮的同时输入框已被逐出焦点（点击即换 ActiveId），
                // 且捕获期间三行输入框全是禁用态，按键落不进任何框里
                g_hkCapturing = i;
            }
        }

        std::string effText = rows[i].eff[0] ? WideToUtf8Str(rows[i].eff) : std::string("未生效");
        ImGui::SameLine();
        if (rows[i].eff[0])
            ImGui::TextUnformatted(effText.c_str());
        else
            ImGui::TextColored(Pal::Warning(), "%s", effText.c_str());
        ImGui::PopID();

        // 错误不能只靠底色传达：色觉障碍用户无法分辨红底与普通底，
        // 故底色之外必须给出文字说明，且占用与说明同一行以保持行高稳定
        if (capturing)
            HintText("先按住修饰键（Ctrl/Alt/Shift/Win），再按主键（A-Z / 0-9 / F1-F12 等）");
        else if (valid)
            HintText(rows[i].desc);
        else
            HintTextColored("格式无法识别，请参照下方说明修正", Pal::Danger());
    }

    ImGui::NewLine();
    ImGui::TextDisabled("格式：修饰键(Ctrl/Alt/Shift/Win) + 键(A-Z / 0-9 / F1-F12)，如 Ctrl+Shift+S");
    ImGui::TextDisabled("默认全部为 Ctrl+Shift+字母；与其它程序冲突时自动回退到 Win+Shift / Alt+Shift 同键");
    ImGui::TextDisabled("配置文件：%s",
                        WideToUtf8Str(SettingsFilePath()).c_str());
    ImGui::Unindent(pad);   // 与卡片开头的 Indent 配对，避免缩进泄漏到下方按钮行

    // 内容终点扣除行尾 ItemSpacing 即卡片底缘，补上 padding 后垫背景
    ImVec2 cardMax(cardMin.x + cardW,
                   ImGui::GetCursorScreenPos().y - ImGui::GetStyle().ItemSpacing.y + pad);
    dl->ChannelsSetCurrent(0);
    DrawCard(cardMin, cardMax, Radius::Card, Pal::CardBg(), pad);
    dl->ChannelsMerge();

    ImGui::SetCursorScreenPos(ImVec2(cardMin.x + pad, cardMax.y + Space::Md));
    if (SecondaryButton("apply_hk", "应用并保存", ImVec2(140.0f, Control::Button)))
        ApplyAllHotkeys(ctx);   // 手动输入入口；按键捕获成功后同样走这里自动应用
    ImGui::SameLine();
    if (SecondaryButton("open_cfg_dir", "打开配置目录", ImVec2(140.0f, Control::Button)))
    {
        std::wstring dir, file;
        SplitPath(SettingsFilePath(), dir, file);
        if (!EnsureDir(dir))
            st.errPopup = "无法创建配置目录";
        else if (!RevealInExplorer(dir + L"\\" + file))
            st.errPopup = "无法打开配置目录";
    }

    // ================= 截图翻译 =================
    ImGui::Dummy(ImVec2(0.0f, Space::Sm));
    DrawTranslateCard(st, cfg);

    // ================= 通用 =================
    // 卡片高度按内容行数累加（标题 + 开关行 + 说明），避免写死被 DPI/字号放大撑爆
    {
        float gpad = Control::CardPad;
        float cardH = gpad * 2.0f
                    + TextLineH(FontSmall)                            // 「通用」小标题
                    + Control::Row + ImGui::GetStyle().ItemSpacing.y  // 开关行
                    + TextLineH(FontSmall);                           // 说明文字
        PushCardStyle(gpad);
        ImGui::BeginChild("general_card", ImVec2(0.0f, cardH),
                          ImGuiChildFlags_Borders);
        PopCardStyle();
        SectionTitle("通用");

        // 开关态每帧读注册表实际状态：外部（任务管理器/注册表编辑器）改动后 UI 也能如实显示；
        // 切换失败时不改配置，下一帧查询结果自动把开关弹回
        bool on = AutostartIsEnabled();
        if (ToggleRow("autostart", "开机自动启动", &on))
        {
            bool ok = on ? AutostartEnable() : AutostartDisable();
            if (ok)
            {
                cfg.autoStart = on;
                SaveSettings(cfg);
                st.SetToast(on ? L"已开启开机自动启动" : L"已关闭开机自动启动");
            }
            else
            {
                st.errPopup = on ? "开启自启动失败：无法写入注册表"
                                 : "关闭自启动失败：无法删除注册表值";
            }
        }
        HintText("登录 Windows 后自动启动并显示托盘图标");
        ImGui::EndChild();
    }

    // ================= 版本与更新 =================
    ImGui::Dummy(ImVec2(0.0f, Space::Sm));
    DrawUpdateCard(ctx, ImGui::GetContentRegionAvail().x);
}

}   // namespace

// ---------------------------------------------------------------------------
// 导航栏
// ---------------------------------------------------------------------------
void UiApp::DrawNav(float height)
{
    ImVec2 mn = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(mn, ImVec2(mn.x + kNavWidth, mn.y + height),
                      ImGui::GetColorU32(Pal::NavBg()));
    dl->AddLine(ImVec2(mn.x + kNavWidth, mn.y),
                ImVec2(mn.x + kNavWidth, mn.y + height),
                ImGui::GetColorU32(Pal::Border()));

    // 顶部标识：应用图标（与标题栏/任务栏/托盘同一图标，纹理由 main 预先生成）
    const float iconPx = Space::Xl + Space::Sm;
    float titleY = mn.y + Space::Xl - Space::Xs;
    if (st_ && st_->appIconSRV)
    {
        const float ix = mn.x + (kNavWidth - iconPx) * 0.5f;
        const float iy = mn.y + Space::Sm;
        dl->AddImage((ImTextureID)st_->appIconSRV.Get(), ImVec2(ix, iy),
                     ImVec2(ix + iconPx, iy + iconPx));
        titleY = iy + iconPx + 4.0f;
    }
    PushFontSlot(FontTitle);
    ImVec2 ts = ImGui::CalcTextSize("Capture");
    dl->AddText(ImVec2(mn.x + (kNavWidth - ts.x) * 0.5f, titleY),
                ImGui::GetColorU32(Pal::Text()), "Capture");
    PopFontSlot();

    // 导航项：首项自 kNavTop 起，之后按 项高 + 音阶间距 递推
    constexpr float kNavTop = 80.0f;   // 让出顶部图标 + 名称占用的高度
    float y = mn.y + kNavTop;
    for (int i = 0; i < kPageCount; ++i)
    {
        ImGui::SetCursorScreenPos(ImVec2(mn.x + Space::Sm, y));
        if (NavItem(kPageNames[i], kPageNames[i], page_ == i,
                    kNavWidth - Space::Sm * 2.0f, Control::NavItem))
        {
            if (page_ != i)
                // 走 SetPage：它会一并作废未完成的热键捕获。此前直接改 page_，
                // 带着捕获态切离设置页后轮询不再执行，全局热键会被 WM_HOTKEY 永久吞掉
                SetPage(i);
        }
        y += Control::NavItem + Control::NavGap;
    }

    // 底部版本号（取自 core/version.h，与 exe 属性、Release tag 同源；
    // 主题开关在下方状态栏左下角，见 DrawStatusBar）
    PushFontSlot(FontSmall);
    const char* kVersion = Update::VersionDisplay();
    ImVec2 vs = ImGui::CalcTextSize(kVersion);
    dl->AddText(ImVec2(mn.x + (kNavWidth - vs.x) * 0.5f,
                       mn.y + height - Space::Md - Control::Row * 0.5f),
                ImGui::GetColorU32(Pal::TextDim()), kVersion);
    PopFontSlot();
}

// ---------------------------------------------------------------------------
// 状态栏
// ---------------------------------------------------------------------------
void UiApp::DrawStatusBar(float width)
{
    AppState& st = *st_;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float y = ImGui::GetWindowHeight() - kStatusH;
    ImVec2 mn(kNavWidth, y);
    ImVec2 mx(width, y + kStatusH);
    // 导航栏底部的左下角空区一并铺底色，作为主题开关的落点（与导航栏连成一体）
    dl->AddRectFilled(ImVec2(0.0f, y), mx, ImGui::GetColorU32(Pal::NavBg()));
    dl->AddLine(ImVec2(0.0f, mn.y), ImVec2(mx.x, mn.y), ImGui::GetColorU32(Pal::Border()));

    // 左下角：主题开关（点击切换浅/深色），位于版本号下方、状态文字左侧
    const float tgW = 64.0f, tgH = Control::Row;
    ImGui::SetCursorScreenPos(ImVec2((kNavWidth - tgW) * 0.5f,
                                     (mn.y + mx.y) * 0.5f - tgH * 0.5f));
    if (ThemeToggle("theme_mode", tgW, tgH) && cfg_)
    {
        cfg_->darkMode = IsDarkMode();
        SaveSettings(*cfg_);
        st_->SetToast(IsDarkMode() ? L"已切换到深色模式" : L"已切换到浅色模式");
    }

    // 状态点 + 文本
    ImVec4 dot = Pal::TextDim();
    const char* text = "就绪";
    char timer[16] = {};
    if (st.State() == RunState::Recording)
    {
        dot = st.paused ? Pal::Warning() : Pal::Danger();
        const long long sec = RecElapsedSec(st);
        snprintf(timer, sizeof(timer), "%02lld:%02lld:%02lld", sec / 3600, (sec / 60) % 60, sec % 60);
        text = timer;
    }
    else if (st.State() == RunState::Saving)
    {
        dot = Pal::Warning();
        text = "正在保存文件…";
    }

    ImVec2 c = ImVec2(mn.x + Space::Lg, (mn.y + mx.y) * 0.5f);
    dl->AddCircleFilled(c, Space::Xs, ImGui::GetColorU32(dot));
    PushFontSlot(FontSmall);
    dl->AddText(ImVec2(c.x + Space::Md, c.y - ImGui::CalcTextSize(text).y * 0.5f),
                ImGui::GetColorU32(Pal::Text()), text);
    if (st.State() == RunState::Recording)
    {
        // 录制中紧跟计时器之后，间距按计时器文本宽度推算，避免压字
        const char* kRecLabel = st.paused ? "已暂停" : "录制中";
        dl->AddText(ImVec2(c.x + Space::Md + ImGui::CalcTextSize(text).x + Space::Sm,
                           c.y - ImGui::CalcTextSize(kRecLabel).y * 0.5f),
                    ImGui::GetColorU32(st.paused ? Pal::Warning() : Pal::Danger()), kRecLabel);
    }

    // 右侧：捕获帧率 + 音频异常提示（两路各自的失败原因合并展示，详细说明在录屏页）
    std::string right;
    ImVec4 rightCol = Pal::TextDim();
    if (!st.audioMicInfo.empty())
    {
        right = "麦克风不可用: " + WideToUtf8Str(st.audioMicInfo);
        rightCol = Pal::Warning();
    }
    else if (!st.audioSysInfo.empty())
    {
        right = "音频不可用: " + WideToUtf8Str(st.audioSysInfo);
        rightCol = Pal::Warning();
    }
    else
    {
        char fps[64];
        snprintf(fps, sizeof(fps), "捕获 %.0f FPS   %ux%u",
                 st.capFps, st.previewW, st.previewH);
        right = fps;
    }
    dl->AddText(ImVec2(mx.x - ImGui::CalcTextSize(right.c_str()).x - Space::Lg,
                       c.y - ImGui::CalcTextSize(right.c_str()).y * 0.5f),
                ImGui::GetColorU32(rightCol), right.c_str());

    // 临时提示：状态栏居中，5 秒后自动消失
    if (!st.toast.empty() && GetTickCount64() - st.toastTick < 5000)
    {
        std::string t = WideToUtf8Str(st.toast);
        ImVec2 ts = ImGui::CalcTextSize(t.c_str());
        dl->AddText(ImVec2((mn.x + mx.x) * 0.5f - ts.x * 0.5f, c.y - ts.y * 0.5f),
                    ImGui::GetColorU32(Pal::Accent()), t.c_str());
    }
    PopFontSlot();
}

// ---------------------------------------------------------------------------
// 错误弹窗
// ---------------------------------------------------------------------------
void UiApp::DrawErrorPopup()
{
    AppState& st = *st_;
    if (!st.errPopup.empty())
        ImGui::OpenPopup("错误");

    // 错误文案可能很长（OCR 语言包安装指引、带 HRESULT 的系统英文错误），
    // AlwaysAutoResize + TextUnformatted 会按最长一行把弹窗横向撑出屏幕。
    // 限制宽度并让正文自动换行，弹窗高度仍随内容自适应。
    const ImGuiIO& io = ImGui::GetIO();
    float maxW = io.DisplaySize.x - 40.0f;
    if (maxW > 640.0f)
        maxW = 640.0f;
    if (maxW < 240.0f)
        maxW = 240.0f;
    const float minW = maxW > 360.0f ? 360.0f : maxW;
    ImGui::SetNextWindowSizeConstraints(ImVec2(minW, 0.0f), ImVec2(maxW, 100000.0f));

    if (ImGui::BeginPopupModal("错误", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        // 正文带语义色，使弹窗性质一眼可辨
        ImGui::PushStyleColor(ImGuiCol_Text, Pal::Danger());
        ImGui::TextWrapped("%s", st.errPopup.c_str());
        ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(0.0f, Space::Md));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0.0f, Space::Sm));
        // 走自绘按钮，避免弹窗内混入 ImGui 原生按钮造成风格割裂
        constexpr float kOkW = 96.0f;
        ImGui::SetCursorPosX((ImGui::GetWindowSize().x - kOkW) * 0.5f);
        if (SecondaryButton("err_ok", "确定", ImVec2(kOkW, Control::Button)))
        {
            st.errPopup.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

// ---------------------------------------------------------------------------
// 主绘制
// ---------------------------------------------------------------------------
void UiApp::Draw()
{
    if (!st_ || !cfg_)
        return;

    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);

    ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
                             ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                             ImGuiWindowFlags_NoBringToFrontOnFocus |
                             ImGuiWindowFlags_NoSavedSettings;
    ImGui::Begin("CaptureTool", nullptr, flags);
    ImGui::PopStyleVar(2);

    ctx_.st = st_;
    ctx_.cfg = cfg_;

    float contentH = ImGui::GetContentRegionAvail().y - kStatusH;
    DrawNav(contentH);

    // 内容区：页面统一留白，标题不再贴住窗口上缘与导航分隔线。
    // 注意：ImGui 1.90+ 会把无边框 child 的 WindowPadding 强制清零，
    // 必须加 ImGuiChildFlags_AlwaysUseWindowPadding 留白才能真正生效。
    ImGui::SetCursorScreenPos(ImVec2(kNavWidth, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Control::CardPad, Space::Md));
    ImGui::BeginChild("content", ImVec2(0.0f, contentH),
                      ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleVar();
    switch (page_)
    {
    case 0:  DrawCapturePage(ctx_);  break;
    case 1:  DrawRecordPage(ctx_);   break;
    default: DrawSettingsPage(ctx_); break;
    }
    ImGui::EndChild();

    DrawStatusBar(io.DisplaySize.x);
    DrawErrorPopup();
    DrawUpdatePopup(ctx_);
    ImGui::End();
}
