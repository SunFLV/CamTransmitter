#include "VcamStream.h"

#include "GuidUtil.h"
#include "InterfaceName.h"
#include "Log.h"
#include "VcamSource.h"

namespace vcam {

namespace {

/// `RequestSample` 的日志节流。计划里风险 1（「Frame Server 到底拉不拉」）
/// 的答案就在这个计数上：前几次必须逐次打（看它有没有开始），
/// 之后按 300 次打一次（30fps 下约 10 秒一行，日志不会爆炸但也看得出还在动）。
constexpr UINT64 kLogFirstNRequests = 3;
constexpr UINT64 kLogEveryNRequests = 300;

/// `MF_STREAM_STATE` 的名字。只有三个值（mfobjects.h:6748 — STOPPED/PAUSED/RUNNING）。
const char* StreamStateName(MF_STREAM_STATE state) {
    switch (state) {
        case MF_STREAM_STATE_STOPPED:
            return "STOPPED";
        case MF_STREAM_STATE_PAUSED:
            return "PAUSED";
        case MF_STREAM_STATE_RUNNING:
            return "RUNNING";
        default:
            return "?";
    }
}

}  // namespace

HRESULT VcamStream::Create(VcamSource* pSource, IMFStreamDescriptor* pStreamDescriptor,
                          VcamStream** ppStream) {
    if (pSource == nullptr || pStreamDescriptor == nullptr || ppStream == nullptr) {
        return E_POINTER;
    }
    *ppStream = nullptr;

    ComPtr<VcamStream> stream(new (std::nothrow) VcamStream());
    VCM_RETURN_HR_IF_NULL(stream.Get(), E_OUTOFMEMORY);

    // 这个源引用是**故意**的循环引用的一半，注释在 VcamStream.h 的类头上。
    // 少了它，管线只握着流、把源放了的那条路径会让 m_pSource 变成野指针。
    stream->m_sourceRef = pSource;
    stream->m_pSource = pSource;

    stream->m_streamDescriptor = pStreamDescriptor;

    VCM_RETURN_IF_FAILED(MFCreateEventQueue(&stream->m_eventQueue));

    *ppStream = stream.Detach();
    return S_OK;
}

// ---------------------------------------------------------------------------
// IUnknown
// ---------------------------------------------------------------------------

STDMETHODIMP VcamStream::QueryInterface(REFIID riid, void** ppv) {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;

    HRESULT hr = S_OK;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEventGenerator)) {
        *ppv = static_cast<IMFMediaStream2*>(this);
        AddRef();
    } else if (riid == __uuidof(IMFMediaStream2)) {
        // ★ 必需接口：框架收到 MENewStream 之后会来 QI 它，见类头上那段。
        *ppv = static_cast<IMFMediaStream2*>(this);
        AddRef();
    } else if (riid == __uuidof(IMFMediaStream)) {
        *ppv = static_cast<IMFMediaStream*>(this);
        AddRef();
    } else {
        hr = E_NOINTERFACE;
    }

    // 和 VcamSource::QueryInterface 同一套写法：先算、后打、打真实的 hr。
    // 原版只在失败那一条路上打日志，成功的 QI 一行都不留 ——
    // 而「Frame Server 到底有没有碰过这一路流」恰恰是靠这个判断的。
    char text[40] = {};
    const char* known = InterfaceName(riid);
    if (known == nullptr) GuidToString(riid, text);
    Log("VcamStream::QueryInterface %s -> 0x%08lX", known != nullptr ? known : text,
        (unsigned long)hr);
    return hr;
}

STDMETHODIMP_(ULONG) VcamStream::AddRef() {
    return static_cast<ULONG>(InterlockedIncrement(&m_refCount));
}

STDMETHODIMP_(ULONG) VcamStream::Release() {
    const ULONG count = static_cast<ULONG>(InterlockedDecrement(&m_refCount));
    if (count == 0) delete this;
    return count;
}

// ---------------------------------------------------------------------------
// IMFMediaEventGenerator —— 全是转发
// ---------------------------------------------------------------------------

STDMETHODIMP VcamStream::GetEvent(DWORD dwFlags, IMFMediaEvent** ppEvent) {
    return m_eventQueue->GetEvent(dwFlags, ppEvent);
}

STDMETHODIMP VcamStream::BeginGetEvent(IMFAsyncCallback* pCallback, IUnknown* punkState) {
    return m_eventQueue->BeginGetEvent(pCallback, punkState);
}

STDMETHODIMP VcamStream::EndGetEvent(IMFAsyncResult* pResult, IMFMediaEvent** ppEvent) {
    return m_eventQueue->EndGetEvent(pResult, ppEvent);
}

STDMETHODIMP VcamStream::QueueEvent(MediaEventType met, REFGUID guidExtendedType, HRESULT hrStatus,
                                    const PROPVARIANT* pvValue) {
    return m_eventQueue->QueueEventParamVar(met, guidExtendedType, hrStatus, pvValue);
}

// ---------------------------------------------------------------------------
// IMFMediaStream
// ---------------------------------------------------------------------------

STDMETHODIMP VcamStream::GetMediaSource(IMFMediaSource** ppMediaSource) {
    if (ppMediaSource == nullptr) return E_POINTER;
    *ppMediaSource = nullptr;
    VCM_RETURN_IF_FAILED(CheckShutdown());

    // m_sourceRef 是强引用，所以这里绝不会还出悬空指针。
    *ppMediaSource = m_sourceRef.Get();
    (*ppMediaSource)->AddRef();
    return S_OK;
}

STDMETHODIMP VcamStream::GetStreamDescriptor(IMFStreamDescriptor** ppStreamDescriptor) {
    if (ppStreamDescriptor == nullptr) return E_POINTER;
    *ppStreamDescriptor = nullptr;
    VCM_RETURN_IF_FAILED(CheckShutdown());

    *ppStreamDescriptor = m_streamDescriptor.Get();
    if (*ppStreamDescriptor != nullptr) (*ppStreamDescriptor)->AddRef();
    return S_OK;
}

STDMETHODIMP VcamStream::RequestSample(IUnknown* pToken) {
    VCM_RETURN_IF_FAILED(CheckShutdown());

    const UINT64 n = ++m_requestCount;
    if (n <= kLogFirstNRequests || (n % kLogEveryNRequests) == 0) {
        Log("VcamStream::RequestSample #%llu (state=%d) —— 拉模型在动",
            (unsigned long long)n, static_cast<int>(m_state));
    }

    // 没在跑就不给帧。给的话管线会收到「没 Start 就有 sample」，
    // 那比不给更糟 —— 它会以为流是活的。
    if (m_state != SourceState::Started) {
        // ★ 这条早退路径**必须留日志**。它返回的是一句「源还没开始」，
        //   而 Frame Server 对它的反应是**继续拉**（拉得飞快，因为错误立刻返回）。
        //   于是「一次 Pause 之后源停住了」和「设备坏了」在日志里长得一模一样：
        //   两边都是「什么都没有」。这个文件里同类坑已经踩过一次
        //   （见 `VcamSource::GetCharacteristics` 上面那段），这里补上。
        if (m_rejectedCount++ <= kLogFirstNRequests || (m_rejectedCount % kLogEveryNRequests) == 0) {
            Log("VcamStream::RequestSample #%llu 拒绝：state=%d 不是 Started -> "
                "MF_E_MEDIA_SOURCE_NOT_STARTED（累计拒绝 %llu 次）",
                (unsigned long long)n, static_cast<int>(m_state),
                (unsigned long long)m_rejectedCount);
        }
        return MF_E_MEDIA_SOURCE_NOT_STARTED;
    }

    ComPtr<IMFSample> sample;
    VCM_RETURN_IF_FAILED(m_pSource->CreateSample(pToken, &sample));

    // ★ 走到这里就是「Frame Server 确实在拉」的活证据。
    //   反过来说，如果日志里 Initialize 之后再也没有 RequestSample，
    //   那就说明是推模型，得在 CreateSample 外面套一个 1/fps 的推送线程
    //   （见计划风险 1 的退路，约 40 行）。
    VCM_RETURN_IF_FAILED(
        m_eventQueue->QueueEventParamUnk(MEMediaSample, GUID_NULL, S_OK, sample.Get()));

    return S_OK;
}

// ---------------------------------------------------------------------------
// IMFMediaStream2
// ---------------------------------------------------------------------------

STDMETHODIMP VcamStream::SetStreamState(MF_STREAM_STATE value) {
    VCM_RETURN_IF_FAILED(CheckShutdown());

    m_streamState = value;
    Log("VcamStream::SetStreamState(%s)（我们的源状态 state=%d）", StreamStateName(value),
        static_cast<int>(m_state));

    // 这里**不去动 `m_state`**：那是源的状态机，由 `VcamSource::Start/Stop` 管。
    // 两边各管各的，对上了才正常；框架如果真的先 SetStreamState(RUNNING) 再 Start
    // （官方示例的顺序就是这样），日志里会看到两行挨着，一眼能看出顺序对不对。
    return S_OK;
}

STDMETHODIMP VcamStream::GetStreamState(MF_STREAM_STATE* value) {
    if (value == nullptr) return E_POINTER;
    VCM_RETURN_IF_FAILED(CheckShutdown());

    *value = m_streamState;
    return S_OK;
}

// ---------------------------------------------------------------------------
// 内部，全部由 VcamSource 调
// ---------------------------------------------------------------------------

HRESULT VcamStream::QueueNewStream(IMFMediaEventQueue* pSourceQueue) {
    if (pSourceQueue == nullptr) return E_POINTER;
    VCM_RETURN_IF_FAILED(CheckShutdown());

    // 一个 Start 周期里只发一次。重复发会让管线以为多出来一路流，
    // 然后它会去找一个 RequestSample 永远没人回应的流。
    if (m_newStreamQueued) return S_OK;
    m_newStreamQueued = true;

    return pSourceQueue->QueueEventParamUnk(MENewStream, GUID_NULL, S_OK, this);
}

HRESULT VcamStream::QueueStreamStarted(const PROPVARIANT* pvarStartPosition) {
    VCM_RETURN_IF_FAILED(CheckShutdown());
    return m_eventQueue->QueueEventParamVar(MEStreamStarted, GUID_NULL, S_OK, pvarStartPosition);
}

HRESULT VcamStream::QueueStreamStopped() {
    VCM_RETURN_IF_FAILED(CheckShutdown());

    // 停下来了，这一路在管线那边算没了。下一次 Start 要重新介绍自己，
    // 否则「Stop 完再 Start」的第二轮里管线永远等不到 MENewStream。
    m_newStreamQueued = false;

    return m_eventQueue->QueueEventParamVar(MEStreamStopped, GUID_NULL, S_OK, nullptr);
}

HRESULT VcamStream::QueueStreamPaused() {
    VCM_RETURN_IF_FAILED(CheckShutdown());
    return m_eventQueue->QueueEventParamVar(MEStreamPaused, GUID_NULL, S_OK, nullptr);
}

HRESULT VcamStream::ShutdownInternal() {
    // 已经关了不报错 —— Shutdown 被调两次是常态（管线 + 我们自己），
    // 第二次返回 MF_E_SHUTDOWN 有可能被当成真错误。
    if (m_shutdown) return S_OK;
    m_shutdown = true;

    if (m_eventQueue) m_eventQueue->Shutdown();

    // 放开对源的引用。注意这里**不能**置空 m_pSource：源那边可能还握着我们
    // 并且在 Shutdown 流程里，把借用指针弄成 nullptr 只会让下一次调用崩在空指针上。
    // 保命的责任在 m_sourceRef 上，它跟着这个对象一起走。
    m_sourceRef.Reset();

    Log("VcamStream::ShutdownInternal 完成，RequestSample 总计 %llu 次",
        (unsigned long long)m_requestCount);
    return S_OK;
}

HRESULT VcamStream::CheckShutdown() const {
    return m_shutdown ? MF_E_SHUTDOWN : S_OK;
}

}  // namespace vcam
