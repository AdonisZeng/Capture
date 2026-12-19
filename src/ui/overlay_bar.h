#pragma once
// 录制中的悬浮控制条：无边框、置顶、不抢焦点的半透明小横条
//
// 设计约束（与项目其它置顶窗口一致，改前请先看 AGENTS.md）：
//   - 纯 Win32 GDI 自绘，不引入 ImGui / GDI+ / 第三方库；
//   - 窗口属于已有主窗口所在线程，消息由主消息循环派发，**不自建线程、不自建消息循环**；
//   - 不抢焦点（WS_EX_NOACTIVATE + WM_MOUSEACTIVATE 返回 MA_NOACTIVATE），
//     不进任务栏（WS_EX_TOOLWINDOW），点击按钮后焦点仍在原来的程序上；
//   - 必须排除出屏幕捕获（WDA_EXCLUDEFROMCAPTURE）：屏幕上看得到，但不能被
//     WGC 录进视频，否则控制条会出现在成片里；
//   - 必须解绑 IMM 并吞掉 WM_IME_*：本窗口不输入文字，而第三方输入法在陌生窗口
//     取焦点时有 TSF 侧崩溃记录（见 AGENTS.md「豆包输入法致崩的缓解」）。
//
// 职责边界：本模块**只负责显示与命中**，不持有任何业务状态。
// 用户点按钮时通过回调把 OverlayAction 抛给调用方，由调用方改录制状态；
// 调用方再把新的 OverlayState 喂回来。因此不存在两处状态互相打架的问题。
//
// 典型用法（录制状态机里）：
//   OverlayBarInit(hinst, [](OverlayAction a) { /* 转发成 UI 动作请求 */ });
//   每帧：OverlayBarShow(s);        // 内容没变时内部不会重绘
//   结束时：OverlayBarHide();
//   退出时：OverlayBarShutdown();
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <functional>

enum class OverlayAction
{
    Pause,        // 用户点「暂停」
    Resume,       // 用户点「继续」
    Stop,         // 用户点「停止」
    ToggleMicMute // 用户点「麦克风」（切换静音）
};

struct OverlayState
{
    bool      paused        = false;  // 已暂停
    bool      saving        = false;  // 正在保存（此时隐藏按钮交互，只显示「正在保存…」）
    long long elapsedSec    = 0;      // 已录制时长（秒，已扣除暂停段）
    bool      micAvailable  = false;  // 本次录制是否有麦克风轨（false 时麦克风按钮置灰不可点）
    bool      micMuted      = false;  // 当前是否静音
};

// 创建（幂等：已创建则只更新回调）。hinst 可为 nullptr（回退 GetModuleHandleW）。
void OverlayBarInit(HINSTANCE hinst, std::function<void(OverlayAction)> onAction);
// 显示并更新内容；内容未变化时不要重绘。窗口未创建时先创建。
void OverlayBarShow(const OverlayState& s);
// 隐藏（录制结束/保存完成）
void OverlayBarHide();
// 销毁（退出程序时）
void OverlayBarShutdown();
