#pragma once

#include "Common.h"

namespace vcam {

class VcamSource;

/// 源和流的共同状态机。放在流这里是因为两边都要看它。
enum class SourceState {
    Stopped,
    Started,
    Paused,
    Shutdown,
};

/// `IMFMediaStream2`：Frame Server 从这一路拉帧。
///
/// **事件队列不自己实现** —— `MFCreateEventQueue` 拿一个 `IMFMediaEventQueue`，
/// 四个 `IMFMediaEventGenerator` 方法原样转发过去。手写队列的话要处理的
/// `BeginGetEvent`/`EndGetEvent` 重入和关闭竞态，是无谓的风险。
///
/// ★ 基类是 `IMFMediaStream2` 而不是 `IMFMediaStream`，这是**必需接口**：
///   官方《Frame Server Custom Media Source》里写着「Each supported stream within
///   the Custom Media Source must support the following interfaces:
///   IMFMediaEventGenerator / IMFMediaStream / **IMFMediaStream2**」，
///   而且特别说明它是由 `Start` 里那个 MENewStream 事件**交给框架**的 ——
///   也就是说框架收到 MENewStream 之后会 QI 这个接口，拿不到就记一笔。
///   日志里它出现过一次、我们回了 E_NOINTERFACE（`{C5BC37D6-...}`），
///   当时判断成「探一下，非致命」，那个判断没有依据。
///   `IMFMediaStream2` 本来就继承 `IMFMediaStream`，换基类不增加任何转发代码。
///
/// 引用计数的方向（**重要，改了会出循环引用**）：
///   * 源持有流的强引用（`ComPtr<VcamStream>`）
///   * 流持有源的强引用（`m_sourceRef`）
///   * 于是两者互相引用，形成环 —— **由 `VcamSource::Shutdown()` 主动断开**：
///     它调完流的 Shutdown 之后把 `m_stream` 置空。管线那边如果还握着流，
///     流就继续活着并继续替源保命，这是对的；等管线也放了，两边一起走。
///   * 加上这个环是为了让 `GetMediaSource()` 永远不返回悬空指针。少了它，
///     「管线只握流、不握源」的那条路径会让 `m_pSource` 变成野指针。
class VcamStream : public IMFMediaStream2 {
public:
    static HRESULT Create(VcamSource* pSource, IMFStreamDescriptor* pStreamDescriptor,
                          VcamStream** ppStream);

    // ---- IUnknown ----
    STDMETHOD(QueryInterface)(REFIID riid, void** ppv) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;

    // ---- IMFMediaEventGenerator ----
    STDMETHOD(GetEvent)(DWORD dwFlags, IMFMediaEvent** ppEvent) override;
    STDMETHOD(BeginGetEvent)(IMFAsyncCallback* pCallback, IUnknown* punkState) override;
    STDMETHOD(EndGetEvent)(IMFAsyncResult* pResult, IMFMediaEvent** ppEvent) override;
    STDMETHOD(QueueEvent)(MediaEventType met, REFGUID guidExtendedType, HRESULT hrStatus,
                          const PROPVARIANT* pvValue) override;

    // ---- IMFMediaStream ----
    STDMETHOD(GetMediaSource)(IMFMediaSource** ppMediaSource) override;
    STDMETHOD(GetStreamDescriptor)(IMFStreamDescriptor** ppStreamDescriptor) override;
    STDMETHOD(RequestSample)(IUnknown* pToken) override;

    // ---- IMFMediaStream2 ----
    STDMETHOD(SetStreamState)(MF_STREAM_STATE value) override;
    STDMETHOD(GetStreamState)(MF_STREAM_STATE* value) override;

    // ---- 内部接口（不走 COM），全部由 VcamSource 调用 ----
    /// MENewStream 在**源的**队列上发（它介绍的是这个源的一路流），而且
    /// 一个 Start 周期里只发一次 —— 重复发会让管线以为多出来一路流。
    /// 队列由调用方传进来，而不是流自己去源里掏：依赖方向明确，也不必
    /// 为它给 VcamSource 开一个把内部队列交出去的口子。
    HRESULT QueueNewStream(IMFMediaEventQueue* pSourceQueue);
    HRESULT QueueStreamStarted(const PROPVARIANT* pvarStartPosition);
    HRESULT QueueStreamStopped();
    HRESULT QueueStreamPaused();
    HRESULT ShutdownInternal();

    void SetState(SourceState state) { m_state = state; }

    /// 开始一个新的 Start 周期：把「这一路已经介绍过」重置掉，于是下一次
    /// `QueueNewStream` 会真的发 MENewStream。
    ///
    /// 存在的理由见 `VcamSource::Start` 里那段「重复 Start 不是错误」——
    /// Frame Server 会用同一个源实例服务很多个会话，每个会话的管线都必须
    /// 重新被介绍一遍这一路流。
    void BeginStartCycle() { m_newStreamQueued = false; }

private:
    VcamStream() = default;
    ~VcamStream() = default;

    HRESULT CheckShutdown() const;

    long m_refCount = 1;

    /// 强引用，保证 `m_pSource` 不悬空。
    ComPtr<IMFMediaSource> m_sourceRef;
    /// 借用（真正保命的是 `m_sourceRef`），只为调 `VcamSource` 的非 COM 方法。
    VcamSource* m_pSource = nullptr;

    ComPtr<IMFStreamDescriptor> m_streamDescriptor;
    ComPtr<IMFMediaEventQueue> m_eventQueue;

    SourceState m_state = SourceState::Stopped;
    bool m_newStreamQueued = false;
    bool m_shutdown = false;

    /// `IMFMediaStream2` 那一套状态，由框架调用 `SetStreamState` 来设置。
    /// 和我们的 `m_state`（源的状态机）**是两件事**，但对上了才正常：
    /// 官方示例在 `Start` 里做的是「先 `SetStreamState(RUNNING)`，再发 MENewStream」。
    MF_STREAM_STATE m_streamState = MF_STREAM_STATE_STOPPED;

    /// `RequestSample` 的次数。计划里风险 1 是「Frame Server 到底拉不拉」，
    /// 这个计数就是那个答案 —— 日志里不打它的话，只能靠猜。
    UINT64 m_requestCount = 0;

    /// 其中有多少次被「源不在 Started 状态」挡回去了。这个数**非零就是异常** ——
    /// 正常会话里它应该是 0，而 Frame Server 被拒之后的反应是「再拉一次」，
    /// 于是症状是「拉了几千次、一帧都没交出去」。
    UINT64 m_rejectedCount = 0;
};

}  // namespace vcam
