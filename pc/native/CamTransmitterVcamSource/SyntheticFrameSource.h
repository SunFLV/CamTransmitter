#pragma once

#include "FrameSource.h"

namespace vcam {

/// 合成测试图案 —— 第一阶段（和第二阶段）的帧来源。
///
/// 存在的意义不是「先凑合一下」，而是**把两件会出错的事拆开验**：
/// 注册/枚举/事件序列/媒体类型是错的，还是共享内存契约是错的？
/// 有了它，只要相机 App 里能看到彩条在动，前面那一整串就都是对的，
/// 之后接共享内存时出问题就只剩契约一个嫌疑人。
///
/// 图案里的每一块都是**诊断用的**，不是装饰：
///   * 8 根饱和原色竖条 —— 色度平面写错、UV 搞反、矩阵用成 BT.601，都会立刻显形
///   * 顶部 4 行的横向亮度斜坡 —— stride 没按行处理的话，每行开头会错位
///   * 底部 4 行的 2 像素黑白格 —— 色度块边界错半个像素时这里最敏感
///   * 一个走动的白条 —— 证明帧在真的推进，而不是同一帧被反复吐出来
///
/// ★ 帧号和时间戳都**由真实时间推出来**（[NowHns]），不是「被拉一次加一」。
///   这一条本身就是一个被判据化的坑：见 `GetFrame` 里那段注释 ——
///   老实现会让媒体时钟跑到实时前面 20 多倍，Frame Server 因此一帧都不交给消费端。
class SyntheticFrameSource : public IFrameSource {
public:
    HRESULT Initialize(UINT32 width, UINT32 height, UINT32 fps) override;
    HRESULT GetFrame(const FrameRequest& req, LONGLONG* ptsUs, UINT64* frameIndex,
                     bool* isNew) override;

    /// 把「这一个会话的时间原点」重置成现在。
    ///
    /// 不能省。Frame Server 每次开一个新消费端会话都会在同一个实例上再来一次 Start，
    /// 而每个会话的时间戳都要从**它自己**开始的那一刻算起；不重置的话新会话第一帧
    /// 就带着上一个会话攒下来的时间，管线的表现和「设备坏了」一模一样。
    void OnStreamStart() override;

    void Shutdown() override;

private:
    UINT32 m_width = 0;
    UINT32 m_height = 0;
    UINT32 m_fps = kDefaultFps;

    /// 这一个 Start 周期的时间原点（[NowHns] 的 100ns 计数）。
    LONGLONG m_startHns = 0;

    /// 上一次产出的帧号（由时间推出来的，不是计数器）。初值刻意取一个不可能的值，
    /// 好让新周期的第一帧一定被判成「新帧」。
    UINT64 m_lastIndex = static_cast<UINT64>(-1);

    /// 诊断用：`GetFrame` 被调用的总次数，以及其中「又给了一遍上一帧」的次数。
    /// 消费端拉得比帧率快多少倍，这两个数的比值就是多少 ——
    /// 排查「Frame Server 一秒拉 660 次」那件事靠的就是它。
    UINT64 m_getFrameCount = 0;
    UINT64 m_duplicateCount = 0;

    bool m_shutdown = false;
};

}  // namespace vcam
