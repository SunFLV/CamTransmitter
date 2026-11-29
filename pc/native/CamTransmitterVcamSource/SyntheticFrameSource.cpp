#include "SyntheticFrameSource.h"

#include "Clock.h"
#include "Log.h"
#include "Nv12.h"

#include <algorithm>

namespace vcam {

namespace {

/// 8 根竖条，饱和原色。顺序是「白黄青绿品红红蓝黑」，最后一根是纯黑 ——
/// 这样纯黑（Y=16）和纯白（Y=235）都在图案里，视频范围搞错时两头都能看出来。
constexpr int kBarCount = 8;
const int kBars[kBarCount][3] = {
    {255, 255, 255}, {255, 255, 0}, {0, 255, 255}, {0, 255, 0},
    {255, 0, 255},   {255, 0, 0},   {0, 0, 255},   {0, 0, 0},
};

/// 顶部/底部那两条诊断行的高度。
constexpr UINT32 kEdgeRows = 4;

/// 灰色 (v,v,v) 的 Y 值表。v -> 16 + 219*v/255。
///
/// 做成表是因为这是唯一一处逐像素的开销：1280x720x30 是每秒 2760 万次，
/// 每次跑一遍双精度矩阵运算纯属浪费。色度是 2x2 下采样的，本来就不需要逐像素。
struct GrayYTable {
    BYTE y[256];
    GrayYTable() {
        for (int v = 0; v < 256; ++v) {
            BYTE yy, uu, vv;
            RgbToBt709Yuv(v, v, v, &yy, &uu, &vv);
            y[v] = yy;
        }
    }
};
const GrayYTable g_grayY;

/// 8 根条的 YUV。
struct BarTable {
    BYTE yuv[kBarCount][3];
    BarTable() {
        for (int i = 0; i < kBarCount; ++i) {
            RgbToBt709Yuv(kBars[i][0], kBars[i][1], kBars[i][2], &yuv[i][0], &yuv[i][1],
                          &yuv[i][2]);
        }
    }
};
const BarTable g_bars;

}  // namespace

HRESULT SyntheticFrameSource::Initialize(UINT32 width, UINT32 height, UINT32 fps) {
    // 4:2:0 的色度是 2x2 下采样的，奇数宽高会落到 libswscale / MF 的慢路径上，
    // 有些实现干脆拒绝。往上取整到偶数。
    m_width = std::max<UINT32>(2, width & ~1u);
    m_height = std::max<UINT32>(2, height & ~1u);
    m_fps = fps ? fps : kDefaultFps;
    m_shutdown = false;

    // 时间原点先落在这里；每个 Start 周期开始时 `OnStreamStart` 会再挪一次。
    m_startHns = NowHns();
    m_lastIndex = static_cast<UINT64>(-1);
    m_getFrameCount = 0;
    m_duplicateCount = 0;

    Log("SyntheticFrameSource::Initialize %ux%u @%u", m_width, m_height, m_fps);
    return S_OK;
}

void SyntheticFrameSource::OnStreamStart() {
    m_startHns = NowHns();
    m_lastIndex = static_cast<UINT64>(-1);
    m_duplicateCount = 0;

    Log("SyntheticFrameSource::OnStreamStart：时间原点重置，新会话从第 0 帧重新开始");
}

HRESULT SyntheticFrameSource::GetFrame(const FrameRequest& req, LONGLONG* ptsUs,
                                       UINT64* frameIndex, bool* isNew) {
    if (m_shutdown) return VCM_E_SHUTDOWN;

    const UINT32 w = m_width;
    const UINT32 h = m_height;
    const UINT32 stride = req.dstStride;
    const UINT32 need = Nv12FrameBytes(stride, h);

    if (req.dst == nullptr || req.dstCapacity < need) {
        Log("SyntheticFrameSource::GetFrame 目标缓冲太小 cap=%u need=%u", req.dstCapacity, need);
        return E_INVALIDARG;
    }

    BYTE* dst = req.dst;
    BYTE* yPlane = dst;
    BYTE* uvPlane = dst + static_cast<size_t>(stride) * h;

    // ★★ 帧号和时间戳必须由**真实时间**推出来，不能是「被拉一次加一」。★★
    //
    // 这是 2026-10-12 那一轮实测定下来的，也是整个「相机 App 里没有画面」
    // 的最后一块：Frame Server 调 RequestSample 的速度是**源能产多快就多快**
    // （实测 4200 次 / 6.6 秒 ≈ 660 次/秒），而不是按帧率。老实现每被调一次就
    // 把时间戳加 1/30 秒，于是短短几秒里媒体的时间戳就跑到实时前面一百多秒。
    // Frame Server 的帧源**永远等不到一个「到点」的帧**，于是一个都不交给消费端，
    // 只是一次又一次地再拉 —— 症状是相机 App 里永远没有画面（或者
    // 0xA00F4241），而 Start 成功、hr 全是 0、看门狗 2ms 就完成，**一个错误都不报**。
    //
    // 现在拉得再快也只会拿到同一帧的重复副本，媒体时钟跟着墙上的钟走。
    // 这也是所有真实采集源的行为：帧是按时间产出的，不是按调用次数。
    const LONGLONG elapsedHns = NowHns() - m_startHns;
    const LONGLONG frameDurHns = 10000000LL / (m_fps ? m_fps : kDefaultFps);
    const UINT64 index =
        static_cast<UINT64>(elapsedHns > 0 ? elapsedHns / frameDurHns : 0);
    const bool newFrame = (index != m_lastIndex);
    if (!newFrame) ++m_duplicateCount;
    m_lastIndex = index;

    ++m_getFrameCount;
    // 节流：前 5 次逐次打（看它有没有开始拉），之后每 300 次一行。
    // Frame Server 猛拉的时候这里会显示「重复 N 次」——那正是它在超速的证据。
    if (m_getFrameCount <= 5 || (m_getFrameCount % 300) == 0) {
        Log("SyntheticFrameSource::GetFrame #%llu -> 第 %llu 帧（%s），pts=%.1f ms / 实时 %.1f ms，累计重复 %llu 次",
            (unsigned long long)m_getFrameCount, (unsigned long long)index,
            newFrame ? "新帧" : "上一帧的副本",
            static_cast<double>(index) * frameDurHns / 10000.0,
            static_cast<double>(elapsedHns) / 10000.0,
            (unsigned long long)m_duplicateCount);
    }

    // 走动白条。宽度取偶数、位置也保证偶数 —— 这样它和 2x2 的色度块边界对齐，
    // 边缘不会出现锯齿（锯齿会让人怀疑是色度平面写错了，白白浪费一轮排查）。
    // 位置用 `index` 而不是调用计数：白条走得快慢因此就等于真实帧率，
    // 「在动」这件事看到的和在相机 App 里看到的是同一个东西。
    const UINT32 stripeW = std::max<UINT32>(4, (w / 16) & ~1u);
    const UINT32 period = w + stripeW;
    const UINT32 stripeX = static_cast<UINT32>((index * 4) % period) & ~1u;

    const UINT32 barW = std::max<UINT32>(1, w / kBarCount);

    // Y 平面。逐行写 —— 不是 memcpy 一整块，因为 stride 可能 > width，
    // 而且这个图案本来就每行都不一样。
    for (UINT32 row = 0; row < h; ++row) {
        BYTE* yRow = yPlane + static_cast<size_t>(row) * stride;

        if (row < kEdgeRows) {
            // 横向亮度斜坡：0 → 255。stride 处理错了的话，每一行的起点会错位，
            // 斜坡看起来是斜的或者有重复的断口。
            for (UINT32 col = 0; col < w; ++col) {
                const UINT32 v = w > 1 ? col * 255u / (w - 1) : 0;
                yRow[col] = g_grayY.y[v];
            }
        } else if (row >= h - kEdgeRows) {
            // 2 像素一格的黑白。纯黑/纯白正好落在 16 / 235 上，两头都能验。
            for (UINT32 col = 0; col < w; ++col) {
                yRow[col] = ((col / 2) & 1) ? 235 : 16;
            }
        } else {
            for (UINT32 col = 0; col < w; ++col) {
                if (col >= stripeX && col < stripeX + stripeW) {
                    yRow[col] = 235;
                } else {
                    const int bar = std::min<int>(kBarCount - 1, col / barW);
                    yRow[col] = g_bars.yuv[bar][0];
                }
            }
            // width 到 stride 之间的填充字节：写成 16（合法黑）而不是 0。
            // 万一有消费端忽略 stride 当紧凑缓冲读，看到的是黑边而不是一条撕裂的色带。
            if (stride > w) memset(yRow + w, 16, stride - w);
        }

        // 顶部/底部那两条是整行覆盖到 w，填充同样处理。
        if ((row < kEdgeRows || row >= h - kEdgeRows) && stride > w) {
            memset(yRow + w, 16, stride - w);
        }
    }

    // UV 平面：交错 U0 V0 U1 V1…，每 2x2 采一个点，所以只有 height/2 行、每行 stride 字节。
    // **判断逻辑必须和上面 Y 平面那段一字不差地对应** —— 所以这里重新算同样的条件，
    // 而不是复用某个中间变量。
    for (UINT32 row = 0; row < h / 2; ++row) {
        BYTE* uvRow = uvPlane + static_cast<size_t>(row) * stride;
        const UINT32 py = row * 2;

        for (UINT32 col = 0; col < w / 2; ++col) {
            const UINT32 px = col * 2;
            BYTE u = 128;
            BYTE v = 128;

            const bool inBarBand = (py >= kEdgeRows) && (py < h - kEdgeRows);
            const bool inStripe = (px >= stripeX) && (px < stripeX + stripeW);
            if (inBarBand && !inStripe) {
                const int bar = std::min<int>(kBarCount - 1, px / barW);
                u = g_bars.yuv[bar][1];
                v = g_bars.yuv[bar][2];
            }

            uvRow[col * 2] = u;
            uvRow[col * 2 + 1] = v;
        }

        if (stride > w) memset(uvRow + w, 128, stride - w);
    }

    if (ptsUs != nullptr) {
        // 用 index（整数帧）而不是 elapsed：消费端看到的时间戳落在帧边界上，
        // 抖动的只有「什么时候拿到」，不是「这一帧是什么时间」。
        *ptsUs = static_cast<LONGLONG>(index) * 1000000LL / m_fps;
    }
    if (frameIndex != nullptr) *frameIndex = index + 1;  // 契约：帧号从 1 开始
    // 消费端拉得比帧率快的时候会是 false —— 那是**正常**的，不是错误：
    // 它问得比画面变得快，我们只能把当前这一帧再给它一遍（见 FrameSource.h）。
    if (isNew != nullptr) *isNew = newFrame;

    return S_OK;
}

void SyntheticFrameSource::Shutdown() {
    m_shutdown = true;
    Log("SyntheticFrameSource::Shutdown");
}

}  // namespace vcam
