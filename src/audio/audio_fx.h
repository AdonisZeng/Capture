#pragma once
// 麦克风音频增强链（P2）：高通 -> 噪声门 -> AGC -> 回声抑制
//
// 只处理麦克风那一路（系统声音是回放的原始信号，不应加工）。
// 输入输出都是统一的 48kHz / 双声道 / int16 交错 PCM（与 AudioCapture 输出一致），
// 原地处理，不改变字节数，也不改变时间戳（时间戳偏移由调用方在写入前加）。
//
// 为什么不做真正的 AEC（自适应回声消除）：真正的 AEC 需要系统声音与麦克风
// 采样级对齐的参考信号，而本项目的两路 WASAPI 采集各自独立到达、时间戳还可能
// 被设备时钟修正，做出来的 AEC 只会更糟。这里做的是**半双工侧链衰减**：
// 系统声音能量高时把麦克风压低（带 hangover），能显著减少外放时的回灌啸叫，
// 且不会引入对不齐导致的失真。UI 文案必须如实写「回声抑制」，不能写「回声消除」。
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <atomic>

class AudioFx
{
public:
    // 采样率/声道固定为 48000 / 2（AudioCapture 的契约），参数仅用于自检与日志
    void Configure(int sampleRate, int channels);
    // 每次录制开始前复位滤波器状态与增益（分段录制换片时也要调）
    void Reset();
    void SetEnabled(bool agc, bool denoise, bool echoSuppress);

    // 系统声音参考（回声抑制的侧链能量）。在系统声音采集线程调用，
    // 只做能量统计并存进原子量，不参与混音；与 ProcessMic 之间无需加锁。
    // 超过 kRefStaleMs 没有新参考时，ProcessMic 视为「无参考」不衰减。
    void PushSystemRef(const BYTE* data, UINT32 bytes);
    // 处理一块麦克风 PCM（原地）。回声抑制使用最近一次 PushSystemRef 的能量。
    void ProcessMic(BYTE* data, UINT32 bytes);

    // 当前 AGC 增益（千分比，1000 = 0dB），供 UI/日志观察
    int LastGainPermille() const { return gainPermille_; }
    // 回声抑制当前衰减量（千分比，1000 = 不衰减）
    int LastEchoAttenPermille() const { return echoAttenPermille_; }

private:
    // 契约：超过该时长没有新的系统声音参考，ProcessMic 视为「无参考」不衰减
    static constexpr int kRefStaleMs = 300;
    static constexpr int kMaxChannels = 2;

    // 二阶高通（转置直接 II 型）每声道独立状态
    struct BiquadState
    {
        double z1 = 0.0;
        double z2 = 0.0;
    };

    // 每块一次：读侧链能量快照 -> 回声抑制目标增益（含 300ms hangover）
    void UpdateEcho();

    int  sampleRate_ = 48000;
    int  channels_   = 2;
    bool agc_          = true;
    bool denoise_      = true;
    bool echoSuppress_ = true;

    BiquadState hp_[kMaxChannels];
    double hpB0_ = 0.0, hpB1_ = 0.0, hpB2_ = 0.0, hpA1_ = 0.0, hpA2_ = 0.0;

    // 平滑系数（Configure 时按采样率算一次）
    double gateAttackK_  = 1.0, gateReleaseK_ = 1.0;
    double agcK_         = 1.0;
    double echoAttackK_  = 1.0, echoReleaseK_ = 1.0;

    double agcTargetRms_ = 0.125;   // -18dBFS
    double agcFloorRms_  = 0.001;   // -60dBFS
    double agcGain_      = 1.0;
    double gateGain_     = 1.0;

    double echoGain_       = 1.0;
    double echoTargetGain_ = 1.0;
    double echoHoldDb_     = 0.0;
    int    echoHangFrames_ = 0;
    int    echoBlockFrames_ = 0;    // 上一块麦克风帧数（hangover 按块推进）

    // 系统声音侧链快照：系统声音线程写、麦克风线程读，只用原子量，无锁
    std::atomic<int>       refDbCentis_{ -10000 };   // 侧链块 RMS 的 dBFS×100
    std::atomic<ULONGLONG> refTick_{ 0 };            // 最后一次 PushSystemRef 的墙钟

    // 可观测值（UI/日志可能跨线程读，故用原子）
    std::atomic<int> gainPermille_{ 1000 };
    std::atomic<int> echoAttenPermille_{ 1000 };
};
