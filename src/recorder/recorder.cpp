#include "recorder.h"
#include "core/log.h"
#include "core/util.h"   // IsDeviceLostHr
#include <mfapi.h>
#include <mfobjects.h>
#include <mferror.h>
#include <codecapi.h>    // eAVEncH265VProfile_Main_420_8（HEVC profile）
#include <d3dcompiler.h>
#include <cfloat>
#include <cstring>

// ---------------------------------------------------------------------------
// HEVC / AV1 / fMP4 踩坑记录（P2 批次，本机实测）
// 1. MF_MT_MPEG2_MAIN 在本机 SDK 里根本不存在（mfapi.h 无此符号），写了编不过。
//    HEVC 的 Main profile 要用 codecapi.h 的 eAVEncH265VProfile_Main_420_8(=1)
//    填进 MF_MT_MPEG2_PROFILE；AV1 不设 profile（编码器自己决定）。
// 2. H.264 / HEVC / AV1 的编码器 MFT 互相独立：本机实测 H.264 与 HEVC 有硬编
//    （AMDh264Encoder / AMDh265Encoder）、AV1 只有硬编（AMDav1Encoder）、
//    AV1 无任何软编。所以「有 H.264 硬编」绝不能推导出「HEVC/AV1 可用」，
//    必须逐格式探测；AV1 在无 AV1 硬编的机器上就是彻底不可用。
// 3. MFTEnumEx 的软件编码器过滤不能用 MFT_ENUM_FLAG_ALL（含 HARDWARE 位），
//    否则会混进硬编 MFT。软件侧用 ALL & ~HARDWARE（实测枚举到
//    "H264 Encoder MFT" / "HEVCVideoExtensionEncoder"）。
// 4. MFTEnumEx 前必须保证 MF 已启动：ProbeCodecSupport 与
//    ProbeHardwareEncoderName 都自配 MFStartup/MFShutdown（计数配对），
//    因为二者会在 UI 线程（录屏页首次绘制）被调用，且可能与保存线程的
//    MFShutdown 并发。裸调 MFTEnumEx 属未定义行为。
// 5. fMP4 只加 MF_TRANSCODE_CONTAINERTYPE=MFTranscodeContainerType_FMPEG4，
//    其余 SinkWriter 属性（含 MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS）不动。
//    **本机实测：HEVC + fMP4 的 BeginWriting 必失败（0xC00D36B4 MF_E_INVALIDMEDIATYPE），
//    换 profile/level/分辨率/硬软编全都一样；H.264 与 AV1 的 fMP4 正常。**
//    这不是本工程的问题（同参数裸 SinkWriter 同样失败），故 Init 在 fMP4 建流失败时
//    自动退回标准 MP4 再试（记 WARN），绝不让「容器选 fMP4 + 编码选 HEVC」变成录不了。
//    另：AV1 + fMP4 能建流、能 Finalize，但本机 MF 解码器读这种文件会在第 3~5 帧后
//    报 0xC00D36CB（裸 SinkWriter 产出同样如此，与本工程代码无关），
//    AV1 + 标准 MP4 则 20/20 帧全解。故 fMP4 目前只对 H.264 完全可靠，
//    界面提示里不要承诺 AV1 + fMP4 的播放兼容性。
// 6. 硬编失败到软编的回退由 Init 的显式降级矩阵完成：MF 内部自动回退只在
//    「硬件 MFT 能被找到但初始化失败」时可靠，HEVC/AV1 的硬件 MFT 在部分
//    驱动上能枚举到却起不来（或直接枚举不到），必须自己再试一次纯软编。
// 7. SinkWriter 的 HEVC/AV1 输出类型不认 GOP 属性时 AddStream 会失败，
//    沿用「删属性重试一次」的既有策略；HEVC profile 同样处理。
// ---------------------------------------------------------------------------

// 常见 HRESULT 的可读名称（无匹配则返回空串），用于日志快速定位
static std::wstring HrSuffix(HRESULT hr)
{
    const wchar_t* name = nullptr;
    switch (hr)
    {
    case E_INVALIDARG:                       name = L"E_INVALIDARG(参数无效)"; break;
    case E_OUTOFMEMORY:                      name = L"E_OUTOFMEMORY"; break;
    case E_ACCESSDENIED:                     name = L"E_ACCESSDENIED(拒绝访问)"; break;
    case MF_E_INVALIDMEDIATYPE:              name = L"MF_E_INVALIDMEDIATYPE(媒体类型不支持)"; break;
    case MF_E_INVALIDREQUEST:                name = L"MF_E_INVALIDREQUEST(当前状态不允许)"; break;
    case MF_E_SHUTDOWN:                      name = L"MF_E_SHUTDOWN(已关闭)"; break;
    case MF_E_NOTACCEPTING:                  name = L"MF_E_NOTACCEPTING(不接受新数据)"; break;
    case MF_E_HW_MFT_FAILED_START_STREAMING: name = L"MF_E_HW_MFT_FAILED_START_STREAMING(硬件MFT启动流失败)"; break;
    case MF_E_TRANSFORM_NEED_MORE_INPUT:     name = L"MF_E_TRANSFORM_NEED_MORE_INPUT"; break;
    default: break;
    }
    return name ? std::wstring(L", ") + name : std::wstring();
}

// 视频编码格式（RecVideoCodec）-> MF 输出 subtype 与日志/错误文案。
// 枚举值来自 settings.json，非法值一律按 H.264 处理（旧配置/手改配置
// 不该让录制直接失败，与 Init 里的归一化一致）
namespace {

struct CodecDesc
{
    const GUID*    subtype;
    const wchar_t* label;
};

CodecDesc CodecOf(int codec)
{
    switch (codec)
    {
    case RecCodecHevc: return { &MFVideoFormat_HEVC, L"HEVC" };
    case RecCodecAv1:  return { &MFVideoFormat_AV1,  L"AV1" };
    default:           return { &MFVideoFormat_H264, L"H.264" };
    }
}

}   // namespace

// ---------------------------------------------------------------------------
// 分辨率缩放：全屏三角形 + 线性采样，把捕获帧缩放到编码尺寸
// 用 SV_VertexID 生成顶点，免去顶点缓冲（FL 10+ 可用）
// ---------------------------------------------------------------------------
namespace {

const char* const kScalerHLSL =
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VSOut VS(uint id : SV_VertexID)\n"
    "{\n"
    "    float2 p = float2(float((id << 1) & 2), float(id & 2));\n"
    "    VSOut o;\n"
    "    o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);\n"
    "    o.uv = p;\n"
    "    return o;\n"
    "}\n"
    "Texture2D srcTex : register(t0);\n"
    "SamplerState srcSamp : register(s0);\n"
    "float4 PS(VSOut i) : SV_Target { return srcTex.Sample(srcSamp, i.uv); }\n";

Microsoft::WRL::ComPtr<ID3DBlob> CompileScalerShader(const char* entry, const char* target)
{
    Microsoft::WRL::ComPtr<ID3DBlob> code;
    HRESULT hr = D3DCompile(kScalerHLSL, strlen(kScalerHLSL), nullptr, nullptr, nullptr,
                            entry, target, 0, 0, code.GetAddressOf(), nullptr);
    if (FAILED(hr))
    {
        LOG_ERR(L"缩放着色器编译失败(%s, hr=0x%08lX)",
                (entry[0] == 'V') ? L"顶点" : L"像素", hr);
        return nullptr;
    }
    return code;
}

// 设备丢失类错误统一在此判定：置位标志并打日志（只打一次，避免 60fps 刷屏）。
// 设备一丢，视频帧必然全部失败，主循环轮询到标志后会走停止流程并提示用户
void NoteDeviceLost(std::atomic<bool>& flag, HRESULT hr)
{
    if (!IsDeviceLostHr(hr))
        return;
    bool expected = false;
    if (flag.compare_exchange_strong(expected, true))
        LOG_ERR(L"GPU 设备已丢失(hr=0x%08lX, 驱动重置/TDR), 本次录制将被中止", hr);
}

}   // namespace

// 确保暂存纹理按当前尺寸成对存在（惰性创建，尺寸变化时重建）。
// 返回 false = 创建失败，本帧放弃。
// 历史教训（曾致 TDR，勿回退）：这里绝不能改回延迟上下文拷贝或
// DO_NOT_WAIT 轮询式 Map，详见 recorder.h 头部注释与 AGENTS.md。
bool Recorder::EnsureStagingPair(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& desc)
{
    if (stagingTex_[0] && stagingTex_[1] && stagingW_ == desc.Width && stagingH_ == desc.Height)
        return true;

    stagingTex_[0].Reset();
    stagingTex_[1].Reset();
    stageHasPending_ = false;
    stageNext_ = 0;

    D3D11_TEXTURE2D_DESC sd = desc;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    for (int i = 0; i < 2; ++i)
    {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> t;
        HRESULT hr = device->CreateTexture2D(&sd, nullptr, t.GetAddressOf());
        if (FAILED(hr))
        {
            stagingTex_[0].Reset();
            stagingTex_[1].Reset();
            ++videoErrTotal_;
            if (videoErrCount_ < 3)
            { ++videoErrCount_; LOG_ERR(L"创建暂存纹理失败 (%ux%u, hr=0x%08lX)", sd.Width, sd.Height, hr); }
            return false;
        }
        stagingTex_[i] = t;
    }
    stagingW_ = desc.Width;
    stagingH_ = desc.Height;
    LOG_INFO(L"视频写入: 系统内存路径(双暂存错帧回读), 暂存纹理 %ux%u x2 (格式=0x%08X)",
             stagingW_, stagingH_, sd.Format);
    return true;
}

Recorder::~Recorder()
{
    Stop();
}

bool Recorder::SetupScaler(ID3D11Device* device)
{
    if (!device)
        return false;

    // 缩放目标：与捕获帧同格式（WGC 帧固定 BGRA），需可作渲染目标
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = outW_;
    td.Height = outH_;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    scaledTex_.Reset();
    scaledRTV_.Reset();
    if (FAILED(device->CreateTexture2D(&td, nullptr, scaledTex_.GetAddressOf())))
    {
        LOG_ERR(L"缩放目标纹理创建失败 (%ux%u)", outW_, outH_);
        return false;
    }
    if (FAILED(device->CreateRenderTargetView(scaledTex_.Get(), nullptr,
                                              scaledRTV_.GetAddressOf())))
    {
        LOG_ERR(L"缩放目标 RTV 创建失败 (%ux%u)", outW_, outH_);
        return false;
    }

    if (!sampler_)
    {
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = FLT_MAX;
        if (FAILED(device->CreateSamplerState(&sd, sampler_.GetAddressOf())))
        {
            LOG_ERR(L"缩放采样器创建失败");
            return false;
        }
    }

    if (!vs_)
    {
        Microsoft::WRL::ComPtr<ID3DBlob> code = CompileScalerShader("VS", "vs_4_0");
        if (!code) return false;
        if (FAILED(device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(),
                                              nullptr, vs_.GetAddressOf())))
        {
            LOG_ERR(L"缩放顶点着色器创建失败");
            return false;
        }
    }
    if (!ps_)
    {
        Microsoft::WRL::ComPtr<ID3DBlob> code = CompileScalerShader("PS", "ps_4_0");
        if (!code) return false;
        if (FAILED(device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(),
                                             nullptr, ps_.GetAddressOf())))
        {
            LOG_ERR(L"缩放像素着色器创建失败");
            return false;
        }
    }
    return true;
}

bool Recorder::ScaleToOutput(ID3D11DeviceContext* imm, ID3D11Texture2D* src)
{
    if (!src || !scaledTex_ || !scaledRTV_ || !vs_ || !ps_ || !sampler_)
        return false;

    // 捕获帧纹理会被复用，SRV 按纹理指针缓存，避免每帧重建
    if (!srcSRV_ || srcTexForSRV_ != src)
    {
        Microsoft::WRL::ComPtr<ID3D11Device> dev;
        src->GetDevice(dev.GetAddressOf());
        D3D11_TEXTURE2D_DESC d{};
        src->GetDesc(&d);
        D3D11_SHADER_RESOURCE_VIEW_DESC sv = {};
        sv.Format = d.Format;
        sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sv.Texture2D.MipLevels = 1;
        if (FAILED(dev->CreateShaderResourceView(src, &sv, srcSRV_.ReleaseAndGetAddressOf())))
        {
            LOG_ERR(L"缩放源 SRV 创建失败 (%ux%u)", d.Width, d.Height);
            return false;
        }
        srcTexForSRV_ = src;
    }

    // 直接在立即上下文上绘制。D3D11 多线程保护下与 UI 线程的并发是安全的
    // （capture.cpp 每帧同样在立即上下文上拷贝，该形态长期稳定）；
    // 缩放仅一个全屏三角形，立即上下文占用可忽略。
    // 不使用延迟上下文：见 recorder.h 头部的 TDR 教训注释
    ID3D11RenderTargetView* rtv = scaledRTV_.Get();
    imm->OMSetRenderTargets(1, &rtv, nullptr);

    D3D11_VIEWPORT vp{};
    vp.Width = (float)outW_;
    vp.Height = (float)outH_;
    vp.MaxDepth = 1.0f;
    imm->RSSetViewports(1, &vp);

    imm->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    imm->IASetInputLayout(nullptr);
    imm->VSSetShader(vs_.Get(), nullptr, 0);
    imm->PSSetShader(ps_.Get(), nullptr, 0);
    ID3D11ShaderResourceView* srv = srcSRV_.Get();
    imm->PSSetShaderResources(0, 1, &srv);
    ID3D11SamplerState* samp = sampler_.Get();
    imm->PSSetSamplers(0, 1, &samp);
    imm->Draw(3, 0);

    // 立刻解绑，尽量少影响 UI 线程的绘制状态
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ID3D11RenderTargetView* nullRtv = nullptr;
    imm->PSSetShaderResources(0, 1, &nullSrv);
    imm->OMSetRenderTargets(1, &nullRtv, nullptr);
    return true;
}

std::wstring ProbeHardwareEncoderName()
{
    std::wstring name;
    // MFTEnumEx 属于 MF，调用前必须保证 MF 已启动：本函数被 UI 线程（录屏页首次
    // 绘制）调用，不保证 Recorder::Init 的 MFStartup 已跑过；且保存线程 StopLocked 里的
    // MFShutdown 可能并发收尾。这里自配一对 MFStartup/MFShutdown（MF 计数配对，
    // 期间 MF 不会被别人的 Shutdown 关掉），两头都堵上
    HRESULT hrInit = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hrInit))
        return name;

    IMFActivate** acts = nullptr;
    UINT32 count = 0;
    // MFTEnumEx 共 6 参数（第 4 参为输出类型过滤）
    if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                            MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                            nullptr, nullptr, &acts, &count)) && acts)
    {
        if (count > 0)
        {
            WCHAR* str = nullptr;
            UINT32 len = 0;
            if (SUCCEEDED(acts[0]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &str, &len)))
            {
                name = str;
                CoTaskMemFree(str);
            }
            for (UINT32 i = 0; i < count; ++i)
                acts[i]->Release();
        }
        CoTaskMemFree(acts);
    }
    MFShutdown();
    return name;
}

// 探测指定输出 subtype 是否有可用编码器。调用方必须已启动 MF（Init 里 MFStartup
// 之后才调用；ProbeCodecSupport 自己配了 MFStartup）。
// allowHardware=false 时只看软件 MFT（与 Init 的 hwEncode=false 语义一致）。
// 先硬后软两轮枚举：encoderName 因此优先报告硬编名字；name/hardware 可为空。
static bool HasEncoderFor(const GUID& subtype, bool allowHardware,
                          std::wstring* name, bool* hardware)
{
    MFT_REGISTER_TYPE_INFO outInfo = { MFMediaType_Video, subtype };
    // 软件侧必须剔除 HARDWARE 位：MFT_ENUM_FLAG_ALL 含该位，会把硬编 MFT 也带进来
    const UINT32 hwFlags = MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER;
    const UINT32 swFlags = (MFT_ENUM_FLAG_ALL & ~MFT_ENUM_FLAG_HARDWARE) | MFT_ENUM_FLAG_SORTANDFILTER;
    for (int pass = 0; pass < 2; ++pass)
    {
        const bool hwPass = (pass == 0);
        if (hwPass && !allowHardware)
            continue;   // 明确关闭硬件加速时只认软编
        IMFActivate** acts = nullptr;
        UINT32 count = 0;
        HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                               hwPass ? hwFlags : swFlags,
                               nullptr, &outInfo, &acts, &count);
        if (FAILED(hr) || !acts || count == 0)
        {
            if (acts)
                CoTaskMemFree(acts);
            continue;
        }
        if (name)
        {
            name->clear();
            WCHAR* str = nullptr;
            UINT32 len = 0;
            if (SUCCEEDED(acts[0]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &str, &len)) && str)
            {
                *name = str;
                CoTaskMemFree(str);
            }
        }
        if (hardware)
            *hardware = hwPass;
        for (UINT32 k = 0; k < count; ++k)
            acts[k]->Release();
        CoTaskMemFree(acts);
        return true;
    }
    return false;
}

// 各编码格式的可用性探测：枚举 MFT_CATEGORY_VIDEO_ENCODER。
// 与 ProbeHardwareEncoderName 同样自配一对 MFStartup/MFShutdown（MF 计数配对），
// 保证在任意线程调用都安全，也不怕别人的 Shutdown 并发收尾。
// allowHardware=false 时只枚举软件编码器（与 Recorder::Init 的 hwEncode=false 同义）；
// allowHardware=true 时先找硬件 MFT，找不到再找软件 MFT，available 表示「任一可编」。
// encoderName 优先报告硬编名字；探测不到友好名时用「硬件编码器」/「软件编码器」兜底，
// 但 available 仍为 true（名字拿不到不代表编码器不能用）。
CodecSupport ProbeCodecSupport(bool allowHardware)
{
    CodecSupport cs;
    for (int i = 0; i < RecCodecCount; ++i)
    {
        cs.available[i] = false;
        cs.encoderName[i].clear();
    }

    HRESULT hrInit = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hrInit))
    {
        // MF 起不来时只保留 H.264 可用：SinkWriter 内部还会再试一次，
        // 不能因为探测失败就把唯一有把握的格式也判死
        LOG_WARN(L"ProbeCodecSupport: MFStartup 失败(hr=0x%08lX), 仅按 H.264 可用处理", hrInit);
        cs.available[RecCodecH264] = true;
        return cs;
    }

    for (int i = 0; i < RecCodecCount; ++i)
    {
        const CodecDesc desc = CodecOf(i);
        bool hardware = false;
        std::wstring name;
        if (HasEncoderFor(*desc.subtype, allowHardware, &name, &hardware))
        {
            cs.available[i] = true;
            // 友好名拿不到不代表编码器不能用：用硬/软兜底文案，available 仍为 true
            cs.encoderName[i] = name.empty() ? (hardware ? L"硬件编码器" : L"软件编码器") : name;
            LOG_INFO(L"编码格式探测: %s 可用, 编码器=%s(%s)", desc.label,
                     cs.encoderName[i].c_str(), hardware ? L"硬件" : L"软件");
        }
        else
        {
            LOG_INFO(L"编码格式探测: %s 不可用(未找到 MFT)", desc.label);
        }
    }

    MFShutdown();
    return cs;
}

// 建 SinkWriter 并按需建流（视频 + 1~2 条音频），成功后已 BeginWriting。
// 失败时清掉 writer_、把原因写进 err 并返回失败的 HRESULT；调用方（Init）
// 据此决定是否以 dualAudio=false 再调一次 —— 双音轨失败必须回退单音轨，
// 绝不能让「第二条音轨建不出来」变成整次录制失败。
// 需持有 mutex_ 调用。
HRESULT Recorder::CreateWriterLocked(const wchar_t* path, bool dualAudio,
                                     UINT bitrateMbps, int audioBitrateKbps,
                                     std::wstring& err)
{
    // 回退重试也走这里，故每次都从干净的 writer_ / 流索引 / 统计起点开始
    writer_.Reset();
    audioStream_[0] = 1;
    audioStream_[1] = 2;
    audioTracks_ = 0;
    gopFrames_ = 0;

    HRESULT hr = S_OK;
    do
    {
        Microsoft::WRL::ComPtr<IMFAttributes> attrs;
        hr = MFCreateAttributes(attrs.GetAddressOf(), 3);
        if (FAILED(hr)) { err = L"MFCreateAttributes 失败"; break; }
        // 关闭硬件加速时禁止硬件变换，各格式都会走纯软件编码器
        attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, hwEncode_ ? TRUE : FALSE);
        // 崩溃容忍容器：fMP4 把 moof/mdat 分片与索引周期性写盘，进程被强杀/
        // 断电后已写部分通常仍可播放。其余属性（尤其是上面那条硬件变换开关）不动。
        // 个别老播放器不认 fMP4，故默认关闭，由调用方按用户设置传入
        if (fragmented_)
        {
            hr = attrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_FMPEG4);
            if (FAILED(hr))
                LOG_WARN(L"设置 fMP4 容器属性失败(hr=0x%08lX), 将退回标准 MP4", hr);
        }
        // 注意: 此处刻意不设置 MF_SINK_WRITER_D3D_MANAGER。
        // GPU 纹理零拷贝直写在 AMD 硬件编码器上会首帧 WriteSample E_INVALIDARG,
        // 硬件 MFT 始终无法启动流(Finalize 报 MF_E_HW_MFT_FAILED_START_STREAMING)。
        // 改用系统内存路径: 硬件编码器仍可用(MFT 内部自行上传), 兼容性最好。
        hr = MFCreateSinkWriterFromURL(path, nullptr, attrs.Get(), writer_.GetAddressOf());
        if (FAILED(hr)) { err = L"创建 SinkWriter 失败 (无法写入该路径?)"; break; }

        // ---- 视频输出流: 按 videoCodec_ 选 H.264 / HEVC / AV1 ----
        const CodecDesc codec = CodecOf(videoCodec_);
        Microsoft::WRL::ComPtr<IMFMediaType> outType;
        hr = MFCreateMediaType(outType.GetAddressOf());
        if (FAILED(hr)) { err = L"创建视频输出类型失败"; break; }
        outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        outType->SetGUID(MF_MT_SUBTYPE, *codec.subtype);
        outType->SetUINT32(MF_MT_AVG_BITRATE,
                           (bitrateMbps ? bitrateMbps : 16u) * 1000000u);
        MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, outW_, outH_);
        MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE, fps_, 1);
        MFSetAttributeRatio(outType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        // HEVC 显式指定 Main profile（= eAVEncH265VProfile_Main_420_8）。
        // 注意 SDK 里没有 MF_MT_MPEG2_MAIN 这个符号，写它编不过；
        // AV1 不设 profile，交给编码器决定（强制指定反而会被 MFT 拒绝）
        if (videoCodec_ == RecCodecHevc)
            outType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH265VProfile_Main_420_8);

        // ---- 关键帧间隔（GOP）：只设在视频「输出」类型上，值 = fps * gopSeconds ----
        // 老编码器/MFT 可能不认该属性（AddStream 直接失败），此时删掉属性重试一次
        gopFrames_ = fps_ * (UINT32)gopSeconds_;
        if (gopFrames_ != 0)
            outType->SetUINT32(MF_MT_MAX_KEYFRAME_SPACING, gopFrames_);

        hr = writer_->AddStream(outType.Get(), &videoStream_);
        if (FAILED(hr) && gopFrames_ != 0)
        {
            LOG_WARN(L"关键帧间隔 %u 帧被拒绝(hr=0x%08lX%s), 删除该属性后重试",
                     gopFrames_, hr, HrSuffix(hr).c_str());
            outType->DeleteItem(MF_MT_MAX_KEYFRAME_SPACING);
            gopFrames_ = 0;
            hr = writer_->AddStream(outType.Get(), &videoStream_);
        }
        if (FAILED(hr)) { err = L"添加视频流失败"; break; }
        if (gopFrames_ != 0)
            LOG_INFO(L"关键帧间隔(GOP): %d 秒 x %u fps = %u 帧",
                     gopSeconds_, fps_, gopFrames_);
        else
            LOG_WARN(L"关键帧间隔(GOP): 属性未生效, 使用编码器默认值");

        // ---- 视频输入流: BGRA 系统内存（与 WGC 纹理同格式，MF 自动插入色彩转换） ----
        Microsoft::WRL::ComPtr<IMFMediaType> inType;
        hr = MFCreateMediaType(inType.GetAddressOf());
        if (FAILED(hr)) { err = L"创建视频输入类型失败"; break; }
        inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_ARGB32);
        MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, outW_, outH_);
        MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, fps_, 1);
        inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);

        hr = writer_->SetInputMediaType(videoStream_, inType.Get(), nullptr);
        if (FAILED(hr)) { err = L"设置视频输入类型失败"; break; }

        // ---- 音频流: AAC / PCM 16bit 48k 立体声 ----
        // 单音轨 1 条（流 1）；双音轨 2 条（流 1 = 系统声音、流 2 = 麦克风），
        // 两条流用同一套输出/输入媒体类型与码率
        if (withAudio_)
        {
            const UINT aKbps = (audioBitrateKbps > 0) ? (UINT)audioBitrateKbps : 192u;
            const int trackCount = dualAudio ? 2 : 1;
            for (int t = 0; t < trackCount; ++t)
            {
                Microsoft::WRL::ComPtr<IMFMediaType> aOut;
                hr = MFCreateMediaType(aOut.GetAddressOf());
                if (FAILED(hr)) { err = L"创建音频输出类型失败"; break; }
                aOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                aOut->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
                aOut->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
                aOut->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
                aOut->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
                // AAC 恒定码率：字节率 = kbps * 1000 / 8
                aOut->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, aKbps * 1000u / 8u);

                hr = writer_->AddStream(aOut.Get(), &audioStream_[t]);
                if (FAILED(hr))
                {
                    err = (t > 0) ? L"添加第二条音频流失败(双音轨)" : L"添加音频流失败";
                    break;
                }

                Microsoft::WRL::ComPtr<IMFMediaType> aIn;
                hr = MFCreateMediaType(aIn.GetAddressOf());
                if (FAILED(hr)) { err = L"创建音频输入类型失败"; break; }
                aIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                aIn->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
                aIn->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
                aIn->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
                aIn->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);

                hr = writer_->SetInputMediaType(audioStream_[t], aIn.Get(), nullptr);
                if (FAILED(hr))
                {
                    err = (t > 0) ? L"设置第二条音频输入类型失败(双音轨)" : L"设置音频输入类型失败";
                    break;
                }
            }
            if (FAILED(hr))
                break;
            audioTracks_ = trackCount;
        }

        hr = writer_->BeginWriting();
        if (FAILED(hr)) { err = L"BeginWriting 失败"; break; }

        LOG_INFO(L"SinkWriter 就绪, 开始写入: 输出=%ux%u@%u, 编码=%s, 容器=%s, 音频流=%d(音轨=%d), 视频=系统内存路径, GPU缩放=%d, 硬件加速=%d, GOP=%u 帧",
                 outW_, outH_, fps_, codec.label, fragmented_ ? L"fMP4" : L"MP4",
                 withAudio_ ? 1 : 0, audioTracks_,
                 scale_ ? 1 : 0, hwEncode_ ? 1 : 0, gopFrames_);
        return S_OK;
    } while (false);

    // 失败：清掉 writer_，让回退重试（单音轨）从干净状态重来。
    // 错误日志由 Init 统一打印，这里只负责状态清理与原因回传
    writer_.Reset();
    audioTracks_ = 0;
    if (err.empty())
        err = L"Recorder 初始化失败，HRESULT=0x" + std::to_wstring((unsigned)hr);
    return FAILED(hr) ? hr : E_FAIL;
}

bool Recorder::Init(ID3D11Device* device, const wchar_t* path,
                    UINT srcW, UINT srcH, UINT outW, UINT outH,
                    UINT fps, UINT bitrateMbps, bool withAudio,
                    bool hwEncode, int audioBitrateKbps, std::wstring& err,
                    const RECT* crop, int gopSeconds, bool dualAudio,
                    int videoCodec, bool fragmented)
{
    // 全程持锁：Init 会重置大量与 WriteVideoFrame/WriteAudio 共享的状态
    // （staging 纹理、srcW_/outW_、writer_ 等），此前只有 StopLocked 在锁内，
    // 其余裸写与滞留的在途写入并发即 UAF / 撕裂读。此时没有合法的写入方，
    // 持锁做 MFStartup/SinkWriter 创建不会有副作用（不产生锁序反转：本函数不回调）
    std::lock_guard<std::mutex> lock(mutex_);
    StopLocked();
    err.clear();
    // 重置本次录制的状态与统计
    stagingTex_[0].Reset();
    stagingTex_[1].Reset();
    stagingW_ = stagingH_ = 0;
    stageNext_ = 0;
    stageHasPending_ = false;
    stagedTs_ = 0;
    pendingCopyW_ = pendingCopyH_ = 0;
    useCrop_ = false;
    cropX_ = cropY_ = cropW_ = cropH_ = 0;
    srcW_ = srcH_ = 0;
    srcSizeBroken_ = false;
    brokenW_ = 0;
    brokenH_ = 0;
    deviceLost_ = false;
    scaledTex_.Reset();
    scaledRTV_.Reset();
    srcSRV_.Reset();
    srcTexForSRV_ = nullptr;
    scale_ = false;
    videoFrames_ = 0;
    audioBlocks_[0] = audioBlocks_[1] = 0;
    lastAudioTs_[0] = lastAudioTs_[1] = 0;
    audioHasData_[0] = audioHasData_[1] = false;
    lastVideoTs_ = 0;
    videoHasTs_ = false;
    videoErrCount_ = 0;
    audioErrCount_[0] = audioErrCount_[1] = 0;
    videoErrTotal_ = 0;
    audioErrTotal_[0] = audioErrTotal_[1] = 0;
    videoFirstLogged_ = false;
    audioFirstLogged_[0] = audioFirstLogged_[1] = false;
    // 音轨模式与关键帧间隔：gopSeconds 钳到 1..10，GOP 帧数（fps * 秒）在
    // CreateWriterLocked 里算并写进视频输出类型；dualAudio_ 随后由建流结果回填
    // 实际是否双音轨（双音轨失败会回退单音轨，这里先按请求值记下）
    dualAudio_ = dualAudio;
    audioTracks_ = 0;
    gopSeconds_ = (gopSeconds < 1) ? 1 : (gopSeconds > 10 ? 10 : gopSeconds);
    gopFrames_ = 0;
    // 编码格式与容器：枚举值来自 settings.json，非法值（手改配置/旧版本残留）
    // 一律按 H.264 处理，不让配置脏值把录制直接搞失败
    videoCodec_ = (videoCodec == RecCodecHevc || videoCodec == RecCodecAv1)
                      ? videoCodec : (int)RecCodecH264;
    fragmented_ = fragmented;
    if (videoCodec != videoCodec_)
        LOG_WARN(L"配置里的编码格式值 %d 非法, 已按 H.264 处理", videoCodec);
    if (srcW == 0 || srcH == 0)
    {
        err = L"尚未捕获到任何帧，无法确定录制尺寸";
        LOG_ERR(L"Recorder Init 失败: %s", err.c_str());
        return false;
    }

    LOG_INFO(L"Recorder Init: 文件=%s, 源尺寸=%ux%u, 目标=%ux%u, 帧率=%u, 码率=%uMbps, 含音频=%d, 双音轨=%d, GOP=%d秒, 音频码率=%dkbps, 硬件加速=%d, 编码格式=%s, 容器=%s",
             path, srcW, srcH, outW, outH, fps, bitrateMbps, withAudio ? 1 : 0,
             dualAudio ? 1 : 0, gopSeconds_, audioBitrateKbps, hwEncode ? 1 : 0,
             CodecOf(videoCodec_).label, fragmented_ ? L"fMP4(崩溃容忍)" : L"标准 MP4");
    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hr))
    {
        if (hr == MF_E_ALREADY_INITIALIZED)
            mfStarted_ = false;   // 已由其他组件初始化，不配对 Shutdown
        else { err = L"MFStartup 失败"; LOG_ERR(L"%s (hr=0x%08lX)", err.c_str(), hr); return false; }
    }
    else
    {
        mfStarted_ = true;
    }

    do
    {
        // H.264/HEVC/AV1 都要求宽高为偶数；目标非法或大于源（不允许放大）时按源尺寸录制
        const UINT srcEvenW = srcW & ~1u;
        const UINT srcEvenH = srcH & ~1u;
        // 记下本次录制的源尺寸基准：WriteVideoFrame 据此判断画面是否中途变了
        srcW_ = srcEvenW;
        srcH_ = srcEvenH;
        if (crop && crop->right > crop->left && crop->bottom > crop->top)
        {
            // 区域录制：裁剪区夹到源内，按其原分辨率录制，不做 GPU 缩放
            LONG x0 = crop->left < 0 ? 0 : crop->left;
            LONG y0 = crop->top < 0 ? 0 : crop->top;
            LONG x1 = crop->right > (LONG)srcEvenW ? (LONG)srcEvenW : crop->right;
            LONG y1 = crop->bottom > (LONG)srcEvenH ? (LONG)srcEvenH : crop->bottom;
            if (x1 > x0 && y1 > y0)
            {
                useCrop_ = true;
                cropX_ = (UINT)x0 & ~1u;
                cropY_ = (UINT)y0 & ~1u;
                cropW_ = ((UINT)(x1 - x0)) & ~1u;
                cropH_ = ((UINT)(y1 - y0)) & ~1u;
                if (cropW_ < 2) cropW_ = 2;
                if (cropH_ < 2) cropH_ = 2;
                outW_ = cropW_;
                outH_ = cropH_;
                LOG_INFO(L"区域录制: 裁剪区 %u,%u %ux%u", cropX_, cropY_, cropW_, cropH_);
            }
        }
        if (!useCrop_)
        {
            outW_ = outW & ~1u;
            outH_ = outH & ~1u;
            if (outW_ == 0 || outH_ == 0 || outW_ > srcEvenW || outH_ > srcEvenH)
            {
                outW_ = srcEvenW;
                outH_ = srcEvenH;
            }
        }
        scale_ = !useCrop_ && ((outW_ != srcEvenW) || (outH_ != srcEvenH));
        if (scale_ && !SetupScaler(device))
        {
            LOG_WARN(L"分辨率缩放不可用, 退回原始分辨率 %ux%u 录制", srcEvenW, srcEvenH);
            scale_ = false;
            outW_ = srcEvenW;
            outH_ = srcEvenH;
        }
        fps_ = fps ? fps : 60;
        withAudio_ = withAudio;
        hwEncode_ = hwEncode;
        duration100ns_ = 10000000LL / fps_;

        // ---- 编码格式可用性预检 ----
        // H.264 / HEVC / AV1 的编码器 MFT 互相独立（本机实测 AV1 只有硬编、
        // 无任何软编），所以「H.264 能录」绝不能推导出所选格式可用，必须逐格式探测。
        // 有硬编且允许硬编时用硬编；只有软编时自动降级纯软编（仅本次录制，
        // 不改用户配置，界面的硬件加速开关仍按原值显示）；
        // 两者都没有则直接失败并给出可执行文案，由调用方回退 H.264 并提示用户。
        {
            const CodecDesc desc = CodecOf(videoCodec_);
            std::wstring encName;
            bool isHw = false;
            if (!HasEncoderFor(*desc.subtype, true, &encName, &isHw))
            {
                // 连硬件都枚举不到 → 本机确实没有该格式的编码器
                err = std::wstring(L"本机没有可用的 ") + desc.label + L" 编码器";
                LOG_ERR(L"Recorder Init 失败: %s", err.c_str());
                if (mfStarted_) { MFShutdown(); mfStarted_ = false; }
                return false;
            }
            if (!hwEncode_ && !HasEncoderFor(*desc.subtype, false, nullptr, nullptr))
            {
                // 用户关了硬件加速，而该格式只有硬编（实测 AV1 在本机就是这种：
                // AMDav1Encoder 有、软编 MFT 一个都没有）。此时给出可执行文案，
                // 而不是让 SinkWriter 在 SetInputMediaType 报一个看不懂的 HRESULT
                err = std::wstring(L"本机没有可用的 ") + desc.label +
                      L" 软件编码器（该格式仅有硬件编码器，请开启硬件加速）";
                LOG_ERR(L"Recorder Init 失败: %s", err.c_str());
                if (mfStarted_) { MFShutdown(); mfStarted_ = false; }
                return false;
            }
            if (hwEncode_ && isHw)
            {
                encoderName_ = encName;
                LOG_INFO(L"编码器: %s (%s, 硬件)", desc.label, encoderName_.c_str());
            }
            else
            {
                if (hwEncode_)
                    LOG_WARN(L"%s 未找到可用的硬件编码器, 本次录制改用软件编码", desc.label);
                hwEncode_ = false;
                encoderName_.clear();   // 关闭硬编时对外一律显示为空（与既有约定一致）
                LOG_INFO(L"编码器: %s (软件)", desc.label);
            }
        }

        // ---- 建 writer + 建流：失败按矩阵逐级降级 ----
        // 回退矩阵（音频模式 x 硬编开关），每一项只在参数组合尚未尝试时执行：
        //   1) 请求的音频模式 + 请求的硬编开关
        //   2) 请求的音频模式 + 纯软编（硬件 MFT 能枚举到却起不来的情况很常见）
        //   3) 单音轨 + 请求的硬编开关
        //   4) 单音轨 + 纯软编
        // 双音轨下任一条流的 AddStream / SetInputMediaType / BeginWriting 失败，
        // 都必须清掉 writer_ 退回单音轨重建（两路音频交给外部混音后写一条音轨），
        // 绝不能让「第二条音轨建不出来」变成整次录制失败；
        // HEVC/AV1 的硬编失败同样走这条矩阵，最终回退到软编。
        {
            const bool wantDual = dualAudio_;
            const bool wantHw = hwEncode_;
            bool tried[2][2] = {};
            auto TryCreate = [&](bool dual, bool hw) -> bool
            {
                const int di = dual ? 1 : 0;
                const int hi = hw ? 1 : 0;
                if (tried[di][hi])
                    return false;
                tried[di][hi] = true;
                dualAudio_ = dual;
                hwEncode_ = hw;
                audioTracks_ = 0;
                err.clear();
                HRESULT r = CreateWriterLocked(path, dual, bitrateMbps, audioBitrateKbps, err);
                if (SUCCEEDED(r))
                {
                    dualAudio_ = (audioTracks_ == 2);
                    return true;
                }
                LOG_WARN(L"建流失败(双音轨=%d, 硬编=%d, fMP4=%d): %s (hr=0x%08lX%s)",
                         dual ? 1 : 0, hw ? 1 : 0, fragmented_ ? 1 : 0,
                         err.c_str(), r, HrSuffix(r).c_str());
                // 容器单独再兜一次：本机实测 HEVC + fMP4 的 BeginWriting 必报
                // MF_E_INVALIDMEDIATYPE（裸 SinkWriter 同样失败，与编码参数无关），
                // 若此时直接判失败，「fMP4 + HEVC」这个组合就永远录不了。
                // 退回标准 MP4 重试同一组编码参数；fragmented_ 一旦清零，
                // 后续所有回退组合都不再带 fMP4
                if (fragmented_)
                {
                    LOG_WARN(L"fMP4 容器建流失败, 退回标准 MP4 重试同一组编码参数");
                    fragmented_ = false;
                    audioTracks_ = 0;
                    err.clear();
                    r = CreateWriterLocked(path, dual, bitrateMbps, audioBitrateKbps, err);
                    if (SUCCEEDED(r))
                    {
                        dualAudio_ = (audioTracks_ == 2);
                        LOG_WARN(L"已退回标准 MP4 容器(编码格式与音轨模式不变)");
                        return true;
                    }
                    LOG_WARN(L"标准 MP4 重试仍失败: %s (hr=0x%08lX%s)",
                             err.c_str(), r, HrSuffix(r).c_str());
                }
                return false;
            };

            if (TryCreate(wantDual, wantHw))
                return true;
            if (wantHw && TryCreate(wantDual, false))
            {
                LOG_WARN(L"硬件编码建流失败, 已回退为软件编码录制");
                return true;
            }
            if (wantDual && TryCreate(false, wantHw))
            {
                LOG_WARN(L"已回退为单音轨录制(音频流=1), 两路音频须由调用方混音后写入, 文件仍可正常生成");
                return true;
            }
            if (wantDual && wantHw && TryCreate(false, false))
            {
                LOG_WARN(L"已同时回退为单音轨 + 软件编码, 文件仍可正常生成");
                return true;
            }
            // 全部组合都失败：把编码格式带回错误文案，避免用户只看到
            // 「设置视频输入类型失败」这种看不出是格式问题的 HRESULT 描述
            const std::wstring lastErr = err;
            err = std::wstring(L"本机没有可用的 ") + CodecOf(videoCodec_).label +
                  L" 编码器（硬件/软件编码建流均失败）";
            if (!lastErr.empty())
                err += L"：" + lastErr;
            LOG_ERR(L"全部回退组合均失败, 本次录制无法开始");
        }
    } while (false);

    if (err.empty())
        err = L"Recorder 初始化失败，HRESULT=0x" + std::to_wstring((unsigned)hr);
    LOG_ERR(L"%s (hr=0x%08lX)", err.c_str(), hr);
    writer_.Reset();
    if (mfStarted_) { MFShutdown(); mfStarted_ = false; }
    return false;
}

void Recorder::Stop()
{
    std::lock_guard<std::mutex> lock(mutex_);
    StopLocked();
}

bool Recorder::FlushPendingFrame()
{
    if (!writer_ || !stageHasPending_)
        return true;
    ID3D11Texture2D* ready = stagingTex_[stageNext_ ^ 1].Get();
    if (!ready)
    {
        stageHasPending_ = false;
        return true;
    }
    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    ready->GetDevice(dev.GetAddressOf());
    if (!dev)
    {
        stageHasPending_ = false;
        return false;
    }
    dev->GetImmediateContext(ctx.GetAddressOf());
    if (!ctx)
    {
        stageHasPending_ = false;
        return false;
    }
    D3D11_TEXTURE2D_DESC desc{};
    ready->GetDesc(&desc);
    const UINT copyW = pendingCopyW_ ? pendingCopyW_ : min(desc.Width, outW_);
    const UINT copyH = pendingCopyH_ ? pendingCopyH_ : min(desc.Height, outH_);
    // ConsumeStagedFrame 内部会把 stageHasPending_ 置 false，无论成败都视为已消费
    if (!ConsumeStagedFrame(ctx.Get(), copyW, copyH))
    {
        LOG_WARN(L"尾帧刷入失败，文件尾部少一帧");
        return false;
    }
    LOG_INFO(L"尾帧已刷入 (ts=%lld)", stagedTs_);
    return true;
}

// 需持有 mutex_ 调用
void Recorder::StopLocked()
{
    if (writer_)
    {
        // 双暂存错帧：最后一帧还压在 staging 里没送编码，不刷则尾部恒丢一帧
        FlushPendingFrame();
        // 统计按音轨分开打印：双音轨时两条音频流各有独立的时间戳与错误计数，
        // 合并成一个数字看不出是哪条轨掉数据
        if (audioTracks_ == 2)
        {
            LOG_INFO(L"Recorder Stop: 写入统计: 视频帧=%lld, 音轨2(系统声音)块=%lld/错误=%d, 音轨3(麦克风)块=%lld/错误=%d, 视频帧错误=%d",
                     videoFrames_, audioBlocks_[0], audioErrTotal_[0],
                     audioBlocks_[1], audioErrTotal_[1], videoErrTotal_);
        }
        else
        {
            LOG_INFO(L"Recorder Stop: 写入统计: 视频帧=%lld, 音频块=%lld, 帧错误=%d, 音频错误=%d",
                     videoFrames_, audioBlocks_[0], videoErrTotal_, audioErrTotal_[0]);
        }
        LOG_INFO(L"Recorder Stop: 开始 Finalize (编码器 flush, 可能阻塞数秒)...");
        HRESULT hr = writer_->Finalize();   // 编码器 flush，可能阻塞数秒
        writer_.Reset();
        if (FAILED(hr))
            LOG_ERR(L"Finalize 失败 (hr=0x%08lX%s), MP4 文件可能不完整",
                    hr, HrSuffix(hr).c_str());
        else
            LOG_INFO(L"Recorder Stop: Finalize 完成, MP4 文件已生成");
    }
    // 释放回读与缩放相关显存（着色器/采样器保留复用；暂存纹理双缓冲一并释放，
    // 彻底解除对设备的绑定，设备丢失后的进程内恢复依赖这一点）
    stagingTex_[0].Reset();
    stagingTex_[1].Reset();
    stagingW_ = stagingH_ = 0;
    stageHasPending_ = false;
    stageNext_ = 0;
    stagedTs_ = 0;
    pendingCopyW_ = pendingCopyH_ = 0;
    useCrop_ = false;
    cropX_ = cropY_ = cropW_ = cropH_ = 0;
    scaledTex_.Reset();
    scaledRTV_.Reset();
    srcSRV_.Reset();
    srcTexForSRV_ = nullptr;
    scale_ = false;
    if (mfStarted_)
    {
        MFShutdown();
        mfStarted_ = false;
    }
}

void Recorder::WriteVideoFrame(ID3D11Texture2D* tex, long long ts100ns)
{
    if (!tex)
        return;

    // ---- 源尺寸守卫（锁外，纹理描述符只由本线程使用）----
    // 录制中途显示器分辨率变化 / 插拔显示器 / 旋转屏幕时，纹理尺寸会变，
    // 但 SinkWriter 已按旧尺寸配置。继续写会把新画面裁/补成旧尺寸（拉伸变形），
    // 且下面那条惰性重建会变成「每帧销毁并重建一张数 MB 的暂存纹理」。
    // 就地判定中止，由主循环轮询 IsSrcSizeBroken() 走标准停止流程。
    {
        D3D11_TEXTURE2D_DESC srcDesc{};
        tex->GetDesc(&srcDesc);
        const UINT evenW = srcDesc.Width & ~1u;
        const UINT evenH = srcDesc.Height & ~1u;
        if (srcW_ != 0 && (evenW != srcW_ || evenH != srcH_))
        {
            // 记下新尺寸：分段录制要按它重建编码器（照旧尺寸重建会立刻再判一次变化）
            brokenW_.store(evenW);
            brokenH_.store(evenH);
            bool expected = false;
            if (srcSizeBroken_.compare_exchange_strong(expected, true))
                LOG_ERR(L"录制中止: 画面源尺寸由 %ux%u 变为 %ux%u，编码器配置已不适用",
                        srcW_, srcH_, evenW, evenH);
            return;
        }
    }

    // 锁内判 writer_：与 Stop/Finalize 串行，消除在途写入竞态
    std::lock_guard<std::mutex> lock(mutex_);
    if (!writer_)
        return;

    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    tex->GetDevice(dev.GetAddressOf());
    if (!dev)
        return;
    dev->GetImmediateContext(ctx.GetAddressOf());
    if (!ctx)
        return;

    // 需要缩放时先把源帧画进目标尺寸纹理，后续取像素都以该纹理为准
    ID3D11Texture2D* workTex = tex;
    if (scale_)
    {
        if (!ScaleToOutput(ctx.Get(), tex))
        {
            ++videoErrTotal_;
            if (videoErrCount_ < 3)
            { ++videoErrCount_; LOG_ERR(L"视频帧缩放失败"); }
            return;
        }
        workTex = scaledTex_.Get();
    }

    D3D11_TEXTURE2D_DESC desc{};
    workTex->GetDesc(&desc);

    // 区域录制时暂存按裁剪输出尺寸建（否则每帧建一张全屏暂存），拷贝盒取裁剪区
    D3D11_TEXTURE2D_DESC stageDesc = desc;
    UINT boxX = 0, boxY = 0, copyW = 0, copyH = 0;
    if (useCrop_)
    {
        stageDesc.Width = outW_;
        stageDesc.Height = outH_;
        boxX = cropX_ < desc.Width ? cropX_ : 0;
        boxY = cropY_ < desc.Height ? cropY_ : 0;
        copyW = cropW_;
        copyH = cropH_;
        if (boxX + copyW > desc.Width) copyW = desc.Width - boxX;
        if (boxY + copyH > desc.Height) copyH = desc.Height - boxY;
        // 暂存只有 outW_×outH_，有效像素绝不能超过它：ConsumeStagedFrame 慢路径
        // 按 copyW*4 逐行写 dst（行距 = outW_*4），copyW 超过 outW_ 会写出行外，
        // 末行还会越过 MF 缓冲末尾
        copyW = min(copyW, outW_);
        copyH = min(copyH, outH_);
        if (copyW < 2 || copyH < 2)
            return;
    }
    else
    {
        copyW = min(desc.Width, outW_);
        copyH = min(desc.Height, outH_);
    }

    // 双暂存纹理（CPU 可读）惰性创建，尺寸变化时成对重建
    if (!EnsureStagingPair(dev.Get(), useCrop_ ? stageDesc : desc))
        return;

    // ---- 先读回上一帧拷进暂存的画面并送编码（stagedTs_ 是它的采集时刻）----
    // 错帧双缓冲：读的是上一帧的拷贝，GPU 已有一整帧时间完成，
    // 最普通的阻塞 Map 实际立即返回，既不占 D3D 全局锁卡 UI，
    // 也不依赖任何非常规调用形态（见 recorder.h 头部的 TDR 教训）
    if (stageHasPending_ && !ConsumeStagedFrame(ctx.Get(), pendingCopyW_, pendingCopyH_))
        return;   // 设备/编码器已不可用，本帧不再拷贝

    // ---- 再把本帧拷进另一个暂存，留给下一帧读回 ----
    // 裁剪到编码尺寸（宽高向下取偶）。在立即上下文上下命令：
    // D3D11 多线程保护下与 UI 线程并发安全，单次拷贝微秒级
    D3D11_BOX box{};
    box.left = boxX;
    box.top = boxY;
    box.front = 0;
    box.right = boxX + copyW;
    box.bottom = boxY + copyH;
    box.back = 1;
    ctx->CopySubresourceRegion(stagingTex_[stageNext_].Get(), 0, 0, 0, 0, workTex, 0, &box);
    stagedTs_ = ts100ns;
    pendingCopyW_ = copyW;
    pendingCopyH_ = copyH;
    stageHasPending_ = true;
    stageNext_ ^= 1;
}

bool Recorder::ConsumeStagedFrame(ID3D11DeviceContext* ctx, UINT copyW, UINT copyH)
{
    ID3D11Texture2D* ready = stagingTex_[stageNext_ ^ 1].Get();
    if (!ready)
    {
        // 不变量被打破（设备恢复/异常时序清过暂存）：放弃本帧而不是空指针 Map
        stageHasPending_ = false;
        return true;
    }

    const UINT dstStride = outW_ * 4;
    const SIZE_T bufLen = (SIZE_T)dstStride * outH_;

    // 阻塞 Map：上一帧的拷贝早已完成，立即返回。
    // 失败基本只剩一种原因——设备丢失（TDR / 驱动重置）
    D3D11_MAPPED_SUBRESOURCE mr{};
    HRESULT hr = ctx->Map(ready, 0, D3D11_MAP_READ, 0, &mr);
    if (FAILED(hr))
    {
        NoteDeviceLost(deviceLost_, hr);
        ++videoErrTotal_;
        if (videoErrCount_ < 3)
        { ++videoErrCount_; LOG_ERR(L"视频帧读取失败: Map 暂存纹理 (hr=0x%08lX)", hr); }
        return false;
    }

    Microsoft::WRL::ComPtr<IMFMediaBuffer> buffer;
    hr = MFCreateMemoryBuffer((DWORD)bufLen, buffer.GetAddressOf());
    if (FAILED(hr))
    {
        ctx->Unmap(ready, 0);
        stageHasPending_ = false;   // 这帧放弃，不留待下一帧重复送
        ++videoErrTotal_;
        if (videoErrCount_ < 3)
        { ++videoErrCount_; LOG_ERR(L"视频帧写入失败: MFCreateMemoryBuffer (hr=0x%08lX)", hr); }
        return true;
    }

    BYTE* dst = nullptr;
    hr = buffer->Lock(&dst, nullptr, nullptr);
    if (FAILED(hr))
    {
        ctx->Unmap(ready, 0);
        stageHasPending_ = false;
        ++videoErrTotal_;
        if (videoErrCount_ < 3)
        { ++videoErrCount_; LOG_ERR(L"视频帧写入失败: Buffer Lock (hr=0x%08lX)", hr); }
        return true;
    }

    // 显卡行距可能大于 宽*4，需按行搬运；裁剪产生的空洞填零
    const BYTE* src = (const BYTE*)mr.pData;
    if (mr.RowPitch == dstStride && copyW == outW_ && copyH == outH_)
    {
        memcpy(dst, src, bufLen);
    }
    else
    {
        memset(dst, 0, bufLen);
        for (UINT y = 0; y < copyH; ++y)
            memcpy(dst + (SIZE_T)y * dstStride,
                   src + (SIZE_T)y * mr.RowPitch, (SIZE_T)copyW * 4);
    }
    ctx->Unmap(ready, 0);
    buffer->Unlock();
    buffer->SetCurrentLength((DWORD)bufLen);

    Microsoft::WRL::ComPtr<IMFSample> sample;
    hr = MFCreateSample(sample.GetAddressOf());
    if (FAILED(hr))
    {
        stageHasPending_ = false;
        ++videoErrTotal_;
        if (videoErrCount_ < 3)
        { ++videoErrCount_; LOG_ERR(L"视频帧写入失败: MFCreateSample (hr=0x%08lX)", hr); }
        return true;
    }
    sample->AddBuffer(buffer.Get());
    // 时间戳单调化（与音频侧同一策略）：暂停恢复会前移 baseTime，而恢复瞬间处理的
    // 那帧可能采集于测量时刻之前，时间戳会比上一帧小；MF 要求样本时间严格递增，
    // 倒退会报 MF_E_INVALIDREQUEST 丢帧
    long long ts = stagedTs_;
    if (videoHasTs_ && ts <= lastVideoTs_)
        ts = lastVideoTs_ + 1;   // 1 单位 = 0.1 微秒，听/看不出来
    lastVideoTs_ = ts;
    videoHasTs_ = true;
    sample->SetSampleTime(ts);
    sample->SetSampleDuration(duration100ns_);
    hr = writer_->WriteSample(videoStream_, sample.Get());
    stageHasPending_ = false;   // 已消费（送出或放弃）
    if (FAILED(hr))
    {
        NoteDeviceLost(deviceLost_, hr);
        ++videoErrTotal_;
        if (videoErrCount_ < 3)
        {
            ++videoErrCount_;
            LOG_ERR(L"视频帧写入失败: WriteSample (hr=0x%08lX%s), 输出=%ux%u, 有效=%ux%u, 缓冲=%zu 字节, 行距=%u, ts=%lld",
                    hr, HrSuffix(hr).c_str(), outW_, outH_, copyW, copyH, bufLen, mr.RowPitch, ts);
        }
        return false;
    }
    ++videoFrames_;
    if (!videoFirstLogged_)
    {
        videoFirstLogged_ = true;
        LOG_INFO(L"视频首帧已写入 (输出=%ux%u, 有效=%ux%u, 行距=%u, 缓冲=%zu, ts=%lld)",
                 outW_, outH_, copyW, copyH, mr.RowPitch, bufLen, ts);
    }
    return true;
}

void Recorder::ReleaseDeviceResources()
{
    std::lock_guard<std::mutex> lock(mutex_);
    stagingTex_[0].Reset();
    stagingTex_[1].Reset();
    stagingW_ = stagingH_ = 0;
    stageHasPending_ = false;
    stageNext_ = 0;
    stagedTs_ = 0;
    pendingCopyW_ = pendingCopyH_ = 0;
    useCrop_ = false;
    cropX_ = cropY_ = cropW_ = cropH_ = 0;
    scaledTex_.Reset();
    scaledRTV_.Reset();
    srcSRV_.Reset();
    srcTexForSRV_ = nullptr;
    scale_ = false;
    // 着色器/采样器等"跨录制复用"的缓存同样绑定在旧设备上，一并清掉
    vs_.Reset();
    ps_.Reset();
    sampler_.Reset();
}

void Recorder::WriteAudio(const BYTE* data, UINT32 bytes, long long ts100ns, int track)
{
    if (!data || bytes == 0)
        return;

    std::lock_guard<std::mutex> lock(mutex_);
    if (!writer_ || !withAudio_)
        return;

    // 音轨归一：track 0 = 第一路（单音轨模式下就是混好的那一路），
    // track 1 = 第二路（麦克风）。单音轨模式（含双音轨建流失败后的回退）
    // 没有第二条音轨，track 1 的写入直接忽略，不报错、不计数
    if (track < 0 || track > 1)
        return;
    if (track == 1 && audioTracks_ < 2)
        return;

    const int t = track;
    const DWORD stream = audioStream_[t];
    // 日志里的轨名：单音轨模式下 track 0 就是唯一那条音频流（音轨 1）；
    // 双音轨模式下 track 0 = 系统声音（音轨 2）、track 1 = 麦克风（音轨 3）
    const wchar_t* trackName = (audioTracks_ == 2)
        ? (t == 0 ? L"系统声音(音轨2)" : L"麦克风(音轨3)")
        : L"音频(音轨1)";

    // 静音保活块与真实包可能在不同线程交错到达，时间戳必须严格递增，
    // 否则 MF WriteSample 报 MF_E_INVALIDREQUEST。用 1(0.1us) 钳住，听不出来。
    // 每条音轨各自钳位：MF 要求每条流严格递增，共用一份会让一条轨把另一条顶飞
    if (audioHasData_[t] && ts100ns <= lastAudioTs_[t])
        ts100ns = lastAudioTs_[t] + 1;

    Microsoft::WRL::ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = MFCreateMemoryBuffer(bytes, buffer.GetAddressOf());
    if (FAILED(hr))
    {
        ++audioErrTotal_[t];
        if (audioErrCount_[t] < 3)
        {
            ++audioErrCount_[t];
            LOG_ERR(L"音频写入失败[%s]: MFCreateMemoryBuffer (hr=0x%08lX)", trackName, hr);
        }
        return;
    }

    BYTE* dst = nullptr;
    hr = buffer->Lock(&dst, nullptr, nullptr);
    if (FAILED(hr))
    {
        ++audioErrTotal_[t];
        if (audioErrCount_[t] < 3)
        {
            ++audioErrCount_[t];
            LOG_ERR(L"音频写入失败[%s]: Buffer Lock (hr=0x%08lX)", trackName, hr);
        }
        return;
    }
    memcpy(dst, data, bytes);
    buffer->Unlock();
    buffer->SetCurrentLength(bytes);

    Microsoft::WRL::ComPtr<IMFSample> sample;
    hr = MFCreateSample(sample.GetAddressOf());
    if (FAILED(hr))
    {
        ++audioErrTotal_[t];
        if (audioErrCount_[t] < 3)
        {
            ++audioErrCount_[t];
            LOG_ERR(L"音频写入失败[%s]: MFCreateSample (hr=0x%08lX)", trackName, hr);
        }
        return;
    }
    sample->AddBuffer(buffer.Get());
    sample->SetSampleTime(ts100ns);
    hr = writer_->WriteSample(stream, sample.Get());
    if (FAILED(hr))
    {
        ++audioErrTotal_[t];
        if (audioErrCount_[t] < 3)
        {
            ++audioErrCount_[t];
            LOG_ERR(L"音频写入失败[%s]: WriteSample (hr=0x%08lX%s), bytes=%u, ts=%lld",
                    trackName, hr, HrSuffix(hr).c_str(), bytes, ts100ns);
        }
        return;
    }
    ++audioBlocks_[t];
    lastAudioTs_[t] = ts100ns;
    audioHasData_[t] = true;
    if (!audioFirstLogged_[t])
    {
        audioFirstLogged_[t] = true;
        LOG_INFO(L"%s 首块已写入 (bytes=%u, ts=%lld)", trackName, bytes, ts100ns);
    }
}
