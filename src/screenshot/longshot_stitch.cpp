#include "screenshot/longshot_stitch.h"
#include <algorithm>
#include <cstring>

namespace
{

// 行签名用的采样列数：横向均匀取样，够用且与分辨率无关
constexpr int kSigSamples = 512;

// 位移检测的最小重叠行数（太少时任何 d 都可能"对上"）
int MinOverlap(UINT h)
{
    const int byH = (int)h / 16;
    return byH > 32 ? byH : 32;
}

// 一行的 64 位签名（FNV-1a，采样像素）
unsigned long long RowSig(const BYTE* row, UINT w)
{
    unsigned long long h = 1469598103934665603ULL;
    const UINT step = (w / kSigSamples) > 0 ? (w / kSigSamples) : 1;
    for (UINT x = 0; x < w; x += step)
    {
        const BYTE* p = row + (size_t)x * 4;
        h ^= (unsigned long long)p[0] | ((unsigned long long)p[1] << 8) |
             ((unsigned long long)p[2] << 16);
        h *= 1099511628211ULL;
    }
    return h;
}

void RowSigs(const ImageBGRA& img, std::vector<unsigned long long>& out)
{
    out.resize(img.h);
    const size_t stride = img.Stride();
    for (UINT y = 0; y < img.h; ++y)
        out[y] = RowSig(img.pixels.data() + stride * y, img.w);
}

}   // namespace

int LongShotDetectShift(const ImageBGRA& prev, const ImageBGRA& cur)
{
    if (!prev.Valid() || !cur.Valid() || prev.w != cur.w || prev.h != cur.h)
        return -1;
    const UINT h = prev.h;
    if (h < 8)
        return -1;

    std::vector<unsigned long long> sp, sc;
    RowSigs(prev, sp);
    RowSigs(cur, sc);

    // 固定行（页头/页脚/悬浮工具条）：在「同一位置」两帧签名相同。
    // 它们不随内容滚动，对判断位移没有任何信息量，而且**必须从比较的两侧都排除**：
    //   若只排除 i 侧、不排除 i+d 侧，位移 d 正好把某个固定行挪进比较窗口时，
    //   那几行会系统性失配，把真实位移的得分压到阈值以下
    //   （实测：240 行视口 + 底部 40 行固定页脚，真实位移 150 只能拿到 0.56 分，
    //    直接被判成「不可靠」，长截屏永远只出单屏）。
    std::vector<char> fixedRow(h, 0);
    UINT fixedCount = 0;
    for (UINT y = 0; y < h; ++y)
    {
        if (sp[y] == sc[y])
        {
            fixedRow[y] = 1;
            ++fixedCount;
        }
    }
    // 整屏都没变 = 画面静止（滚动截图里"没动"是最常见的一帧）
    if (fixedCount == h)
        return 0;

    const int minOverlap = MinOverlap(h);
    int bestD = -1;
    double bestScore = 0.0;
    int bestMatched = 0;

    for (int d = 1; d <= (int)h - minOverlap; ++d)
    {
        const int overlap = (int)h - d;
        int compared = 0, matched = 0;
        for (int i = 0; i < overlap; ++i)
        {
            // 任一侧落在固定行上都跳过：那些行不参与滚动，比了也没有意义
            if (fixedRow[i] || fixedRow[i + d])
                continue;
            ++compared;
            if (sc[i] == sp[i + d])
                ++matched;
        }
        if (compared < 24)
            continue;
        const double score = (double)matched / (double)compared;
        // 同分时取更小的位移：大步长的错误匹配往往也"看着像"，小步长更保守
        if (score > bestScore + 1e-9 ||
            (score > bestScore - 1e-9 && bestD > 0 && d < bestD))
        {
            bestScore = score;
            bestD = d;
            bestMatched = matched;
        }
    }

    if (bestD <= 0 || bestScore < 0.90)
        return -1;
    // 再兜一层：匹配行数必须够多，否则只是碰巧对上了几行
    if (bestMatched < 24)
        return -1;
    return bestD;
}

// ---------------------------------------------------------------------------
// 拼接器
// ---------------------------------------------------------------------------

bool LongShotStitcher::Begin(const ImageBGRA& first, int fillMode, UINT maxHeight)
{
    if (!first.Valid())
        return false;

    out_ = first;                 // 首屏整块进结果
    last_ = first;                // 位移基准
    usedH_ = baseH_ = first.h;
    capRows_ = first.h;
    fillMode_ = fillMode;
    staticCol_.assign(first.w, 0);
    staticRow_.assign(first.h, 0);
    fillCol_.assign((size_t)first.w * 4, 255);

    // 高度上限：显式值优先，否则按「不超过 32K 行」与「像素不超过 ~384MB」取小
    const UINT rowBytes = first.w * 4;
    const UINT byMem = rowBytes > 0 ? (UINT)((384ull * 1024 * 1024) / rowBytes) : 32768u;
    const UINT def = byMem < 32768u ? byMem : 32768u;
    // windows.h 的 min/max 是宏，会吃掉模板实参，必须加括号
    maxH_ = maxHeight > 0 ? (std::min)(maxHeight, def) : def;
    if (maxH_ < baseH_)
        maxH_ = baseH_;

    begun_ = true;
    reachedLimit_ = false;
    return true;
}

void LongShotStitcher::EnsureRows(UINT need)
{
    if (need <= capRows_)
        return;
    // 几何增长：逐行 append 时不能每帧都重分配整个缓冲（32K 行 × 10KB = 320MB）
    UINT cap = capRows_ ? capRows_ : 1024;
    while (cap < need)
        cap *= 2;
    if (cap > maxH_)
        cap = maxH_;
    if (cap < need)
        cap = need;
    out_.pixels.resize((size_t)cap * out_.Stride());
    capRows_ = cap;
}

// 逐行/逐列判定「同位置完全没变」的区域。
// 页头/页脚（固定行）与侧栏（固定列）在滚动时像素不变，它们就是长图里
// 必须被填掉的部分——否则每滚一屏就会把页脚再抄一遍。
void LongShotStitcher::UpdateStaticMask(const ImageBGRA& prev, const ImageBGRA& cur)
{
    const UINT w = cur.w, h = cur.h;
    const size_t stride = cur.Stride();
    const BYTE* a = prev.pixels.data();
    const BYTE* b = cur.pixels.data();

    // 行：整行逐字节相同即固定行。滚动内容不可能整行不变
    for (UINT y = 0; y < h; ++y)
    {
        staticRow_[y] = memcmp(a + stride * y, b + stride * y, stride) == 0 ? 1 : 0;
    }
    // 列：整列逐字节相同即固定列（纯色侧栏/固定工具栏）。
    // 逐列扫是 O(W·H) 次 4 字节比较，1440p 约 8MB，可接受
    for (UINT x = 0; x < w; ++x)
    {
        const size_t off = (size_t)x * 4;
        bool same = true;
        for (UINT y = 0; y < h; ++y)
        {
            if (memcmp(a + stride * y + off, b + stride * y + off, 4) != 0)
            {
                same = false;
                break;
            }
        }
        staticCol_[x] = same ? 1 : 0;
    }
}

// 取该列在「纯色」模式下要用的填充色
void LongShotStitcher::ComputeFillColor(UINT x)
{
    const size_t stride = out_.Stride();
    const BYTE* base = out_.pixels.data() + (size_t)x * 4;

    if (fillMode_ == 2)   // 留白
    {
        BYTE* d = fillCol_.data() + (size_t)x * 4;
        d[0] = d[1] = d[2] = d[3] = 255;
        return;
    }
    if (usedH_ == 0)
        return;

    if (fillMode_ == 0)   // 边缘延展：取上方最后一像素
    {
        memcpy(fillCol_.data() + (size_t)x * 4, base + stride * (usedH_ - 1), 4);
        return;
    }

    // 纯色：在该列已拼内容里采样，取出现最多的颜色。
    // 采样上限 128 行（均匀分布），避免 32K 行 × 每列都全扫一遍
    const UINT kSamples = 128;
    const UINT step = usedH_ > kSamples ? usedH_ / kSamples : 1;
    struct Slot { unsigned int key; int cnt; };
    Slot slots[32];
    int used = 0;
    for (UINT y = 0; y < usedH_; y += step)
    {
        const BYTE* p = base + stride * y;
        const unsigned int key = (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
                                 ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
        int i = 0;
        for (; i < used; ++i)
        {
            if (slots[i].key == key) { slots[i].cnt++; break; }
        }
        if (i == used && used < 32)
        {
            slots[used].key = key;
            slots[used].cnt = 1;
            ++used;
        }
    }
    if (used == 0)
        return;
    int bi = 0;
    for (int i = 1; i < used; ++i)
    {
        if (slots[i].cnt > slots[bi].cnt)
            bi = i;
    }
    BYTE* d = fillCol_.data() + (size_t)x * 4;
    const unsigned int k = slots[bi].key;
    d[0] = (BYTE)(k & 0xFF);
    d[1] = (BYTE)((k >> 8) & 0xFF);
    d[2] = (BYTE)((k >> 16) & 0xFF);
    d[3] = (BYTE)((k >> 24) & 0xFF);
}

void LongShotStitcher::AppendRows(const ImageBGRA& cur, int shift)
{
    const UINT h = cur.h;
    const UINT w = cur.w;
    const UINT n = (UINT)shift;
    const UINT startY = usedH_;          // 本次新增行在结果里的起始行
    EnsureRows(usedH_ + n);

    // 静止列的纯色填充色按「追加前的已有内容」算
    for (UINT x = 0; x < w; ++x)
    {
        if (staticCol_[x])
            ComputeFillColor(x);
    }

    const size_t stride = out_.Stride();
    const BYTE* src = cur.pixels.data() + stride * (h - n);
    BYTE* dstBase = out_.pixels.data() + stride * startY;
    memcpy(dstBase, src, (size_t)stride * n);

    // 静止区修正：固定行（页脚）与固定列（侧栏）在新增内容里是「被滚动带上来的
    // 副本」，必须按用户选的方式覆盖掉。边缘延展取「结果里上一行同列」的像素，
    // 这样多行连续填充会自然级联（上一行若也是填出来的，颜色照样延续）
    for (UINT r = 0; r < n; ++r)
    {
        const UINT curY = h - n + r;         // 该行在捕获帧里的行号
        const UINT outY = startY + r;        // 该行在结果里的行号
        const bool rowStatic = staticRow_[curY] != 0;
        BYTE* drow = out_.pixels.data() + stride * outY;
        const BYTE* urow = out_.pixels.data() + stride * (outY - 1);
        for (UINT x = 0; x < w; ++x)
        {
            if (!rowStatic && !staticCol_[x])
                continue;
            BYTE* d = drow + (size_t)x * 4;
            if (fillMode_ == 2)                        // 留白
            {
                d[0] = d[1] = d[2] = d[3] = 255;
            }
            else if (fillMode_ == 1)                   // 纯色
            {
                memcpy(d, fillCol_.data() + (size_t)x * 4, 4);
            }
            else                                       // 边缘延展
            {
                memcpy(d, urow + (size_t)x * 4, 4);
            }
        }
    }
    usedH_ += n;
}

LsAdvance LongShotStitcher::Advance(ImageBGRA&& cur, UINT& appendedRows)
{
    appendedRows = 0;
    if (!begun_)
        return LsAdvance::Unreliable;
    if (cur.w != last_.w || cur.h != last_.h)
        return LsAdvance::Unreliable;

    const int shift = LongShotDetectShift(last_, cur);
    if (shift == 0)
        return LsAdvance::NoChange;
    if (shift < 0)
        return LsAdvance::Unreliable;

    if (usedH_ + (UINT)shift > maxH_)
    {
        reachedLimit_ = true;
        return LsAdvance::Limit;
    }

    UpdateStaticMask(last_, cur);
    AppendRows(cur, shift);
    last_ = std::move(cur);
    appendedRows = (UINT)shift;
    return LsAdvance::Appended;
}

bool LongShotStitcher::MatchesBase(const ImageBGRA& cur) const
{
    if (!begun_ || !cur.Valid())
        return false;
    if (cur.w != last_.w || cur.h != last_.h)
        return false;
    // 逐像素全等才算「退回了原位」。用位移检测不够：它允许重叠比对，
    // 画面停在基准上方若干行时也可能给出 0（看似没动），而这里要的是
    // 精确复位，宁可判严一点（回退逻辑多退一格代价很小）
    return cur.pixels == last_.pixels;
}

ImageBGRA LongShotStitcher::TakeImage()
{
    ImageBGRA r;
    if (!begun_)
        return r;
    r.w = out_.w;
    r.h = usedH_;
    const size_t rowBytes = (size_t)r.w * 4;
    r.pixels.resize(rowBytes * usedH_);
    memcpy(r.pixels.data(), out_.pixels.data(), rowBytes * usedH_);
    out_.Clear();
    last_.Clear();
    begun_ = false;
    return r;
}
