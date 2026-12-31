#include "bar_icons.h"
#include "core/resource.h"
#include "core/util.h"
#include "core/log.h"

#include <wincodec.h>
#include <wrl/client.h>
#include <shlwapi.h>

#include <vector>

namespace BarIcons
{
namespace
{

using Microsoft::WRL::ComPtr;

struct IconAlpha
{
    int w = 0, h = 0;
    std::vector<uint8_t> a;
    bool ok = false;
};

IconAlpha g_icons[(int)Id::Count] = {};
bool      g_triedLoad = false;

int ResIdFor(Id id)
{
    switch (id)
    {
    case Id::Copy:      return IDR_BAR_COPY;
    case Id::Save:      return IDR_BAR_SAVE;
    case Id::SaveAs:    return IDR_BAR_SAVE_AS;
    case Id::Mosaic:    return IDR_BAR_MOSAIC;
    case Id::Annotate:  return IDR_BAR_ANNOTATE;
    case Id::Ocr:       return IDR_BAR_OCR;
    case Id::Translate: return IDR_BAR_TRANSLATE;
    case Id::Share:     return IDR_BAR_SHARE;
    case Id::Pin:       return IDR_BAR_PIN;
    case Id::LongShot:  return IDR_BAR_LONGSHOT;
    case Id::Close:     return IDR_BAR_CLOSE;
    case Id::WeChat:    return IDR_BAR_WECHAT;
    case Id::QQ:        return IDR_BAR_QQ;
    default:            return 0;
    }
}

bool DecodeResourceAlpha(Id id, IconAlpha& out)
{
    const int resId = ResIdFor(id);
    if (resId == 0)
        return false;

    HMODULE hMod = GetModuleHandleW(nullptr);
    // 10 = RT_RCDATA；用 MAKEINTRESOURCEW(10) 避免未定义 UNICODE 宏时 RT_RCDATA 为窄串
    HRSRC hRes = FindResourceW(hMod, MAKEINTRESOURCEW(resId), MAKEINTRESOURCEW(10));
    if (!hRes)
    {
        LOG_WARN(L"操作栏图标: 找不到资源 ID=%d", resId);
        return false;
    }
    const DWORD size = SizeofResource(hMod, hRes);
    HGLOBAL hMem = LoadResource(hMod, hRes);
    const void* ptr = hMem ? LockResource(hMem) : nullptr;
    if (!ptr || size == 0)
        return false;

    IStream* rawStream = SHCreateMemStream(static_cast<const BYTE*>(ptr), size);
    if (!rawStream)
        return false;

    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> conv;

    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(factory.GetAddressOf()));
    if (SUCCEEDED(hr))
        hr = factory->CreateDecoderFromStream(rawStream, nullptr, WICDecodeMetadataCacheOnLoad,
                                              decoder.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = decoder->GetFrame(0, frame.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = factory->CreateFormatConverter(conv.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA,
                              WICBitmapDitherTypeNone, nullptr, 0.0f,
                              WICBitmapPaletteTypeCustom);
    UINT w = 0, h = 0;
    if (SUCCEEDED(hr))
        hr = conv->GetSize(&w, &h);
    if (FAILED(hr) || w == 0 || h == 0 || w > 512 || h > 512)
    {
        rawStream->Release();
        LOG_WARN(L"操作栏图标: WIC 解码失败 ID=%d hr=0x%08lX", resId, hr);
        return false;
    }

    std::vector<uint8_t> bgra((size_t)w * h * 4, 0);
    hr = conv->CopyPixels(nullptr, w * 4, (UINT)bgra.size(), bgra.data());
    rawStream->Release();
    if (FAILED(hr))
        return false;

    out.w = (int)w;
    out.h = (int)h;
    out.a.resize((size_t)w * h);
    for (size_t i = 0; i < out.a.size(); ++i)
        out.a[i] = bgra[i * 4 + 3];
    out.ok = true;
    return true;
}

float SampleBilinear(const IconAlpha& ic, float fx, float fy)
{
    if (fx < 0.0f) fx = 0.0f;
    if (fy < 0.0f) fy = 0.0f;
    const float maxX = (float)(ic.w - 1);
    const float maxY = (float)(ic.h - 1);
    if (fx > maxX) fx = maxX;
    if (fy > maxY) fy = maxY;

    const int x0 = (int)fx, y0 = (int)fy;
    const int x1 = (x0 + 1 < ic.w) ? (x0 + 1) : x0;
    const int y1 = (y0 + 1 < ic.h) ? (y0 + 1) : y0;
    const float tx = fx - x0, ty = fy - y0;

    const float a00 = ic.a[(size_t)y0 * ic.w + x0];
    const float a10 = ic.a[(size_t)y0 * ic.w + x1];
    const float a01 = ic.a[(size_t)y1 * ic.w + x0];
    const float a11 = ic.a[(size_t)y1 * ic.w + x1];

    const float top = a00 + (a10 - a00) * tx;
    const float bot = a01 + (a11 - a01) * tx;
    return top + (bot - top) * ty;
}

}   // namespace

void EnsureLoaded()
{
    if (g_triedLoad)
        return;
    g_triedLoad = true;

    ComScope com;
    int loaded = 0;
    for (int i = 0; i < (int)Id::Count; ++i)
    {
        if (DecodeResourceAlpha((Id)i, g_icons[i]))
            ++loaded;
    }
    LOG_INFO(L"操作栏图标: 已从 exe 资源加载 %d/%d 个", loaded, (int)Id::Count);
}

bool IsAvailable(Id id)
{
    const int idx = (int)id;
    if (idx < 0 || idx >= (int)Id::Count)
        return false;
    if (!g_triedLoad)
        EnsureLoaded();
    return g_icons[idx].ok;
}

void Draw(uint8_t* dst, int dstW, int dstH, int dstStride,
          Id id, int x, int y, int w, int h, COLORREF tint)
{
    if (!dst || w <= 0 || h <= 0 || dstW <= 0 || dstH <= 0 || dstStride < dstW * 4)
        return;
    if (!IsAvailable(id))
        return;

    const IconAlpha& ic = g_icons[(int)id];
    // 目标矩形裁剪到 DIB 范围内
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = (x + w > dstW) ? dstW : (x + w);
    int y1 = (y + h > dstH) ? dstH : (y + h);
    if (x1 <= x0 || y1 <= y0)
        return;

    const int tr = GetRValue(tint);
    const int tg = GetGValue(tint);
    const int tb = GetBValue(tint);

    const float fw = (float)ic.w / (float)w;    // 源像素覆盖宽度
    const float fh = (float)ic.h / (float)h;
    // 2x2 足迹超采样：在 64->32（100% DPI）以及 64->48（150% DPI）等非整数倍下都能
    // 既保留细线亮度又抗锯齿，不会出现单点采样漏线变细的问题
    static const float off[2] = { 0.25f, 0.75f };

    for (int py = y0; py < y1; ++py)
    {
        uint8_t* row = dst + (size_t)py * dstStride;
        const float srcTop = (py - y) * fh;
        for (int px = x0; px < x1; ++px)
        {
            const float srcLeft = (px - x) * fw;
            float acc = 0.0f;
            for (int sy = 0; sy < 2; ++sy)
                for (int sx = 0; sx < 2; ++sx)
                    acc += SampleBilinear(ic, srcLeft + fw * off[sx], srcTop + fh * off[sy]);
            const int a = (int)(acc * 0.25f + 0.5f);
            if (a <= 0)
                continue;

            uint8_t* p = row + (size_t)px * 4;
            const int inv = 255 - a;
            p[0] = (uint8_t)((tb * a + p[0] * inv + 127) / 255);   // B
            p[1] = (uint8_t)((tg * a + p[1] * inv + 127) / 255);   // G
            p[2] = (uint8_t)((tr * a + p[2] * inv + 127) / 255);   // R
            p[3] = 255;   // ULW_OPAQUE 忽略目标 alpha，保持不透明
        }
    }
}

}   // namespace BarIcons
