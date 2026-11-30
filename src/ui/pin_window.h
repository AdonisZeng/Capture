#pragma once
// 贴图置顶窗口：把一张截图变成无边框、置顶、可拖动的小窗浮在桌面上
//
// 交互（与主流截图工具的「贴图 / Pin」一致）：
//   拖动窗口任意位置 -> 移动
//   滚轮             -> 以光标为中心缩放（25% ~ 400%）
//   双击 / 右键 / Esc -> 关闭该贴图
//   可同时存在多个贴图，新贴图相对上一个偏移 24px 摆开
//
// 实现要点：
//   - 每张图一份 DIB（CreateDIBSection），WM_PAINT 时 StretchBlt 到窗口，
//     缩放不需要额外的图像副本；
//   - 窗口是 WS_EX_TOPMOST | WS_EX_TOOLWINDOW（不进任务栏），但**保留激活能力**：
//     否则收不到 Esc。激活只发生在用户点它的时候，不会主动抢焦点；
//   - 与项目其它置顶窗口一致，解绑 IMM 并吞掉 WM_IME_*：本窗口不输入文字，
//     而输入法在陌生窗口取焦点时有崩溃记录（见 AGENTS.md）。
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "screenshot/screenshot.h"

// 用一张截图创建贴图窗口（img 会被拷贝一份，调用方随后可释放）。
// 返回 false = 创建失败（原因已写日志）。
bool CreatePinWindow(HINSTANCE hinst, const ImageBGRA& img);

// 关闭并销毁全部贴图窗口（程序退出前调用）
void CloseAllPinWindows();

// 当前是否还有贴图窗口（用于退出确认/调试日志，可为空实现）
int PinWindowCount();
