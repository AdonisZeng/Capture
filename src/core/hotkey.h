#pragma once
// 全局快捷键：解析/格式化热键串，注册失败时自动回退到候选组合
// 热键通过 WM_HOTKEY 投递到主窗口，wParam 为下列 ID
#include <windows.h>
#include <string>

struct Settings;

#define HK_CAPTURE_ID 1   // 触发截图
#define HK_RECORD_ID  2   // 开始/停止录制
#define HK_SHOW_ID    3   // 显示主窗口
#define HK_PAUSE_ID   4   // 暂停 / 继续录制
#define HK_ANNOT_ID   5   // 显示/隐藏录制中的实时标注层
#define HK_LONGSHOT_ID 6  // 长截屏（滚动截图）
#define HK_TRANSLATE_ID 7 // 区域截屏翻译

class HotkeyManager
{
public:
    // 按 settings 重新注册全部热键。注册成功时 settings 保持不变；
    // 与系统冲突时自动改用候选组合，并就地写回 settings（保证 UI 显示的是实际生效值）。
    void Apply(HWND hwnd, Settings& s);
    void Unregister();

    bool IsCaptureBound() const { return boundCapture_; }
    bool IsRecordBound()  const { return boundRecord_; }
    bool IsShowBound()    const { return boundShow_; }
    bool IsPauseBound()   const { return boundPause_; }
    bool IsAnnotBound()   const { return boundAnnot_; }
    bool IsLongShotBound() const { return boundLongShot_; }
    bool IsTranslateBound() const { return boundTranslate_; }

    // "Ctrl+Shift+S" -> (mods, vk)。支持 Ctrl/Alt/Shift/Win + A-Z 0-9 F1-F12 Space Insert Delete
    static bool Parse(const std::wstring& text, UINT& mods, UINT& vk);
    static std::wstring Format(UINT mods, UINT vk);
    // 由按键捕获直接组装规范串（至少需要一个修饰键，主键须在支持集内）；失败返回 false
    static bool Compose(bool ctrl, bool alt, bool shift, bool win, UINT vk,
                        std::wstring& out);
    // 文本可被解析
    static bool IsValidText(const std::wstring& text);

private:
    // 依次尝试 text 及候选组合，成功时把实际值写回 out
    static bool BindOne(HWND hwnd, int id, const std::wstring& text,
                        std::wstring& out, std::wstring& err);
    HWND hwnd_ = nullptr;
    int  idCapture_ = 0, idRecord_ = 0, idShow_ = 0, idPause_ = 0, idAnnot_ = 0;
    int  idLongShot_ = 0;
    int  idTranslate_ = 0;
    bool boundCapture_ = false, boundRecord_ = false, boundShow_ = false, boundPause_ = false;
    bool boundAnnot_   = false;
    bool boundLongShot_ = false;
    bool boundTranslate_ = false;
};
