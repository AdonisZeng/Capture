#pragma once
// 长截屏（滚动截图）：把一屏一屏滚过去的内容拼成一张长图。
//
// 交互：用户在框选遮罩里选好区域并点「长截屏」→ 本模块接管：
//   1) 自己开一个 WGC 会话（只拍选区所在的那台显示器），主窗口保持隐藏；
//   2) 自动模式：把光标移到选区内可滚动的点上，逐次发滚轮，等画面静止后取帧，
//      与上一帧比对位移并把新增的行追加到结果图；
//   3) 若连续几次都滚不动（点不在可滚动区域 / 应用不吃模拟滚轮 / 已到底），
//      弹提示并切换到手动滚动：用户自己滚，程序只负责在画面静止后自动取帧；
//   4) 用户点「完成」结束（或滚到底自动结束）。
//
// 为什么用「显示器捕获 + 裁剪」而不是「窗口捕获」：
//   选区可以跨多个窗口，也可能只框住窗口的一部分；窗口捕获拿不到选区外的像素，
//   也无法处理选区压着两个窗口的情况。显示器捕获 + 按选区裁剪是唯一通用解。
//   进度窗口本身放在选区外，并对它调 SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE)，
//   双保险确保它不会出现在结果图里。
//
// 与既有截图链路的关系：本模块只负责「产出一张长图」，
// 保存 / 复制 / 标注等去向仍由调用方（main.cpp 的 DoShot）走原有截图管线。
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <string>
#include "screenshot/screenshot.h"

// 长截屏参数
struct LongShotOptions
{
    // settings.h 的 LongShotFill：静止区（页头/页脚/侧栏）怎么填
    int  fillMode = 0;
    // true（GUI）：建进度窗口、可切手动、可随时完成/取消
    // false（CLI）：不建窗口，自动滚到滚不动为止
    bool interactive = true;
    // 自动模式最多滚动多少次（防死循环；到底会提前结束）
    int  maxScrolls = 80;
    // 每次滚动的滚轮格数。0 = 按视口高度自动估算（推荐）：
    // 目标位移取视口高的 ~72%，滚过头时引擎会自己减半重试
    int  notches = 0;
};

// 运行长截屏（模态：interactive 时内部自建进度窗口并跑自己的消息循环，
// 返回前销毁全部资源）。
//
// device         共享的 D3D11 设备（与主程序同一个，WGC 会话用它出帧）
// firstViewport  首屏画面（= 选区在冻结帧里的那块像素），捕获首帧失败时作兜底底图
// regionScreen   选区在虚拟屏坐标系里的矩形（屏幕物理像素）
// out            拼接结果（成功时有效）
// err            失败原因（宽字符，供 errPopup / Toast 用；纯取消时为空）
//
// 返回 false = 用户取消或失败。
bool RunLongShot(HINSTANCE hinst, ID3D11Device* device, const ImageBGRA& firstViewport,
                 const RECT& regionScreen, const LongShotOptions& opts,
                 ImageBGRA& out, std::wstring& err);

// 上一次长截屏是否因为「自动滚不动」而切到了手动模式（供调用方提示用户）。
// 单线程使用（主线程），RunLongShot 每次运行前重置
bool LongShotFellBackToManual();
