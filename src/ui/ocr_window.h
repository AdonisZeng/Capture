#pragma once
// 文字识别 / 截图翻译结果小窗：置顶工具窗，只读多行文本（可选中/滚动）+ 复制 + 关闭。
// 两种窗口拥有各自独立的状态，可同时打开互不覆盖；均解绑 IMM 防输入法兼容问题。
#include <windows.h>
#include <string>

// ---- 文字识别结果窗 ----
// busy = true 时复制按钮禁用（识别进行中）；copyEnabled 控制复制按钮是否可用。
void ShowOcrResultWindow(HWND owner, const std::wstring& text, bool busy, bool copyEnabled);
void SetOcrResultWindowText(const std::wstring& text, bool busy, bool copyEnabled);
bool OcrResultWindowVisible();
void CloseOcrResultWindow();

// ---- 截图翻译结果窗 ----
// 弹出/复用翻译窗并显示进行中阶段文案（如「正在识别文字…」）
void ShowTranslateResultWindow(HWND owner, const std::wstring& busyText);
// 翻译过程中更新阶段文案（如「正在翻译 (1/2)…」）
void SetTranslateResultStage(const std::wstring& busyText);
// 回填最终结果：ok=true 显示译文（「查看原文」按钮可切换原文）；ok=false 显示错误说明（bodyOrErr 为错误文本）
void SetTranslateResultOutcome(bool ok, const std::wstring& orig, const std::wstring& bodyOrErr);
// 立即展示一个错误提示（例如未配置 API Key、已有翻译任务进行中），不进入 busy 态
void ShowTranslateResultError(HWND owner, const std::wstring& errText);
bool TranslateResultWindowVisible();
void CloseTranslateResultWindow();
