#pragma once
// Media Foundation SinkWriter 封装：BGRA 纹理 -> H.264 / HEVC / AV1 编码 + AAC，输出 MP4
// （可选 fMP4 分片容器，见 Init 的 fragmented 参数）
// 时间戳统一 100ns 单位（QPC 基准，与音频一致）
// 视频采用系统内存写入路径：GPU 纹理 -> staging 暂存纹理 -> CPU 缓冲。
// 不使用 MF_SINK_WRITER_D3D_MANAGER（GPU 纹理直写在 AMD 硬编上会
// WriteSample E_INVALIDARG / MF_E_HW_MFT_FAILED_START_STREAMING）。
// 回读约定（重要，曾致 TDR，详见 AGENTS.md 踩坑记录）：
//   1. 拷贝一律走立即上下文，绝不用延迟上下文（CreateDeferredContext /
//      ExecuteCommandList 以 60fps 回放会触发 AMD 驱动内部错误）；
//   2. 双暂存错帧回读：本帧只拷贝，读的是上一帧的拷贝（GPU 已有一帧
//      时间完成），因此用最普通的阻塞 Map 即可立即返回，既不占住
//      D3D 全局锁卡 UI，也不需要 DO_NOT_WAIT 轮询。
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
#include <mutex>
#include <atomic>
#include <string>

// 探测系统首个硬件视频编码器名称（空 = 无硬编）。
// 独立成自由函数以便界面在开始录制前展示硬件编码能力。
// 注意：这是「H.264 硬件编码器」的探测结果，仅用于界面文案；
// HEVC/AV1 的可用性请用 ProbeCodecSupport（不同格式的 MFT 互相独立，
// 本机可能 H.264 有硬编而 AV1 只有软编）
std::wstring ProbeHardwareEncoderName();

// 视频编码格式（Settings::videoCodec 取值；新值只能追加，数值会写进 settings.json）
enum RecVideoCodec
{
    RecCodecH264 = 0,   // H.264 / AVC：兼容性最好（默认）
    RecCodecHevc = 1,   // H.265 / HEVC：同画质体积约小 30~50%
    RecCodecAv1  = 2,   // AV1：体积最小，对编码器/播放器要求最高
    RecCodecCount = 3
};

// 各编码格式的可用性（UI 据此置灰下拉项；只探测 MFT，不启动录制、不建文件）
struct CodecSupport
{
    bool         available[RecCodecCount] = { true, false, false };
    std::wstring encoderName[RecCodecCount];   // 空 = 不可用
};
// 枚举 MFT_CATEGORY_VIDEO_ENCODER 探测 H.264 / HEVC / AV1 编码器。
// allowHardware=false 时只枚举软件编码器（与 Recorder::Init 的 hwEncode=false 同义）；
// allowHardware=true 时先找硬件 MFT，找不到再找软件 MFT（available 表示「任一可编」）。
// 自配 MFStartup/MFShutdown，可在任意线程调用（不要求调用方已启动 MF）。
CodecSupport ProbeCodecSupport(bool allowHardware);

class Recorder
{
public:
    ~Recorder();

    // 创建 MP4 文件并开始写入。
    // srcW/srcH = 捕获源尺寸；outW/outH = 期望编码尺寸（宽高内部向下取偶）。
    // 目标尺寸小于源尺寸时启用 GPU 缩放（立即上下文 + 全屏三角形线性采样；
    // 严禁延迟上下文，见文件头的 TDR 教训）；
    // 缩放不可用会自动退回源尺寸录制。
    // crop = 区域录制的源像素矩形（相对捕获帧左上角，右/下不含）：
    //   非空时 outW/outH 被忽略，按裁剪区原分辨率录制（向下取偶），不做 GPU 缩放。
    // hwEncode=false 时禁止硬件变换（纯软件编码）；
    // audioBitrateKbps <= 0 时按 192 kbps 处理。
    // gopSeconds = 关键帧间隔（秒），内部钳到 1..10，默认 2；
    //   实际生效的帧数（fps * gopSeconds）会打进日志，编码器不认该属性时走默认。
    // dualAudio = true 时建两条 AAC 音轨（视频仍是流 0 / 音轨 1：
    //   音轨 2 = 系统声音，音轨 3 = 麦克风），两条流用同一套 48kHz/双声道/16bit
    //   输出与输入类型，码率同 audioBitrateKbps。
    //   双音轨任一条流的 AddStream / SetInputMediaType / BeginWriting 失败时，
    //   内部会清掉 writer_ 并按单音轨重建（记 WARN），绝不让双音轨失败拖垮录制。
    // videoCodec = RecVideoCodec；该格式在本机没有可用编码器时 Init 失败并填 err，
    //   调用方（main.cpp）负责回退 H.264 并把实际使用的格式反馈给用户。
    // fragmented = true 时以 MFTranscodeContainerType_FMPEG4 建容器（崩溃容忍），
    //   个别老播放器不认，默认 false。
    bool Init(ID3D11Device* device, const wchar_t* path,
              UINT srcW, UINT srcH, UINT outW, UINT outH,
              UINT fps, UINT bitrateMbps, bool withAudio,
              bool hwEncode, int audioBitrateKbps, std::wstring& err,
              const RECT* crop = nullptr, int gopSeconds = 2, bool dualAudio = false,
              int videoCodec = 0, bool fragmented = false);
    // 结束并 Finalize（可能阻塞数秒）。之后可再次 Init 录制新文件。
    void Stop();
    // GPU 设备丢失后由主循环调用（须在非录制/非保存态）：清掉所有绑定在
    // 旧设备上的缓存资源（暂存/缩放/着色器/采样器），下次 Init 按需重建。
    // 设备重建成功能让后续录制回到干净状态
    void ReleaseDeviceResources();

    void WriteVideoFrame(ID3D11Texture2D* tex, long long ts100ns);
    // 按音轨写入 PCM（统一 48kHz / 双声道 / 16bit）。
    // track = 0：单音轨模式下即混好的那一路；双音轨模式下是系统声音（音轨 2）。
    // track = 1：麦克风（音轨 3）；单音轨模式下没有第二路音轨，该写入被直接忽略。
    // 每条音轨各自维护时间戳单调化，两条轨互不拖累（MF 要求每条流严格递增）
    void WriteAudio(const BYTE* data, UINT32 bytes, long long ts100ns, int track = 0);

    bool     IsRecording() const { return writer_ != nullptr; }
    // 是否建了音频流（单音轨与双音轨都为 true，语义与改动前一致）
    bool     HasAudio()    const { return withAudio_; }
    // 本次录制实际是否双音轨：请求了 dualAudio 但建流失败回退单音轨时为 false。
    // 调用方据此决定 track 1 是否还需要继续送数据
    bool     HasDualAudio() const { return dualAudio_; }
    // 本次录制实际是否 fMP4 分片容器：请求了 fragmented 但该组合建流失败时
    // （实测 HEVC + fMP4 必失败）内部已退回标准 MP4，这里返回实际值
    bool     IsFragmented() const { return fragmented_; }
    // 录制过程中画面源尺寸是否发生变化（切分辨率 / 插拔显示器 / 旋转屏幕）。
    // 一旦置位即不再写入任何帧，调用方应立刻走标准停止流程并告知用户
    bool     IsSrcSizeBroken() const { return srcSizeBroken_.load(); }
    // 尺寸变化时「新的」源尺寸（偶数化后）。分段录制据此按新尺寸重建编码器：
    // 若照 SourceSize() 拿旧尺寸重建，新片会立刻再被判一次尺寸变化，无限切分片
    bool     BrokenSourceSize(UINT& w, UINT& h) const
    {
        w = brokenW_.load();
        h = brokenH_.load();
        return w > 0 && h > 0;
    }
    // GPU 设备是否已丢失（TDR/驱动重置）。视频写入会因此静默失败，
    // 调用方必须立刻停止录制并提示用户重启，否则只会得到残缺文件
    bool     IsDeviceLost()    const { return deviceLost_.load(); }
    // 探测到的硬件编码器名（空 = 无硬编，或本次录制关闭了硬件加速）
    const std::wstring& EncoderName() const { return encoderName_; }
    // 本次录制开始时记录的（偶数）源尺寸：分段切换时用它按新尺寸重建编码器
    UINT    SourceSize(UINT& w, UINT& h) const { w = srcW_; h = srcH_; return w > 0 && h > 0; }
    UINT    Width()  const { return outW_; }
    UINT    Height() const { return outH_; }

private:
    void StopLocked();   // 需持有 mutex_ 调用
    // 建 SinkWriter 并按需建流（视频 + 1~2 条音频），成功后已 BeginWriting。
    // dualAudio=true 时建两条 AAC 音轨（audioStream_[0]=系统声音、[1]=麦克风）。
    // 视频输出 subtype 取 videoCodec_（H.264/HEVC/AV1），fragmented_ 时容器为 fMP4。
    // 失败时把 writer_ 清掉、写 err 并返回失败的 HRESULT，
    // 由 Init 决定是否以 dualAudio=false 再调一次（回退单音轨）。
    // 需持有 mutex_ 调用
    HRESULT CreateWriterLocked(const wchar_t* path, bool dualAudio,
                               UINT bitrateMbps, int audioBitrateKbps, std::wstring& err);
    // 把双暂存里还压着的最后一帧刷进编码器（Stop/Finalize 前调用，需持有 mutex_）。
    // 不刷则尾部恒丢一帧，且音频尾比视频长一截
    bool FlushPendingFrame();
    // ---- 分辨率缩放 ----
    bool SetupScaler(ID3D11Device* device);          // 目标纹理/RTV/着色器/采样器
    bool ScaleToOutput(ID3D11DeviceContext* imm, ID3D11Texture2D* src);
    // 读回并送编码暂存中待处理的那帧。copyW/H = 本次拷贝进暂存的有效像素
    // （区域录制时小于输出尺寸，其余填零）。返回 false = 设备/编码器已不可用，
    // 调用方应放弃本帧后续写入。无论成败，待处理帧都视为已消费
    bool ConsumeStagedFrame(ID3D11DeviceContext* ctx, UINT copyW, UINT copyH);
    // 确保双暂存纹理按 desc 尺寸就绪（惰性创建，尺寸变化时成对重建）
    bool EnsureStagingPair(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& desc);

    Microsoft::WRL::ComPtr<IMFSinkWriter> writer_;
    std::mutex mutex_;   // 串行化 Write*/Stop：消除停止录制时与在途写入的竞态
    DWORD videoStream_ = 0;
    // 每条音轨在 SinkWriter 里的流索引：单音轨只用 audioStream_[0]（= 1）；
    // 双音轨时 audioStream_[0] = 系统声音（= 1）、audioStream_[1] = 麦克风（= 2）
    DWORD audioStream_[2] = { 1, 2 };
    UINT  outW_ = 0, outH_ = 0;
    UINT  srcW_ = 0, srcH_ = 0;      // 录制开始时的偶数源尺寸，用于检测中途变化
    std::atomic<bool> srcSizeBroken_{ false };
    std::atomic<UINT> brokenW_{ 0 }, brokenH_{ 0 };   // 检测到尺寸变化时的新尺寸
    std::atomic<bool> deviceLost_{ false };   // GPU 设备丢失（TDR/驱动重置）
    // 系统内存写入路径的双暂存纹理（CPU 可读），尺寸变化时成对重建。
    // 错帧使用：本帧拷进 stageNext_，读回的是上一帧拷进 stageNext_^1 的那份
    Microsoft::WRL::ComPtr<ID3D11Texture2D> stagingTex_[2];
    UINT  stagingW_ = 0, stagingH_ = 0;
    int   stageNext_ = 0;                 // 下一帧拷贝目标缓冲（0/1 交替）
    bool  stageHasPending_ = false;       // stagingTex_[stageNext_^1] 有上一帧待读
    long long stagedTs_ = 0;              // 待读那帧的采集时间戳
    UINT  pendingCopyW_ = 0, pendingCopyH_ = 0;  // 待读那帧的有效像素（区域录制时 < 输出尺寸）
    // 区域裁剪（源像素坐标，右/下不含）：启用时 outW/H 即裁剪区偶数尺寸，不做 GPU 缩放
    bool  useCrop_ = false;
    UINT  cropX_ = 0, cropY_ = 0, cropW_ = 0, cropH_ = 0;
    // 分辨率缩放（目标小于源时启用）
    bool  scale_ = false;
    Microsoft::WRL::ComPtr<ID3D11Texture2D>        scaledTex_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> scaledRTV_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srcSRV_;
    ID3D11Texture2D* srcTexForSRV_ = nullptr;   // srcSRV_ 对应纹理（捕获纹理会复用，按指针缓存）
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader>  ps_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
    UINT  fps_ = 60;
    bool  withAudio_ = false;
    // ---- 双音轨与关键帧间隔（GOP）----
    bool   dualAudio_ = false;   // 本次录制实际是否双音轨（请求了但回退后为 false）
    int    audioTracks_ = 0;     // 实际音频流条数：0=无音频, 1=单音轨, 2=双音轨
    int    gopSeconds_ = 2;      // 请求的关键帧间隔（秒，已钳到 1..10）
    UINT32 gopFrames_ = 0;       // 实际生效的关键帧间隔（帧）；0 = 编码器不接受该属性，走默认
    bool  hwEncode_ = true;   // 本次是否允许硬件加速编码
    // ---- 编码格式与容器（Init 的两个新参数）----
    int   videoCodec_ = RecCodecH264;   // 已归一化的编码格式（非法值在 Init 里按 H.264）
    bool  fragmented_ = false;          // 本次是否用 fMP4 分片容器
    bool  mfStarted_ = false;   // MFStartup 是否由本对象发起（配对 Shutdown）
    long long duration100ns_ = 0;   // 单帧时长
    std::wstring encoderName_;
    // 日志标记：首帧记一条，错误记前 3 条（避免 60fps 刷屏）
    bool videoFirstLogged_ = false;
    bool audioFirstLogged_[2] = { false, false };
    int  videoErrCount_ = 0;
    int  audioErrCount_[2] = { 0, 0 };     // 已打印的错误数（每条音轨各自计数）
    int  videoErrTotal_ = 0;
    int  audioErrTotal_[2] = { 0, 0 };     // 错误总数（Stop 时按音轨汇报）
    long long videoFrames_ = 0;
    long long audioBlocks_[2] = { 0, 0 };  // 成功写入计数（每条音轨各自计数）
    // 每条音轨各自的最大时间戳（单调化用，防静音保活与真实包竞态倒退）。
    // 绝不能两条轨共用一个变量：MF 要求每条流各自严格递增，
    // 共用会让相位靠前的一条把另一条的时间戳一路顶飞
    long long lastAudioTs_[2] = { 0, 0 };
    bool audioHasData_[2] = { false, false };
    long long lastVideoTs_ = 0;   // 已写入视频的最大时间戳（单调化用，防暂停恢复后时间戳倒退）
    bool videoHasTs_ = false;
};
