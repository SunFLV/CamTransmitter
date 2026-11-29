#pragma once

#include "Common.h"

namespace vcam {

/// 一次取帧请求。调用方（`VcamStream`）把自己的 NV12 目标缓冲交过来。
struct FrameRequest {
    BYTE* dst = nullptr;      ///< 目标缓冲，容量至少 dstStride * height * 3 / 2
    UINT32 dstCapacity = 0;   ///< dst 的字节数，用来做防御性检查
    UINT32 dstStride = 0;     ///< 目标行跨距（字节）。≥ width
    UINT32 width = 0;
    UINT32 height = 0;
};

/// 帧的来源。
///
/// **这个接口就是计划里那句「一行换源的口子」。** 第一阶段是 `SyntheticFrameSource`
/// （合成彩条，不依赖任何别的进程），第二阶段换成 `ShmemFrameSource`（读共享内存里的真帧）。
/// 换的时候只动 `VcamStream` 构造里的那一行。
///
/// 契约（两边都必须满足）：
///   * 没有新帧时**必须写上一帧**，不是黑帧 —— 契约 4.1 说这是「整个契约里最要命的一条」，
///     理由是吐黑帧会让用户在 Zoom 里看到一秒一闪的黑屏，而不吐帧更糟：
///     消费端会判定设备失效，把自己切到「无摄像头」。
///   * **第一帧之前**是唯一的例外，那时没有「上一帧」，写全黑 NV12（Y=16，UV=128）。
///   * 实现内部自己保证线程安全；`GetFrame` 会被 Frame Server 的线程调用。
class IFrameSource {
public:
    virtual ~IFrameSource() = default;

    virtual HRESULT Initialize(UINT32 width, UINT32 height, UINT32 fps) = 0;

    /// 一个新的 Start 周期开始了。
    ///
    /// 为什么必须有这个口子：Frame Server 用**同一个源实例**服务所有消费端会话，
    /// 每个会话都会在同一个实例上再来一次 `Start`（见 `VcamSource::Start` 里那段
    /// 「重复 Start 不是错误，是常态」）。而「时间戳从哪一刻算起」是每个会话各自的
    /// 事 —— 新会话的管线要看到的时间戳从它自己开始的那一刻起算。
    ///
    /// 给的是默认空实现，而不是纯虚的：共享内存源的时间戳来自写方，不需要在这里重置。
    /// 合成源必须实现它，理由见 `SyntheticFrameSource::OnStreamStart`。
    virtual void OnStreamStart() {}

    /// 把一帧 NV12 写进 `req.dst`。
    ///
    /// @param ptsUs      这一帧自己的时间（微秒），**从本会话 `Start` 那一刻算起的相对值**。
    ///                   没有新帧时沿用上一帧的值。这个值**不直接进 IMFSample** ——
    ///                   它是「这一帧是什么时候的」这个语义，给日志和诊断用；
    ///                   真正交给 Frame Server 的 sample time 由 `VcamSource::CreateSample`
    ///                   按 QPC 规则盖（见下一段）。
    /// @param frameIndex 单调递增的帧号，从 1 开始。没有新帧时不变。
    /// @param isNew      这一帧是不是新的。false 表示「又给了你一遍上一帧」。
    ///
    /// ★★ 画面必须跟着真实时间走，不能是「被调用一次加一帧」。★★
    ///
    /// 这一条是实测撞出来的，不是洁癖：Frame Server 调 `RequestSample` 的速度是
    /// 「源能产多快就多快」（实测 660 次/秒），**不是**按帧率。老实现每被调一次就把
    /// 时间戳加 1/30 秒，于是几秒钟之内就跑到实时前面去了一百多秒。详见
    /// `SyntheticFrameSource::GetFrame`。
    ///
    /// ★★ 而**样本时间戳本身**是另一条规矩，出处是官方文档 ★★
    ///    《Frame Server Custom Media Source》的 Sample Allocation 一节原话：
    ///      「Each IMFSample must have the sample time and sample duration set.
    ///        All sample timestamps must be based on QPC time (QueryPerformanceCounter)…
    ///        recommended that Custom Media Sources use the MFGetSystemTime function」。
    ///    —— 也就是说 sample time 必须是**基于 QPC 的绝对时间**（`MFGetSystemTime()`），
    ///    而不是「从本会话 Start 算起的相对值」。上一版用的是后者（`帧号 × 1/30 秒`，
    ///    从 0 开始），结果是 Frame Server 一直拉、一帧都不交给消费端，**所有 hr 都是 0**。
    ///
    ///    所以这个接口返回的 `ptsUs` 和 `IMFSample::SetSampleTime` 要的那个值
    ///    **不是同一个东西**，别把这里的相对时间直接乘 10 传下去（那正是上一版干的事）。
    ///    这条同样约束 B 阶段的 `ShmemFrameSource`：写方的 pts 也得先换算到 QPC 时基上。
    virtual HRESULT GetFrame(const FrameRequest& req, LONGLONG* ptsUs, UINT64* frameIndex,
                             bool* isNew) = 0;

    /// 关掉内部持有的资源（共享内存句柄、事件、线程）。
    /// **必须能被调用两次**：Frame Server 的 Shutdown 路径可能重入。
    virtual void Shutdown() = 0;
};

}  // namespace vcam
