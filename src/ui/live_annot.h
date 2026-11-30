#pragma once
// 录制中的实时标注层（P2）：全屏置顶分层窗口，直接把画笔/直线/矩形/椭圆/聚光灯
// 叠加在屏幕画面上。WGC 捕获的就是屏幕合成结果，因此标注会实时录进视频。
//
// 设计约束（与项目其它置顶窗口一致，改前先看 AGENTS.md）：
//   - 纯 Win32 + GDI+ 自绘，不引入 ImGui / 第三方库；
//   - 窗口属于主窗口所在线程，消息由主消息循环派发，**不自建线程、不自建消息循环**；
//   - 不抢焦点（WS_EX_NOACTIVATE + WM_MOUSEACTIVATE 返回 MA_NOACTIVATE）；
//     但标注期间必须接收鼠标（否则画不了），故本窗口是全屏**交互**窗口，
//     Esc 退出是唯一可靠的出口，顶部工具条另有「退出」按钮；
//   - 必须解绑 IMM 并吞掉 WM_IME_*（见 AGENTS.md「豆包输入法致崩的缓解」）；
//   - 逐像素 alpha 用 UpdateLayeredWindowIndirect + prcDirty 增量上传：
//     2560x1440 全屏 32bpp 约 14MB，每次鼠标移动全量上传会明显掉帧。
//
// 职责边界：本模块只负责「显示 + 画 + 命中工具条」。工具/颜色的持久化由调用方
// （settings）负责，动作经回调抛给调用方，与 OverlayBar 同一套约定。
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <functional>

// 标注工具（新值只能追加：会写进 settings.json 的 liveAnnotTool）
enum class LiveAnnotTool
{
    Pen = 0,     // 自由画笔
    Line,        // 直线
    Rect,        // 矩形框
    Ellipse,     // 椭圆框
    Spotlight,   // 聚光灯（只显示鼠标附近圆形区域，其余压暗）
    Count
};

// 用户在本层里做的动作，交给调用方处理（持久化 / 提示）
enum class LiveAnnotAction
{
    ToolChanged,   // 切换了工具或颜色：调用方应把 LiveAnnotCurrent() 存回 settings
    Clear,         // 点了「清除」
    Exit,          // 点了「退出」或按了 Esc：调用方应调 LiveAnnotHide()
};

struct LiveAnnotState
{
    LiveAnnotTool tool        = LiveAnnotTool::Pen;
    int           color       = 0;   // 调色板索引 0..7（与标注编辑器同源）
    int           strokeCount = 0;   // 当前笔画数（>0 时「清除」才可用）
};

// 创建（幂等：已创建只更新回调）。hinst 可为 nullptr。
void LiveAnnotInit(HINSTANCE hinst, std::function<void(LiveAnnotAction)> onAction);
bool LiveAnnotVisible();
// 显示标注层（tool/color 为上次持久化的样式）。已显示时只更新样式。
void LiveAnnotShow(LiveAnnotTool tool, int colorIndex);
// 隐藏并清空全部笔画（退出标注模式）
void LiveAnnotHide();
void LiveAnnotClear();
// 切换显示状态，返回切换后的可见性（热键用）
bool LiveAnnotToggle(LiveAnnotTool tool, int colorIndex);
LiveAnnotState LiveAnnotCurrent();
// 销毁（退出程序时）
void LiveAnnotShutdown();
