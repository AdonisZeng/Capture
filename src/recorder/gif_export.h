#pragma once
// MP4 -> 动画 GIF 导出：纯系统 Media Foundation（SourceReader 解码）+ WIC（多帧 GIF 编码），
// 不依赖 ffmpeg 或任何第三方库，也不需要额外下载组件。
// 注意：GIF 无音轨，颜色由系统 WIC GIF 编码器量化为 256 色索引色（有损）。
#include <windows.h>
#include <atomic>
#include <string>

struct GifExportOptions
{
    int widthPx      = 640;  // 目标宽度：等比缩小、不放大（源宽更小时保持源宽）
    int frameDelayCs = 10;   // 每帧延迟（1/100 秒）：10=10fps，8=12.5fps，5=20fps
    int maxSeconds   = 30;   // 最长导出时长（秒），0 = 不限；到点截断仍输出合法完整 GIF
};

// UI 下拉档位与配置的统一映射（配置里存索引，取值集合见 GifFpsPresetCount）
constexpr int GifFpsPresetCount = 3;
int         GifFpsPresetDelayCs(int presetIndex);   // 0->10(10fps)，1->8(12.5fps)，2->5(20fps)
const char* GifFpsPresetLabel(int presetIndex);     // UTF-8 下拉文案（供 ComboRow 使用）

// 将 srcMp4 转为 dstGif（同名覆盖由调用方对话框确认）。
// 阻塞式调用，必须在非 UI 工作线程执行；内部自管 COM 与 MFStartup/MFShutdown 配对，
// 不读写任何全局 UI 状态。
// progressPercent / cancelRequested 可为空（不需要进度或取消时传 nullptr）。
// 返回 true：已完整写出目标文件；返回 false：cancelled=true 表示被用户取消（临时文件已清理），
// 否则 err 给出失败原因（宽字符，供 errPopup 使用）。
bool ExportMp4ToGif(const std::wstring& srcMp4, const std::wstring& dstGif,
                    const GifExportOptions& opt,
                    std::atomic<int>* progressPercent,
                    std::atomic<bool>* cancelRequested,
                    bool& cancelled, std::wstring& err);
