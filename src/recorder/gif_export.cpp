#include "recorder/gif_export.h"
#include "core/util.h"   // ComScope / EnsureDir / SplitPath
#include "core/log.h"
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <wincodec.h>
#include <wincodecsdk.h>
#include <shlwapi.h>
#include <wrl/client.h>
#include <vector>
#include <algorithm>

using Microsoft::WRL::ComPtr;

namespace
{

// MFStartup/MFShutdown 计数配对：声明在所有局部 ComPtr 之前（后声明的先析构），
// 保证所有 MF 对象在 MFShutdown 之前 Release，避免在已关闭的 MF 运行库里析构 COM 对象
struct MfScope
{
    bool ok = false;
    MfScope() { ok = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET)); }
    ~MfScope() { if (ok) MFShutdown(); }
};

int GifDelayCsForPreset(int idx)
{
    // 只选延迟能整除 10ms 的档位：10fps=10cs、12.5fps=8cs、20fps=5cs，
    // 每帧延迟严格恒定，不会出现 15fps 那种 6/7cs 交替的节奏抖动
    static const int kDelays[3] = { 10, 8, 5 };
    return kDelays[(idx >= 0 && idx < 3) ? idx : 0];
}

PROPVARIANT MakeU16(USHORT v)
{
    PROPVARIANT pv{};
    pv.vt = VT_UI2;
    pv.uiVal = v;
    return pv;
}

PROPVARIANT MakeU1(BYTE v)
{
    PROPVARIANT pv{};
    pv.vt = VT_UI1;
    pv.bVal = v;
    return pv;
}

PROPVARIANT MakeBytes(const void* p, ULONG n)
{
    PROPVARIANT pv{};
    pv.vt = VT_UI1 | VT_VECTOR;
    pv.caub.pElems = const_cast<BYTE*>(static_cast<const BYTE*>(p));
    pv.caub.cElems = n;
    return pv;
}

// 给 encoder 写 NETSCAPE2.0 无限循环应用扩展。
// 实测（GIF89a 字节级验证）：
//   编码器本身 QI 可得 IWICMetadataBlockWriter；APE writer 不支持 QI 成 QueryWriter，
//   须用 IWICMetadataWriter::SetValue(nullptr, &name, &val)；
//   Application 只收 VT_UI1|VT_VECTOR 的 11 字节 "NETSCAPE2.0"（VT_LPWSTR 报 E_INVALIDARG）；
//   Data 须带子块长度字节（4 字节 {0x03, 0x01, loopLo, loopHi}），最终落盘字节恰为
//   21 FF 0B "NETSCAPE2.0" 03 01 00 00 00。
bool WriteLoopExtension(IWICBitmapEncoder* enc, IWICComponentFactory* comp,
                        ComPtr<IWICMetadataBlockWriter>& outKeepBlock,
                        ComPtr<IWICMetadataWriter>& outKeepWriter)
{
    ComPtr<IWICMetadataBlockWriter> encBlock;
    HRESULT hr = enc->QueryInterface(IID_PPV_ARGS(encBlock.GetAddressOf()));
    if (FAILED(hr))
        return false;

    ComPtr<IWICMetadataWriter> ape;
    hr = comp->CreateMetadataWriter(GUID_MetadataFormatAPE, nullptr,
                                    WICMetadataCreationDefault, ape.GetAddressOf());
    if (FAILED(hr) || !ape)
        return false;

    static const char kAppId[] = "NETSCAPE2.0";   // 11 字节
    static const BYTE kLoopData[] = { 0x03, 0x01, 0x00, 0x00 };   // loop=0 表示无限循环
    PROPVARIANT nameApp{};
    nameApp.vt = VT_LPWSTR;
    nameApp.pwszVal = const_cast<LPWSTR>(L"Application");
    PROPVARIANT nameData{};
    nameData.vt = VT_LPWSTR;
    nameData.pwszVal = const_cast<LPWSTR>(L"Data");

    PROPVARIANT vApp = MakeBytes(kAppId, 11);
    PROPVARIANT vData = MakeBytes(kLoopData, 4);
    hr = ape->SetValue(nullptr, &nameApp, &vApp);
    if (SUCCEEDED(hr))
        hr = ape->SetValue(nullptr, &nameData, &vData);
    if (SUCCEEDED(hr))
        hr = encBlock->AddWriter(ape.Get());
    if (SUCCEEDED(hr))
    {
        outKeepBlock = encBlock;
        outKeepWriter = ape;
    }
    return SUCCEEDED(hr);
}

// CPU 面积平均（box filter）缩放 BGRA：不依赖 IWICBitmapScaler（实测它与 FormatConverter
// 串联时尺寸/调色板会出现不一致）。源已经是目标尺寸时直接逐行拷贝。
// srcRowOffset(y) 由调用方给出第 y 行（顶行起算）的字节偏移，兼容正/负 stride。
void ScaleBgra(const BYTE* srcBase, long srcStride, UINT srcW, UINT srcH,
               UINT outW, UINT outH, std::vector<BYTE>& outBuf)
{
    outBuf.resize((size_t)outW * outH * 4);

    if (srcW == outW && srcH == outH)
    {
        for (UINT y = 0; y < outH; ++y)
        {
            const BYTE* s = srcBase + (long long)y * srcStride;
            BYTE* d = outBuf.data() + (size_t)y * outW * 4;
            memcpy(d, s, (size_t)outW * 4);
            // MF RGB32 的第 4 字节是保留位（常为 0），不保证是不透明 Alpha；
            // WIC 对 32bppBGRA 非预乘位图会按 Alpha 处理透明度，必须显式补成 255！
            for (UINT x = 0; x < outW; ++x)
                d[x * 4 + 3] = 255;
        }
        return;
    }

    // 预先算好每一行/列的源像素区间边界，内层循环零除法
    std::vector<UINT> yBeg(outH + 1), xBeg(outW + 1);
    for (UINT oy = 0; oy <= outH; ++oy)
    {
        UINT y0 = (UINT)((unsigned long long)oy * srcH / outH);
        yBeg[oy] = y0;
    }
    yBeg[outH] = srcH;
    for (UINT ox = 0; ox <= outW; ++ox)
        xBeg[ox] = (UINT)((unsigned long long)ox * srcW / outW);
    xBeg[outW] = srcW;

    for (UINT oy = 0; oy < outH; ++oy)
    {
        UINT y0 = yBeg[oy], y1 = yBeg[oy + 1];
        if (y1 <= y0) y1 = y0 + 1;
        if (y1 > srcH) y1 = srcH;
        BYTE* dstRow = outBuf.data() + (size_t)oy * outW * 4;
        for (UINT ox = 0; ox < outW; ++ox)
        {
            UINT x0 = xBeg[ox], x1 = xBeg[ox + 1];
            if (x1 <= x0) x1 = x0 + 1;
            UINT cnt = (y1 - y0) * (x1 - x0);
            UINT sumB = 0, sumG = 0, sumR = 0;
            for (UINT yy = y0; yy < y1; ++yy)
            {
                const BYTE* s = srcBase + (long long)yy * srcStride + (size_t)x0 * 4;
                for (UINT xx = x0; xx < x1; ++xx, s += 4)
                {
                    sumB += s[0];
                    sumG += s[1];
                    sumR += s[2];
                }
            }
            BYTE* d = dstRow + (size_t)ox * 4;
            d[0] = (BYTE)(sumB / cnt);
            d[1] = (BYTE)(sumG / cnt);
            d[2] = (BYTE)(sumR / cnt);
            d[3] = 255;
        }
    }
}

// 读取解码后的逻辑显示尺寸（不含 H.264 宏块 16 对齐的底部填充行）。
// 解码器缓冲高度可能是 16 的倍数（如 360 -> 368），显示区域写在 MF_MT_MINIMUM_DISPLAY_APERTURE
// 里（实测 offset=(0,0)、size=640x360，填充垃圾行排在第 360..367 行）；无该属性时退回 MF_MT_FRAME_SIZE。
bool GetDisplaySize(IMFSourceReader* reader, UINT& dispW, UINT& dispH)
{
    const DWORD videoStream = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;
    ComPtr<IMFMediaType> t;
    if (FAILED(reader->GetCurrentMediaType(videoStream, t.GetAddressOf())) || !t)
        return false;
    UINT32 w = 0, h = 0;
    MFGetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, &w, &h);

    MFVideoArea va{};
    UINT32 blobSize = sizeof(va);
    if (SUCCEEDED(t->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&va, sizeof(va), &blobSize)))
    {
        if (va.OffsetX.value == 0 && va.OffsetY.value == 0 &&
            va.Area.cx > 0 && va.Area.cy > 0 &&
            (UINT)va.Area.cx <= w && (UINT)va.Area.cy <= h)
        {
            w = (UINT)va.Area.cx;
            h = (UINT)va.Area.cy;
        }
    }
    if (w == 0 || h == 0)
        return false;
    dispW = w;
    dispH = h;
    return true;
}

// 从 SourceReader 读出一个解码样本并转成 outW×outH 的正立 BGRA。
// 返回值：1=读到一帧，0=到达文件尾（EOF），-1=出错（errHr 填原因）。
// 方向与填充行说明（已用 640x360 顶红底蓝测试视频逐行打印验证）：
//   正 defaultStride 下 RGB32 为 bottom-up 布局：前 dispH 行是有效画面（p 指向画面最底行，
//   第 dispH-1 行是画面最顶行），多出的对齐填充行排在高地址尾部（第 dispH..bufH-1 行），
//   因此从 (dispH-1) 行起以负步长向上行号递减地读，既能正立还原又绝不会读到垃圾填充行。
struct FrameGeometry
{
    bool  ready = false;          // 首个解码样本到达后才锁定真实显示尺寸/stride
    UINT  dispW = 0, dispH = 0;   // 逻辑显示宽高（已扣除宏块对齐填充行）
    LONG  stride = 0;             // 解码缓冲的 DEFAULT_STRIDE（正为 bottom-up）
    UINT  outW = 0, outH = 0;     // 等比缩小后的目标宽高
};

int ReadNextScaledFrame(IMFSourceReader* reader, int maxOutWidth, FrameGeometry& geo,
                        std::vector<BYTE>& outBuf, long long& tsOut, HRESULT& errHr)
{
    const DWORD videoStream = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;
    for (int emptyTries = 0; emptyTries < 100; ++emptyTries)
    {
        DWORD flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        errHr = reader->ReadSample(videoStream, 0, nullptr, &flags, &ts, sample.GetAddressOf());
        if (FAILED(errHr))
        {
            LOG_ERR(L"GIF 导出: ReadSample 失败 hr=0x%08lX flags=0x%X", (unsigned long)errHr, flags);
            return -1;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM)
            return 0;
        // STREAMTICK 等无样本事件：无新画面，直接跳过读下一帧；时间网格会用上一帧补齐空白段
        if (!sample)
            continue;

        if (geo.ready && (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED))
        {
            UINT nw = 0, nh = 0;
            if (GetDisplaySize(reader, nw, nh) && (nw != geo.dispW || nh != geo.dispH))
            {
                LOG_ERR(L"GIF 导出: 录制分辨率中途变化(%ux%u -> %ux%u)，无法导出单一尺寸 GIF",
                        geo.dispW, geo.dispH, nw, nh);
                errHr = MF_E_INVALIDMEDIATYPE;
                return -1;
            }
        }

        ComPtr<IMFMediaBuffer> contig;
        HRESULT hr = sample->ConvertToContiguousBuffer(contig.GetAddressOf());
        if (FAILED(hr) || !contig)
        {
            errHr = FAILED(hr) ? hr : E_FAIL;
            return -1;
        }
        BYTE* p = nullptr;
        DWORD maxLen = 0, curLen = 0;
        hr = contig->Lock(&p, &maxLen, &curLen);
        if (FAILED(hr) || !p)
        {
            contig->Unlock();
            errHr = FAILED(hr) ? hr : E_FAIL;
            return -1;
        }

        if (!geo.ready)
        {
            UINT dw = 0, dh = 0;
            if (!GetDisplaySize(reader, dw, dh))
            {
                contig->Unlock();
                errHr = E_FAIL;
                return -1;
            }
            LONG st = (LONG)(dw * 4);
            ComPtr<IMFMediaType> curT;
            UINT32 stU = 0;
            if (SUCCEEDED(reader->GetCurrentMediaType(videoStream, curT.GetAddressOf())) && curT &&
                SUCCEEDED(curT->GetUINT32(MF_MT_DEFAULT_STRIDE, &stU)) && stU != 0)
                st = (LONG)stU;
            geo.dispW = dw;
            geo.dispH = dh;
            geo.stride = st;
            UINT ow = (maxOutWidth > 0) ? (UINT)maxOutWidth : dw;
            if (ow > dw) ow = dw;
            if (ow < 16) ow = 16;
            UINT oh = (UINT)(((unsigned long long)dh * ow + dw / 2) / dw);
            if (oh < 16) oh = 16;
            geo.outW = ow;
            geo.outH = oh;
            geo.ready = true;
            LOG_INFO(L"GIF 导出: 解码画面已锁定 显示=%ux%u 目标=%ux%u stride=%ld",
                     geo.dispW, geo.dispH, geo.outW, geo.outH, geo.stride);
        }

        const UINT dispW = geo.dispW, dispH = geo.dispH;
        const UINT outW = geo.outW, outH = geo.outH;
        const LONG defaultStride = geo.stride;
        long absStride = (defaultStride != 0)
            ? (defaultStride > 0 ? defaultStride : -defaultStride)
            : (long)(dispW * 4);
        // 边界检查：必须容纳得下前 dispH 行且每行有 dispW*4 字节，否则视为异常缓冲拒绝读取
        const ULONGLONG needBytes = (ULONGLONG)(dispH - 1) * (ULONGLONG)absStride
                                  + (ULONGLONG)dispW * 4ULL;
        if ((ULONGLONG)curLen < needBytes)
        {
            LOG_ERR(L"GIF 导出: 样本缓冲过小 curLen=%u < need=%llu", curLen, (unsigned long long)needBytes);
            contig->Unlock();
            errHr = MF_E_BUFFERTOOSMALL;
            return -1;
        }

        const BYTE* topRow = nullptr;
        long step = 0;
        if (defaultStride >= 0)
        {
            topRow = p + (size_t)(dispH - 1) * (size_t)absStride;
            step = -absStride;   // 向下走一行，地址减一个 stride（回到 p 即画面最底行）
        }
        else
        {
            topRow = p;
            step = absStride;
        }
        ScaleBgra(topRow, step, dispW, dispH, outW, outH, outBuf);
        contig->Unlock();
        tsOut = ts;
        return 1;
    }
    errHr = MF_E_UNEXPECTED;
    return -1;
}

// 把一张目标尺寸的 32bpp BGRA 图直接交给 WIC GIF 编码器量化并写入一帧。
// 与项目 screenshot.cpp SaveImage 的 GIF 路径一致（WIC GIF 编码器内置 median-cut 256 色量化），
// 避免外部 FormatConverter(8bpp) 与编码器 SetPalette 组合导致的索引错位（已实测踩坑）。
// 延迟与 Disposal 用 frame->GetMetadataQueryWriter() 写（不用易出问题的 IPropertyBag2）。
bool WriteGifFrame(ComPtr<IWICImagingFactory2>& factory, ComPtr<IWICBitmapEncoder>& enc,
                   const std::vector<BYTE>& bgra, UINT w, UINT h,
                   USHORT delayCs, std::wstring& err)
{
    ComPtr<IWICBitmap> bmp;
    HRESULT hr = factory->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppBGRA,
                                                 w * 4, (UINT)bgra.size(),
                                                 const_cast<BYTE*>(bgra.data()),
                                                 bmp.GetAddressOf());
    if (FAILED(hr) || !bmp)
    {
        err = L"创建帧位图失败";
        return false;
    }

    ComPtr<IWICBitmapFrameEncode> frame;
    hr = enc->CreateNewFrame(frame.GetAddressOf(), nullptr);
    if (SUCCEEDED(hr))
        hr = frame->Initialize(nullptr);
    if (SUCCEEDED(hr))
        hr = frame->SetSize(w, h);
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    if (SUCCEEDED(hr))
        hr = frame->SetPixelFormat(&pf);

    if (SUCCEEDED(hr))
    {
        ComPtr<IWICMetadataQueryWriter> fq;
        hr = frame->GetMetadataQueryWriter(fq.GetAddressOf());
        if (SUCCEEDED(hr) && fq)
        {
            // delayCs 钳制到 >= 2cs：部分浏览器会把 <20ms 的帧延迟强制改成 100ms（慢放陷阱）
            const USHORT safeDelay = (delayCs < 2) ? 2 : delayCs;
            PROPVARIANT d = MakeU16(safeDelay);
            PROPVARIANT disp = MakeU1(1);   // Disposal=1（Do Not Dispose）：全帧覆盖，无需清屏
            HRESULT hrDelay = fq->SetMetadataByName(L"/grctlext/Delay", &d);
            HRESULT hrDisp = fq->SetMetadataByName(L"/grctlext/Disposal", &disp);
            if (FAILED(hrDelay) || FAILED(hrDisp))
            {
                LOG_WARN(L"GIF 写入帧元数据失败: Delay hr=0x%08lX, Disposal hr=0x%08lX",
                         (unsigned long)hrDelay, (unsigned long)hrDisp);
                err = L"写入帧延迟元数据失败";
                return false;
            }
        }
        else
        {
            err = L"无法访问帧元数据写入器";
            return false;
        }
    }

    if (SUCCEEDED(hr))
        hr = frame->WriteSource(bmp.Get(), nullptr);
    if (SUCCEEDED(hr))
        hr = frame->Commit();
    if (FAILED(hr))
    {
        LOG_ERR(L"GIF 编码帧失败(hr=0x%08lX)", (unsigned long)hr);
        err = L"GIF 帧编码失败";
        return false;
    }
    return true;
}

// 原子写出：内存流 -> 同目录 .tmp -> MoveFileEx 替换目标（复用截图保存的安全模式）
bool FlushStreamToFileAtomically(IStream* stream, const std::wstring& dstPath, std::wstring& err)
{
    STATSTG st{};
    if (FAILED(stream->Stat(&st, STATFLAG_NONAME)))
    {
        err = L"读取编码输出流失败";
        return false;
    }
    const ULONGLONG total = (ULONGLONG)st.cbSize.QuadPart;
    if (total == 0 || total > 1024ULL * 1024 * 1024)
    {
        err = L"GIF 编码结果为空或体积异常过大";
        return false;
    }

    LARGE_INTEGER zero{};
    if (FAILED(stream->Seek(zero, STREAM_SEEK_SET, nullptr)))
    {
        err = L"定位编码输出流失败";
        return false;
    }

    std::wstring dir, file;
    SplitPath(dstPath, dir, file);
    if (!EnsureDir(dir))
    {
        err = L"无法创建 GIF 输出目录：" + dir;
        return false;
    }

    const std::wstring tmpPath = dstPath + L".tmp";
    DeleteFileW(tmpPath.c_str());
    HANDLE hf = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE)
    {
        err = L"无法创建临时文件：" + tmpPath;
        LOG_ERR(L"GIF 临时文件创建失败(0x%08lX): %s", GetLastError(), tmpPath.c_str());
        return false;
    }

    std::vector<BYTE> buf(64 * 1024);
    ULONGLONG writtenTotal = 0;
    bool writeOk = true;
    while (writtenTotal < total)
    {
        ULONG toRead = (ULONG)std::min<ULONGLONG>((ULONGLONG)buf.size(), total - writtenTotal);
        ULONG got = 0;
        HRESULT hr = stream->Read(buf.data(), toRead, &got);
        if (FAILED(hr) || got == 0)
        {
            writeOk = false;
            break;
        }
        DWORD written = 0;
        if (!WriteFile(hf, buf.data(), got, &written, nullptr) || written != got)
        {
            writeOk = false;
            break;
        }
        writtenTotal += written;
    }
    CloseHandle(hf);

    if (!writeOk)
    {
        DeleteFileW(tmpPath.c_str());
        err = L"写入 GIF 文件失败（磁盘空间不足或权限不足）";
        return false;
    }
    if (!MoveFileExW(tmpPath.c_str(), dstPath.c_str(), MOVEFILE_REPLACE_EXISTING))
    {
        LOG_ERR(L"GIF 替换目标文件失败(0x%08lX): %s", GetLastError(), dstPath.c_str());
        DeleteFileW(tmpPath.c_str());
        err = L"保存 GIF 目标文件失败（文件可能被占用）";
        return false;
    }
    return true;
}

}   // namespace

int GifFpsPresetDelayCs(int presetIndex)
{
    return GifDelayCsForPreset(presetIndex);
}

const char* GifFpsPresetLabel(int presetIndex)
{
    switch (presetIndex)
    {
    case 0:  return "10 fps（推荐，体积小）";
    case 1:  return "12.5 fps（较流畅）";
    case 2:  return "20 fps（最流畅，体积大）";
    default: return "10 fps（推荐，体积小）";
    }
}

bool ExportMp4ToGif(const std::wstring& srcMp4, const std::wstring& dstGif,
                    const GifExportOptions& opt,
                    std::atomic<int>* progressPercent,
                    std::atomic<bool>* cancelRequested,
                    bool& cancelled, std::wstring& err)
{
    cancelled = false;
    err.clear();
    if (progressPercent)
        progressPercent->store(0);

    // 检查源文件存在
    const DWORD attr = GetFileAttributesW(srcMp4.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY))
    {
        err = L"源视频文件不存在：" + srcMp4;
        return false;
    }

    const ULONGLONG startTick = GetTickCount64();
    LOG_INFO(L"GIF 导出开始: 源=%s, 目标=%s, 宽度上限=%d, 帧延迟=%dcs, 最长=%d秒",
             srcMp4.c_str(), dstGif.c_str(), opt.widthPx, opt.frameDelayCs, opt.maxSeconds);

    auto cancelledNow = [&]() -> bool
    {
        return cancelRequested && cancelRequested->load();
    };

    // 声明顺序即析构安全的关键：com / mf 最先声明，函数返回时最后析构，
    // 所有局部 COM 对象都在 CoUninitialize / MFShutdown 之前释放。
    ComScope com;
    MfScope mf;
    if (!mf.ok)
    {
        err = L"Media Foundation 初始化失败";
        return false;
    }

    int emittedFrames = 0;
    {
        // ---- 1. 打开 SourceReader ----
        // 关键坑（已实测）：必须开 MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING，
        // 否则 SourceReader 只解封装、不挂解码器，输出的是 H.264 压缩码流；
        // 必须开 DISABLE_DXVA，保证拿到系统内存缓冲而非无法直接 Lock 的 D3D 表面。
        ComPtr<IMFAttributes> rattrs;
        MFCreateAttributes(rattrs.GetAddressOf(), 2);
        rattrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
        rattrs->SetUINT32(MF_SOURCE_READER_DISABLE_DXVA, TRUE);

        ComPtr<IMFSourceReader> reader;
        HRESULT hr = MFCreateSourceReaderFromURL(srcMp4.c_str(), rattrs.Get(), reader.GetAddressOf());
        if (FAILED(hr) || !reader)
        {
            LOG_ERR(L"GIF 导出: SourceReader 创建失败(hr=0x%08lX)", (unsigned long)hr);
            err = L"无法打开源视频（格式不支持或文件已损坏）";
            return false;
        }

        const DWORD videoStream = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;
        // 请求 RGB32 输出：传只设 major/subtype 的新 media type 实测最稳
        // （从压缩流 curType 复制属性再 Set 反而会被判 MF_E_INVALIDMEDIATYPE）。
        // 尺寸与 stride 在首个解码样本返回后再读取，因为解码器宏块对齐与显示窗口
        // （MF_MT_MINIMUM_DISPLAY_APERTURE）此时才建立。
        ComPtr<IMFMediaType> rgbType;
        MFCreateMediaType(rgbType.GetAddressOf());
        rgbType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        rgbType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        hr = reader->SetCurrentMediaType(videoStream, nullptr, rgbType.Get());
        if (FAILED(hr))
        {
            LOG_ERR(L"GIF 导出: 请求 RGB32 解码输出失败(hr=0x%08lX)", (unsigned long)hr);
            err = L"视频解码器无法输出 RGB32 画面";
            return false;
        }

        FrameGeometry geo;

        // 估算总时长用于进度百分比（MF_PD_DURATION 单位 100ns）
        double totalSec = 0.0;
        {
            PROPVARIANT pvDur;
            PropVariantInit(&pvDur);
            if (SUCCEEDED(reader->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE,
                                                           MF_PD_DURATION, &pvDur)))
            {
                if (pvDur.vt == VT_I8)
                    totalSec = (double)pvDur.hVal.QuadPart / 10000000.0;
                else if (pvDur.vt == VT_UI8)
                    totalSec = (double)pvDur.uhVal.QuadPart / 10000000.0;
            }
            PropVariantClear(&pvDur);
        }
        if (opt.maxSeconds > 0 && (totalSec <= 0.0 || (double)opt.maxSeconds < totalSec))
            totalSec = (double)opt.maxSeconds;
        const int delayCs = (opt.frameDelayCs < 2) ? 2 : opt.frameDelayCs;
        const long long step100ns = (long long)delayCs * 100000LL;
        long long estimatedFrames = (totalSec > 0.0)
            ? (long long)(totalSec * 100.0 / delayCs + 0.5) : 0;
        if (estimatedFrames < 1)
            estimatedFrames = 0;   // 未知时只按进度单调推进到一个非 100 值

        // ---- 2. 初始化 WIC GIF 编码器与无限循环扩展 ----
        ComPtr<IWICImagingFactory2> factory;
        hr = CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(factory.GetAddressOf()));
        ComPtr<IWICComponentFactory> comp;
        if (SUCCEEDED(hr) && factory)
            factory->QueryInterface(IID_PPV_ARGS(comp.GetAddressOf()));
        if (FAILED(hr) || !factory || !comp)
        {
            err = L"WIC 编码组件初始化失败";
            return false;
        }

        ComPtr<IStream> stream;
        stream.Attach(SHCreateMemStream(nullptr, 0));
        if (!stream)
        {
            err = L"创建编码内存流失败";
            return false;
        }
        ComPtr<IWICBitmapEncoder> enc;
        factory->CreateEncoder(GUID_ContainerFormatGif, nullptr, enc.GetAddressOf());
        hr = enc->Initialize(stream.Get(), WICBitmapEncoderNoCache);
        if (FAILED(hr))
        {
            err = L"GIF 编码器初始化失败";
            return false;
        }
        // 保活到 enc->Commit() 之后：编码器在 Commit 阶段才消费元数据块 writer
        ComPtr<IWICMetadataBlockWriter> keepLoopBlock;
        ComPtr<IWICMetadataWriter> keepLoopWriter;
        if (!WriteLoopExtension(enc.Get(), comp.Get(), keepLoopBlock, keepLoopWriter))
        {
            LOG_WARN(L"GIF 导出: 写入 NETSCAPE2.0 循环扩展失败，导出文件可能只播放一次");
        }

        // ---- 3. 按固定时间网格采样（源 VFR / 低帧率都保持真实播放时长） ----
        std::vector<BYTE> prevBuf, curBuf;
        long long prevTs = 0, curTs = 0, curDur = 0;
        HRESULT readErrHr = S_OK;
        bool eof = false;

        auto fetchNext = [&](std::vector<BYTE>& buf, long long& ts, long long& dur) -> bool
        {
            ts = 0;
            dur = 0;
            readErrHr = S_OK;
            HRESULT hrRead = S_OK;
            for (;;)
            {
                if (cancelledNow())
                    return false;
                int r = ReadNextScaledFrame(reader.Get(), opt.widthPx, geo, buf, ts, hrRead);
                if (r == 1)
                    return true;
                if (r == 0)
                {
                    eof = true;
                    return false;
                }
                readErrHr = hrRead;
                return false;
            }
        };

        if (!fetchNext(prevBuf, prevTs, curDur))
        {
            if (cancelledNow())
            {
                cancelled = true;
                return false;
            }
            LOG_ERR(L"GIF 导出: 首帧解码失败(hr=0x%08lX)", (unsigned long)readErrHr);
            err = eof ? L"视频文件没有可解码的画面帧" : L"无法解码视频画面";
            return false;
        }

        const long long t0 = prevTs;
        const long long maxLimit100ns = (opt.maxSeconds > 0)
            ? (long long)opt.maxSeconds * 10000000LL : 0;
        long long nextGridTs = t0 + step100ns;

        // 第 0 帧先写（代表 t0 时刻画面）
        if (!WriteGifFrame(factory, enc, prevBuf, geo.outW, geo.outH, (USHORT)delayCs, err))
            return false;
        emittedFrames = 1;

        bool ok = true;
        while (true)
        {
            if (cancelledNow())
            {
                cancelled = true;
                ok = false;
                break;
            }
            if (maxLimit100ns > 0 && (nextGridTs - t0) >= maxLimit100ns)
            {
                LOG_INFO(L"GIF 导出: 达到最长导出时长 %d 秒，按时长截断", opt.maxSeconds);
                break;
            }

            if (!fetchNext(curBuf, curTs, curDur))
            {
                if (!cancelled && !eof)
                {
                    LOG_ERR(L"GIF 导出: 解码视频画面中途失败(hr=0x%08lX)", (unsigned long)readErrHr);
                    err = L"解码视频画面中途失败";
                    ok = false;
                }
                break;   // eof：已输出的最后一帧其 delay 会自然覆盖到片尾，无需多补重复帧
            }

            // 把发生在目标网格点（含恰好等于）之前的源帧推进到 prev：
            // 网格点 nextGridTs 时刻屏幕上正在显示的就是推进后的 prev；
            // 源帧率低时同一 prev 会被多个网格点引用（自动补等间隔帧），时长不压缩。
            while (!eof && curTs <= nextGridTs)
            {
                prevBuf.swap(curBuf);
                prevTs = curTs;
                if (!fetchNext(curBuf, curTs, curDur))
                    break;
            }
            if (cancelled || !ok)
                break;
            if (eof)
                break;
            if (readErrHr != S_OK)
            {
                LOG_ERR(L"GIF 导出: 解码视频画面中途失败(hr=0x%08lX)", (unsigned long)readErrHr);
                err = L"解码视频画面中途失败";
                ok = false;
                break;
            }

            if (!WriteGifFrame(factory, enc, prevBuf, geo.outW, geo.outH, (USHORT)delayCs, err))
            {
                ok = false;
                break;
            }
            ++emittedFrames;
            nextGridTs += step100ns;
            if (progressPercent)
            {
                int pct = 0;
                if (estimatedFrames > 0)
                    pct = (int)((long long)emittedFrames * 95 / estimatedFrames);
                else
                    pct = emittedFrames / 3;
                if (pct > 95) pct = 95;
                if (pct < 1) pct = 1;
                if (pct > progressPercent->load())
                    progressPercent->store(pct);
            }
        }

        if (cancelled || !ok)
        {
            if (cancelled)
                LOG_INFO(L"GIF 导出已取消（已输出 %d 帧，未写盘）", emittedFrames);
            else
                LOG_ERR(L"GIF 导出失败: %s", err.c_str());
            return false;
        }

        hr = enc->Commit();
        if (FAILED(hr))
        {
            LOG_ERR(L"GIF 导出: 编码器 Commit 失败(hr=0x%08lX)", (unsigned long)hr);
            err = L"GIF 编码收尾失败";
            return false;
        }

        if (!FlushStreamToFileAtomically(stream.Get(), dstGif, err))
        {
            LOG_ERR(L"GIF 导出写盘失败: %s (%s)", err.c_str(), dstGif.c_str());
            return false;
        }

        if (progressPercent)
            progressPercent->store(100);
        LOG_INFO(L"GIF 导出完成: %s, 共 %d 帧, %ux%u, 耗时 %llu ms",
                 dstGif.c_str(), emittedFrames, geo.outW, geo.outH,
                 (unsigned long long)(GetTickCount64() - startTick));
        return true;
    }
}
