#pragma once
// 截图翻译：云端翻译 API 客户端（智谱 GLM / 百度 / 小牛 / 自定义 OpenAI 兼容接口）。
// - 网络与分段请求都在独立工作线程执行，主循环通过 PollTranslate 非阻塞取结果；
// - API Key 不落明文：settings.json 只存 DPAPI 密文 Base64，解密与组包在工作线程开始时完成；
// - 长文本按换行优先分段、按服务商限制串行限速请求，限流时最多退避重试一次。
#include <string>
#include <vector>
#include "settings/settings.h"
#include "screenshot/screenshot.h"

struct TranslateOutcome
{
    bool         ok = false;          // true = 翻译成功；false = 失败，error 为中文原因
    bool         wasTest = false;     // true = 来自设置页「测试翻译」按钮（不弹截图翻译结果窗）
    std::wstring text;                // 译文（失败为空）
    std::wstring originalText;        // OCR 原文（测试请求时为空）
    std::wstring error;               // 失败原因（UTF-16 中文说明）
    int          charsUsed = 0;       // 本次送翻的源文本字符数（成功时供主线程累计本地月度用量）
};

// 前置校验配置是否已填齐必填项（不联网）；不满足时 outErr 返回具体缺什么。
// UI 点「测试翻译」与后台任务开始前都会先调它，让缺 Key/APPID 的用户立刻看到原因。
bool ValidateTranslateConfig(const Settings& cfg, std::wstring& outErr);

// 启动「OCR + 翻译」（截图入口）。cfg 在调用线程同步快照（含解密 Key），img 复制到工作线程。
// 上一次仍在进行时返回 false。
bool StartTranslate(const ImageBGRA& img, const Settings& cfg);

// 启动「测试翻译」（设置页按钮入口）：不跑 OCR，直接翻译固定测试短句。
bool StartTranslateTest(const Settings& cfg);

// 主循环每帧非阻塞轮询：完成后取走结果并返回 true（只返回一次）。
bool PollTranslate(TranslateOutcome& out);
bool TranslateBusy();

// 查询进行中进度（主线程读取，用于刷新结果窗提示）：
// stage: 0=无任务/已结束，1=OCR 识别中，2=云端翻译中；chunkCur/chunkTotal 为分段进度（0 表示单段或未分段）。
void GetTranslateProgress(int& stage, int& chunkCur, int& chunkTotal);

// 退出前收尾：通知工作线程停止后续分段并 join。
void ShutdownTranslate();

// ---- 纯函数辅助（供 UI 与黑盒测试直接复用）----
std::wstring TranslateTargetLangName(const std::wstring& tag);  // zh-Hans->简体中文 等
int  TranslateChunkMaxChars(int provider, bool baiduAdvanced);
int  TranslateMinIntervalMs(int provider, bool baiduAdvanced);
// 按 maxChars 切分长文本（优先按换行分段，单行超长按 UTF-16 安全边界硬切，绝不拆断代理对）
std::vector<std::wstring> SplitTranslateChunks(const std::wstring& text, int maxChars);
