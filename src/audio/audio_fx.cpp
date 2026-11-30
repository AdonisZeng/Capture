#include "audio_fx.h"

#include <cmath>

// ============================================================================
// AudioFx —— 麦克风增强链（P2-B）
//
// 处理顺序（与 audio_fx.h 的契约一致）：
//   高通(80Hz 二阶 Butterworth) -> 噪声门 -> AGC -> 回声抑制(半双工侧链) -> 软限幅
//
// **回声抑制不是回声消除（AEC），不要在任何文案里写成「回声消除」**：
//   本项目的系统声音与麦克风是两路独立的 WASAPI 采集，各自独立到达、时间戳还可能
//   被设备时钟修正，拿不到采样级对齐的参考信号；硬做自适应滤波只会引入对不齐的
//   失真。这里做的是**半双工侧链衰减**：系统声音能量高时按比例把麦克风压低
//   （最多 -18dB，带 300ms hangover），外放时能显著减少回灌与啸叫；代价是
//   「系统在响的时候麦克风变小」，这是有意为之。
//
// 侧链为什么要走 PushSystemRef 的原子快照（而不是给 ProcessMic 传参考指针）：
//   两路采集跑在各自的采集线程里（audio.h 的 DataFn 回调），同一时刻到达的
//   麦克风块与系统声音块在时间窗上并不对齐，也没有共享的块边界；把指针传过去
//   既拿不到「同一块」的参考，又要跨线程同步生命周期。改成系统声音线程只把
//   块能量（dBFS×100）与墙钟写进两个原子量，麦克风线程每块读一次快照，
//   无锁、无分配，且天然容忍两路速率不一致（重复/丢失参考块都只是快照略旧）。
//   超过 kRefStaleMs 没有新参考就视为「无参考」，不衰减（契约要求）。
//
// 实时安全（只在音频采集线程调用）：
//   - 无堆分配、无锁、无 IO、无日志（可观测值走 LastGainPermille /
//     LastEchoAttenPermille，刷日志是调用方的事，本文件一行日志都不写）；
//   - 高通状态用 double，每块结束把可忽略的残留归零，避免次正规数拖慢实时线程。
//
// 算法参数（以 48kHz 为基准，Configure 按实际采样率重算系数）：
//   高通     80Hz / Q=0.7071（二阶 Butterworth，-12dB/oct），每声道独立状态；
//            作用：去直流、去桌面/手持低频轰鸣；
//   噪声门   阈值 -50dBFS，6dB 软拐点（-56..-50dBFS 线性过渡，不硬切），
//            attack 5ms / release 150ms（快开慢关，避免「呼吸」感），门底全关；
//   AGC      目标 -18dBFS，增益 0.25x..8x，时间常数 200ms，块级测 RMS；
//            噪声门没开够（< 0.95）或输入低于 -60dBFS 时不更新增益，
//            否则 AGC 会把门衰减后的底噪重新放大成「嘶——」；
//   回声抑制 侧链 RMS：-45dBFS 起衰减，-6dBFS 时到 -18dB 上限；hangover 300ms，
//            attack 30ms / release 120ms；无参考/参考过期时**立即**归 1.0；
//   软限幅   拐点 0.95（-0.45dBFS）以下完全透明，以上按 tanh 压到 1.0 以内，
//            保证 AGC 最大 8x 增益也不会削波/回绕。
//
// 三个开关（SetEnabled）分别旁路 AGC / 降噪 / 回声抑制；其中「降噪」同时管高通与
// 噪声门（两者同属降噪环节，契约只给了三个开关，这样「全关」= 近似直通）。
// ============================================================================

namespace
{
constexpr double kPi = 3.14159265358979323846;
constexpr double kInt16ToNorm = 1.0 / 32768.0;   // int16 -> [-1,1)
constexpr double kNormToInt16 = 32768.0;

// ---- 高通（去直流 / 低频轰鸣）----
constexpr double kHpfHz = 80.0;
constexpr double kHpfQ = 0.7071067811865476;     // 二阶 Butterworth

// ---- 噪声门 ----
constexpr double kGateOpenDb = -50.0;            // 门完全打开的阈值
constexpr double kGateKneeDb = 6.0;              // 软拐点宽度：-56..-50dBFS 线性过渡
constexpr double kGateAttackSec = 0.005;         // 5ms
constexpr double kGateReleaseSec = 0.150;        // 150ms（慢关，避免呼吸感）

// ---- AGC ----
constexpr double kAgcTargetDb = -18.0;
constexpr double kAgcMinGain = 0.25;
constexpr double kAgcMaxGain = 8.0;
constexpr double kAgcTauSec = 0.200;
constexpr double kAgcFloorDb = -60.0;            // 低于此电平不更新增益
constexpr double kAgcGateOpenLevel = 0.95;       // 门开到此比例以上才允许 AGC 更新

// ---- 回声抑制（半双工侧链）----
constexpr double kEchoOnsetDb = -45.0;           // 侧链低于此值不衰减
constexpr double kEchoFullDb = -6.0;             // 侧链到 -6dBFS 时达上限
constexpr double kEchoMaxDb = 18.0;              // 最多 -18dB
constexpr double kEchoHangSec = 0.300;           // 300ms hangover
constexpr double kEchoAttackSec = 0.030;         // 30ms（压下去要快）
constexpr double kEchoReleaseSec = 0.120;        // 120ms（hangover 结束后才走这里）

// ---- 软限幅 ----
constexpr double kSoftKnee = 0.95;               // -0.45dBFS

inline double ClampD(double v, double lo, double hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

// 线性幅度 -> dBFS（下限保护，避免 log10(0)）
inline double LinToDb(double lin)
{
    return 20.0 * std::log10(lin > 1e-9 ? lin : 1e-9);
}

inline double DbToLin(double db)
{
    return std::pow(10.0, db / 20.0);
}

// 一阶平滑时间常数 -> 每样本系数；tau <= 0 表示立即到位
inline double SmoothCoef(double tauSec, double sr)
{
    if (tauSec <= 0.0 || sr <= 0.0)
        return 1.0;
    return 1.0 - std::exp(-1.0 / (tauSec * sr));
}

// 软限幅：|x| <= kSoftKnee 完全透明；以上按 tanh 曲线压到 1.0 以内（不会回绕成尖刺）
inline double SoftLimit(double x)
{
    const double a = std::fabs(x);
    if (a <= kSoftKnee)
        return x;
    const double t = (a - kSoftKnee) / (1.0 - kSoftKnee);
    const double y = kSoftKnee + (1.0 - kSoftKnee) * std::tanh(t);
    return x < 0.0 ? -y : y;
}
}   // namespace

void AudioFx::Configure(int sampleRate, int channels)
{
    // 契约恒为 48000/双声道；接受 1 声道只是为了自检方便，其余一律按 2 处理
    sampleRate_ = (sampleRate >= 8000 && sampleRate <= 384000) ? sampleRate : 48000;
    channels_ = (channels == 1) ? 1 : 2;

    gateAttackK_ = SmoothCoef(kGateAttackSec, sampleRate_);
    gateReleaseK_ = SmoothCoef(kGateReleaseSec, sampleRate_);
    agcK_ = SmoothCoef(kAgcTauSec, sampleRate_);
    echoAttackK_ = SmoothCoef(kEchoAttackSec, sampleRate_);
    echoReleaseK_ = SmoothCoef(kEchoReleaseSec, sampleRate_);

    agcTargetRms_ = DbToLin(kAgcTargetDb);
    agcFloorRms_ = DbToLin(kAgcFloorDb);

    // RBJ 二阶高通（Q=0.7071 即 Butterworth）。系数只在 Configure 里算，
    // ProcessMic 只做乘加，实时线程里没有三角函数
    const double w0 = 2.0 * kPi * kHpfHz / (double)sampleRate_;
    const double cosw = std::cos(w0);
    const double sinw = std::sin(w0);
    const double alpha = sinw / (2.0 * kHpfQ);
    const double a0 = 1.0 + alpha;
    hpB0_ = (1.0 + cosw) * 0.5 / a0;
    hpB1_ = -(1.0 + cosw) / a0;
    hpB2_ = (1.0 + cosw) * 0.5 / a0;
    hpA1_ = -2.0 * cosw / a0;
    hpA2_ = (1.0 - alpha) / a0;

    Reset();
}

void AudioFx::Reset()
{
    for (int c = 0; c < kMaxChannels; ++c)
        hp_[c] = BiquadState{};
    // 门从「开」开始：Configure/Reset 之后若第一块是静音，门会在 ~80ms 内关掉；
    // 反过来从「关」开始的话，一旦调用方忘了 Configure，整条麦克风会被静音成 0
    gateGain_ = 1.0;
    agcGain_ = 1.0;
    echoGain_ = 1.0;
    echoTargetGain_ = 1.0;
    echoHoldDb_ = 0.0;
    echoHangFrames_ = 0;
    echoBlockFrames_ = 0;
    refTick_.store(0, std::memory_order_relaxed);
    gainPermille_.store(1000, std::memory_order_relaxed);
    echoAttenPermille_.store(1000, std::memory_order_relaxed);
    // 参考快照也一并作废（契约要求 Reset 清全部状态）：tick 置 0 后 ProcessMic 视为
    // 「无参考」，不会带着上一段录制残留的衰减进新片。系统声音线程可能同时在写它，
    // 这里只是原子 store，最坏情况是丢掉一块参考（下一块 Push 会补上）
}

void AudioFx::SetEnabled(bool agc, bool denoise, bool echoSuppress)
{
    agc_ = agc;
    denoise_ = denoise;
    echoSuppress_ = echoSuppress;

    // 关掉某环节时把它的状态归位：重新打开时从干净状态起步，避免残留增益造成跳变
    if (!denoise_)
    {
        for (int c = 0; c < kMaxChannels; ++c)
            hp_[c] = BiquadState{};
        gateGain_ = 1.0;
    }
    if (!agc_)
    {
        agcGain_ = 1.0;
        gainPermille_.store(1000, std::memory_order_relaxed);
    }
    if (!echoSuppress_)
    {
        echoGain_ = 1.0;
        echoTargetGain_ = 1.0;
        echoHoldDb_ = 0.0;
        echoHangFrames_ = 0;
        echoAttenPermille_.store(1000, std::memory_order_relaxed);
    }
}

// 系统声音线程：只统计能量并写原子快照。无分配、无锁、无日志。
void AudioFx::PushSystemRef(const BYTE* data, UINT32 bytes)
{
    const int frameBytes = channels_ * 2;
    if (!data || bytes < (UINT32)frameBytes)
        return;

    const UINT32 n = bytes / 2;   // 参考块与麦克风同格式：int16 交错
    const INT16* ref = reinterpret_cast<const INT16*>(data);
    double sumSq = 0.0;
    for (UINT32 i = 0; i < n; ++i)
    {
        const double v = (double)ref[i] * kInt16ToNorm;
        sumSq += v * v;
    }
    const double rms = std::sqrt(sumSq / (double)n);
    const double db = LinToDb(rms);

    // dBFS×100 存整数：精度 0.01dB，远小于人耳可辨的 0.5dB
    int centis = (int)std::lrint(db * 100.0);
    if (centis < -10000)
        centis = -10000;
    else if (centis > 0)
        centis = 0;
    refDbCentis_.store(centis, std::memory_order_relaxed);
    refTick_.store(GetTickCount64(), std::memory_order_relaxed);
}

// 每块一次：读侧链能量快照 -> 回声抑制目标增益（含 300ms hangover）
void AudioFx::UpdateEcho()
{
    const ULONGLONG tick = refTick_.load(std::memory_order_relaxed);
    const ULONGLONG now = GetTickCount64();
    const bool fresh = tick != 0 && now >= tick && (now - tick) <= (ULONGLONG)kRefStaleMs;

    if (!echoSuppress_ || !fresh)
    {
        // 契约：无参考（从未推过 / 已过期 / 功能关闭）时衰减立即归 1.0，不走 hangover
        echoGain_ = 1.0;
        echoTargetGain_ = 1.0;
        echoHoldDb_ = 0.0;
        echoHangFrames_ = 0;
        echoAttenPermille_.store(1000, std::memory_order_relaxed);
        return;
    }

    const double db = (double)refDbCentis_.load(std::memory_order_relaxed) / 100.0;

    // 侧链越大衰减越深：-45dBFS 起，-6dBFS 到 -18dB 上限
    double attenDb = 0.0;
    if (db > kEchoOnsetDb)
        attenDb = (db - kEchoOnsetDb) * (kEchoMaxDb / (kEchoFullDb - kEchoOnsetDb));
    attenDb = ClampD(attenDb, 0.0, kEchoMaxDb);

    if (attenDb >= echoHoldDb_)
    {
        // 侧链更强：立刻跟到新深度，并重新武装 300ms hangover
        echoHoldDb_ = attenDb;
        echoHangFrames_ = (int)(kEchoHangSec * (double)sampleRate_);
    }
    else if (echoHangFrames_ > 0)
    {
        // 侧链变弱但还在 hangover 内：保持上一次的深度，避免系统声音的间隙里
        // 麦克风一开一合（那是典型的「抽气」感）
        echoHangFrames_ -= echoBlockFrames_;
        if (echoHangFrames_ < 0)
            echoHangFrames_ = 0;
    }
    else
    {
        // hangover 结束：跟随当前能量，由应用端的 release 平滑收尾
        echoHoldDb_ = attenDb;
    }

    echoTargetGain_ = DbToLin(-echoHoldDb_);
}

void AudioFx::ProcessMic(BYTE* data, UINT32 bytes)
{
    // 侧链先更新：即使本块没有麦克风数据（采集端偶发丢块），hangover 也按块推进
    UpdateEcho();

    const int frameBytes = channels_ * 2;
    if (!data || bytes < (UINT32)frameBytes)
        return;

    const UINT32 frames = bytes / (UINT32)frameBytes;
    const UINT32 samples = frames * (UINT32)channels_;
    INT16* pcm = reinterpret_cast<INT16*>(data);
    echoBlockFrames_ = (int)frames;

    // ---- 块级 RMS（噪声门与 AGC 共用）----
    double sumSq = 0.0;
    for (UINT32 i = 0; i < samples; ++i)
    {
        const double v = (double)pcm[i] * kInt16ToNorm;
        sumSq += v * v;
    }
    const double rms = std::sqrt(sumSq / (double)samples);

    // ---- 噪声门目标：dB 域软拐点，-56..-50dBFS 之间线性过渡 ----
    double gateTarget = 1.0;
    if (denoise_)
    {
        const double db = LinToDb(rms);
        if (db >= kGateOpenDb)
            gateTarget = 1.0;
        else if (db <= kGateOpenDb - kGateKneeDb)
            gateTarget = 0.0;
        else
            gateTarget = (db - (kGateOpenDb - kGateKneeDb)) / kGateKneeDb;
    }

    // ---- AGC 目标 ----
    // 只在「门基本打开 + 信号高于底噪」时更新：否则门压掉的底噪会被 AGC 重新
    // 放大（实测那是最容易被误当成「降噪没生效」的形态）
    double agcTarget = agcGain_;
    if (agc_ && gateGain_ >= kAgcGateOpenLevel)
    {
        const double gatedRms = rms * (denoise_ ? gateGain_ : 1.0);
        if (gatedRms > agcFloorRms_)
            agcTarget = ClampD(agcTargetRms_ / gatedRms, kAgcMinGain, kAgcMaxGain);
    }

    const double echoTarget = echoSuppress_ ? echoTargetGain_ : 1.0;

    // ---- 逐样本处理 ----
    for (UINT32 f = 0; f < frames; ++f)
    {
        // 三个增益都按样本做一阶平滑（块边界无台阶，不会有 zipper noise）
        if (denoise_)
        {
            const double k = (gateTarget > gateGain_) ? gateAttackK_ : gateReleaseK_;
            gateGain_ += (gateTarget - gateGain_) * k;
        }
        if (agc_)
            agcGain_ += (agcTarget - agcGain_) * agcK_;
        if (echoSuppress_)
        {
            const double k = (echoTarget < echoGain_) ? echoAttackK_ : echoReleaseK_;
            echoGain_ += (echoTarget - echoGain_) * k;
        }

        const double gain = (denoise_ ? gateGain_ : 1.0) *
                            (agc_ ? agcGain_ : 1.0) *
                            (echoSuppress_ ? echoGain_ : 1.0);

        for (int c = 0; c < channels_; ++c)
        {
            const UINT32 idx = f * (UINT32)channels_ + (UINT32)c;
            double x = (double)pcm[idx] * kInt16ToNorm;

            if (denoise_)
            {
                // 转置直接 II 型二阶高通（每声道独立状态）
                BiquadState& st = hp_[c];
                const double y = hpB0_ * x + st.z1;
                st.z1 = hpB1_ * x - hpA1_ * y + st.z2;
                st.z2 = hpB2_ * x - hpA2_ * y;
                x = y;
            }

            x *= gain;
            x = SoftLimit(x);

            double y = x * kNormToInt16;
            // 软限幅已保证 |x| < 1，这里只是防御性钳位（绝不产生 int16 回绕）
            if (y > 32767.0)
                y = 32767.0;
            else if (y < -32768.0)
                y = -32768.0;
            pcm[idx] = (INT16)std::lrint(y);
        }
    }

    // 反常数化：长时间静音后高通状态会衰减到极小值，进入次正规数区间会拖慢实时线程
    if (denoise_)
    {
        for (int c = 0; c < channels_; ++c)
        {
            if (std::fabs(hp_[c].z1) < 1e-20)
                hp_[c].z1 = 0.0;
            if (std::fabs(hp_[c].z2) < 1e-20)
                hp_[c].z2 = 0.0;
        }
    }

    gainPermille_.store((int)std::lrint((agc_ ? agcGain_ : 1.0) * 1000.0),
                        std::memory_order_relaxed);
    echoAttenPermille_.store((int)std::lrint((echoSuppress_ ? echoGain_ : 1.0) * 1000.0),
                             std::memory_order_relaxed);
}
