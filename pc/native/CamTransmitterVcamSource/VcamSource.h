#pragma once

#include "Common.h"
#include "FrameSource.h"
#include "KsControl.h"
#include "LoggingAttributes.h"
#include "VcamStream.h"

#include <memory>

namespace vcam {

/// 虚拟摄像头的媒体源 —— 这个 DLL 的核心。
///
/// Frame Server 拿 `CLSID_CamTransmitterVcamSource` 去 `CoCreateInstance`，拿到它，
/// 然后按 `IMFMediaSource` 走标准的直播源流程。
///
/// 实现的接口是**超集**：`IMFMediaSourceEx` 和 `IMFGetService` 是不是必需的，
/// 事先不确定（计划里风险 2），但都是几十行的转发，先都实现掉，
/// 省得为「到底哪些是必需的」专门跑一轮实验。
///
/// ★ `IKsControl` 一开始**没有**实现，是后来按官方文档补的：文档《Frame Server
///   Custom Media Source》把必需接口列成了五条，`IKsControl` 在里面，而日志里
///   它被 QI 了 18 次、我们每一次都答 E_NOINTERFACE。见 `KsControl.h`。
class VcamSource : public IMFMediaSourceEx, public IMFGetService, public IKsControlCompat {
public:
    static HRESULT Create(VcamSource** ppSource);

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

    // ---- IMFMediaSource ----
    STDMETHOD(GetCharacteristics)(DWORD* pdwCharacteristics) override;
    STDMETHOD(CreatePresentationDescriptor)(IMFPresentationDescriptor** ppPresentationDescriptor) override;
    STDMETHOD(Start)(IMFPresentationDescriptor* pPresentationDescriptor, const GUID* pguidTimeFormat,
                     const PROPVARIANT* pvarStartPosition) override;
    STDMETHOD(Stop)() override;
    STDMETHOD(Pause)() override;
    STDMETHOD(Shutdown)() override;

    // ---- IMFMediaSourceEx ----
    STDMETHOD(GetSourceAttributes)(IMFAttributes** ppAttributes) override;
    STDMETHOD(GetStreamAttributes)(DWORD dwStreamIdentifier, IMFAttributes** ppAttributes) override;
    STDMETHOD(SetD3DManager)(IUnknown* pManager) override;

    // ---- IMFGetService ----
    STDMETHOD(GetService)(REFGUID guidService, REFIID riid, LPVOID* ppvObject) override;

    // ---- IKsControl（见 KsControl.h）----
    STDMETHOD(KsProperty)(KSPROPERTY* pProperty, ULONG propertyLength, void* propertyData,
                          ULONG dataLength, ULONG* bytesReturned) override;
    STDMETHOD(KsMethod)(KSMETHOD* pMethod, ULONG methodLength, void* methodData, ULONG dataLength,
                        ULONG* bytesReturned) override;
    STDMETHOD(KsEvent)(KSEVENT* pEvent, ULONG eventLength, void* eventData, ULONG dataLength,
                       ULONG* bytesReturned) override;

    // ---- 内部接口（不走 COM）----
    /// 产一帧。被 `VcamStream::RequestSample` 调，**在 Frame Server 的线程上同步执行**。
    HRESULT CreateSample(IUnknown* pToken, IMFSample** ppSample);

private:
    VcamSource() = default;
    ~VcamSource() = default;

    /// 产帧用的缓冲类型。**决定一次就定下来**，之后不再改 ——
    /// 同一条流上混用两种缓冲，消费端拿到的 pitch 会一会儿一个样。
    enum class BufferKind {
        Unknown,  ///< 还没产过帧，第一次 `CreateSample` 时决定
        TwoD,     ///< `MFCreate2DMediaBuffer`：文档对 NV12 的推荐做法
        Memory,   ///< `MFCreateMemoryBuffer`：退回方案（也是 2D 那条路走不通时的结果）
    };

    HRESULT Initialize();
    HRESULT BuildStreamDescriptor();
    HRESULT CheckShutdown() const;

    long m_refCount = 1;

    ComPtr<IMFMediaEventQueue> m_eventQueue;
    ComPtr<VcamStream> m_stream;
    ComPtr<IMFStreamDescriptor> m_streamDescriptor;

    /// 源的属性仓库本体。
    ComPtr<IMFAttributes> m_sourceAttributes;

    /// `m_sourceAttributes` 外面那层带日志的壳。**对外交出去的是这一层**
    /// （`QueryInterface(IMFAttributes)` 和 `GetSourceAttributes` 都是）——
    /// 只包不交的话，Frame Server 读属性时日志里一行都不会出现。
    ComPtr<LoggingAttributes> m_publicAttributes;

    std::unique_ptr<IFrameSource> m_frameSource;

    // 固定格式：这个源的生命周期里分辨率不变。要支持动态改格式得实现
    // IMFMediaSource2::SetMediaType —— 明确不做（见计划「不做」那段）。
    UINT32 m_width = kDefaultWidth;
    UINT32 m_height = kDefaultHeight;
    UINT32 m_stride = kDefaultWidth;
    UINT32 m_fps = kDefaultFps;

    SourceState m_state = SourceState::Stopped;
    bool m_shutdown = false;

    /// 缓冲类型。见 `BufferKind`。
    BufferKind m_bufferKind = BufferKind::Unknown;

    /// 产出过的样本数，只服务于日志节流。
    UINT64 m_sampleCount = 0;

    /// `IKsControl` 被调用的次数。Frame Server 一上来就问了 18 次，之后每次
    /// 想读/写「摄像头控制」都会再问 —— 全打会刷屏，所以只打前几次和每 100 次。
    UINT64 m_ksControlCount = 0;
};

}  // namespace vcam
