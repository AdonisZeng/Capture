#pragma once
// 区域截屏快捷操作栏的内嵌 PNG 图标：从 exe RCDATA 资源经 WIC 解码一次并缓存 alpha，
// 绘制时以指定前景色（COLORREF）做抗锯齿 alpha 混合到 32bpp BGRA DIB。
// 图标素材全部由 tools/prepare_bar_icons.py 处理为「纯白 + 干净 alpha」，故染色只需乘 tint。
#include <stdint.h>
#include <windows.h>

namespace BarIcons
{

enum Id
{
    Copy = 0,
    Save,
    SaveAs,
    Mosaic,
    Annotate,
    Ocr,
    Translate,
    Share,
    Pin,
    LongShot,
    Close,
    WeChat,
    QQ,
    Count
};

// 幂等加载全部内嵌图标（仅主线程调用，内部自管 COM）
void EnsureLoaded();

// 某张图标是否成功从资源解码
bool IsAvailable(Id id);

// 将图标画到 32bpp BGRA 目标像素缓冲（top-down、连续 stride 字节/行）。
// (x, y, w, h) 为目标矩形，tint 为不透明度正常的前景色（如浅灰白 / 纯白）。
// 超出目标边界的部分自动裁剪；图标未成功加载时不画（调用方负责文字兜底）。
void Draw(uint8_t* dst, int dstW, int dstH, int dstStride,
          Id id, int x, int y, int w, int h, COLORREF tint);

}   // namespace BarIcons
