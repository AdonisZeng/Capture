#pragma once
// 文字识别：Windows.Media.Ocr（系统自带、离线，无需第三方库）
// 识别在工作线程执行，主循环用 PollOcr 取结果，避免阻塞 UI。
#include <string>
#include <vector>
#include "screenshot/screenshot.h"

struct OcrOutcome
{
    bool         ok = false;   // false = 识别失败，error 为原因
    std::wstring text;         // 识别出的文字（可能为空：画面里没有可识别文字）
    std::wstring error;        // 失败原因（含语言包缺失指引）
};

// 启动识别；img 会被复制一份交给工作线程。上一次仍在识别时返回 false。
// langTag 指定 OCR 引擎语言（如 L"zh-Hans" / L"en-US" / L"ja"）；空串 = 默认中文优先、缺失退回用户语言。
bool StartOcr(const ImageBGRA& img, const std::wstring& langTag = L"");
// 识别完成后返回 true 并取走结果（每次识别只返回一次）
bool PollOcr(OcrOutcome& out);
bool OcrBusy();
// 进程退出前收尾：等待工作线程结束
void ShutdownOcr();

// 在「当前调用线程」同步阻塞执行一次 OCR（自行管理 WinRT apartment 生命周期）。
// 供翻译模块在其自己的工作线程里串行调用「OCR -> 云端翻译」，避免再嵌套开 OCR 线程。
// 成功返回 true 并写出 outText；失败返回 false 并写出中文原因 outErr。
bool OcrRecognizeBlocking(const ImageBGRA& img, const std::wstring& langTag,
                          std::wstring& outText, std::wstring& outErr);
// 返回本机已安装 OCR 语言包的语言 tag 列表（如 zh-Hans、en-US、ja 等，供设置页下拉框使用）
std::vector<std::wstring> GetInstalledOcrLanguageTags();
