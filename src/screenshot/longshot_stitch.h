#pragma once
// 长截屏拼接核心：位移检测 + 逐帧追加 + 静止列填充。
//
// 纯算法、无 Win32 依赖（只用 ImageBGRA 这个纯数据结构），因此可以拿合成数据
// 直接黑盒验证（见 AGENTS.md 的「链接真实实现的黑盒程序」约定）。
//
// 为什么位移检测要按「行签名」而不是全图 SAD：
//   1440p 一帧 8MB，对每个候选位移做全图 SAD 是 O(W·H²)，根本跑不动。
//   滚动截图的本质是「同一份内容整体上移 d 行」，所以按行算一个 64 位签名，
//   再找「签名相等的最长连续行段」即可，复杂度降到 O(H²) 次整数比较。
#include "screenshot/screenshot.h"
#include <vector>

// 检测 cur 相对 prev「内容向上移动」的像素数（= 用户向下滚动的距离）。
//   0  = 画面没有变化（没滚动）
//  >0  = 内容上移的行数
//  -1  = 有变化但找不到可靠位移（滚过头没有重叠 / 内容剧变 / 信息量不足）
int LongShotDetectShift(const ImageBGRA& prev, const ImageBGRA& cur);

// 单帧推进结果
enum class LsAdvance
{
    Appended,    // 追加成功，appendedRows 为新增行数
    NoChange,    // 画面没动（未滚动 / 已到底 / 滚回去了）
    Unreliable,  // 有变化但找不到可靠位移（多半是滚过头，需要回退）
    Limit,       // 已达到高度上限，不再接受
};

// 流式拼接器：内部记住「上一次成功追加时的视口帧」作为位移基准。
// 这一点很关键：调用方可能中途回滚（自动模式发现步长过大会往回滚），
// 若基准跟着最新一帧走，回滚后重新前进就会把已经拼过的内容再拼一遍。
class LongShotStitcher
{
public:
    // first = 首屏（整块视口）。fillMode 取 settings.h 的 LongShotFill。
    // maxHeight = 输出高度上限（0 = 按像素预算自动算）
    bool Begin(const ImageBGRA& first, int fillMode, UINT maxHeight = 0);

    // 推进一帧（move 进去，内部会作为新的位移基准）。
    // 只有真正追加成功才会更新基准帧；NoChange/Unreliable 都保持基准不变
    LsAdvance Advance(ImageBGRA&& cur, UINT& appendedRows);

    // 只查询、不改任何状态：cur 是否与当前基准帧逐行一致（= 已退回原位）。
    // 回退/试探必须用它，**不能拿 Advance 当探针**——Advance 会追加行并改写
    // 基准帧，试探途中的一次误判就会把垃圾行写进结果、把基准带偏
    bool MatchesBase(const ImageBGRA& cur) const;

    const ImageBGRA& Image() const { return out_; }
    UINT Height() const { return usedH_; }
    UINT AppendedRows() const { return usedH_ - baseH_; }
    bool HitLimit() const { return reachedLimit_; }

    // 收尾：把缓冲裁到精确高度并交出所有权（此后本对象不可再用）
    ImageBGRA TakeImage();

private:
    void AppendRows(const ImageBGRA& cur, int shift);
    void EnsureRows(UINT need);
    void UpdateStaticMask(const ImageBGRA& prev, const ImageBGRA& cur);
    void ComputeFillColor(UINT x);

    ImageBGRA out_;      // 拼接结果（pixels 容量可能大于有效行数）
    ImageBGRA last_;     // 位移检测的基准帧
    UINT usedH_   = 0;   // out_ 的有效行数
    UINT baseH_   = 0;   // 首屏高度（= 视口高度）
    UINT capRows_ = 0;   // out_.pixels 当前能容纳的行数
    UINT maxH_    = 0;
    int  fillMode_ = 0;
    bool begun_ = false;
    bool reachedLimit_ = false;
    std::vector<char> staticCol_;   // 每列是否「不随滚动变化」（1 = 静止）
    std::vector<char> staticRow_;   // 每行是否「不随滚动变化」（固定页头/页脚）
    std::vector<BYTE> fillCol_;     // 静止列的填充色（每列 4 字节 BGRA）
};
