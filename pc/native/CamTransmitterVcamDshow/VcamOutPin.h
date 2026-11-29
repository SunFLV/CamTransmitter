#pragma once

#include "DshowCommon.h"
#include "FrameSource.h"

#include <memory>
#include <string>

namespace vcam {

class VcamFilter;

/// 输出脚的名字。`IPin::QueryPinInfo` 报的就是它，`VcamFilter::FindPin` 也按它比对。
constexpr wchar_t kCapturePinName[] = L"Capture";

/// 停推流线程时**一次**等待的墙钟上限（毫秒）。
///
/// 第一次等这么久，没退出就 `Decommit` 分配器再等这么久。两次是刻意分开的：
/// 正常路径（sink 会及时还缓冲）第一次就该退出，多等的一秒是白等；
/// 而卡住的路径需要先证明「只靠停事件叫不醒它」，才轮到 Decommit 出场。
/// 日志里会把实际等到的结果写清楚 —— 「按钮按下三秒后画面才停」和
/// 「按钮按下十几毫秒就停了」是两种完全不同的体验，只有日志能区分。
constexpr DWORD kStreamStopWaitMs = 3000;

/// 采集输出脚。手写 `IPin` + `IAMStreamConfig` + `IKsPropertySet`。
///
/// ---------------------------------------------------------------------------
/// 引用计数的方向（**和 MF 那侧刻意不同，别照抄那边**）
///
///   * 滤镜强引用这个脚（`ComPtr<VcamOutPin>`）。
///   * 这个脚**不强引用滤镜**（`m_pFilter` 是裸指针），而且滤镜在析构时会
///     调 [Detach] 把它清成 nullptr。
///
/// 为什么不做成标准的「脚也 AddRef 滤镜」：那是一个环，而环的代价是
/// `DllCanUnloadNow()` 永远回 S_FALSE —— 「图拆完了 DLL 能不能卸」这件事
/// 就变成了靠运气。这里把方向定死之后，卸载的证明只需要一句话：
/// **脚不会让滤镜活着，滤镜一死脚就失效**（失效之后所有方法返回 E_UNEXPECTED，
/// 而不是访问野指针）。
///
/// 那「应用拿着脚、把滤镜放了」怎么办：脚之所以还能被调用，是因为应用自己
/// 加过引用；此时它是一个**惰性对象**（见 [CheckFilterAlive]），
/// 这也正是 `IPin` 在真实世界里的语义 —— 脱离滤镜的脚本来就没有意义。
/// ---------------------------------------------------------------------------
class VcamOutPin final : public IPin, public IAMStreamConfig, public IKsPropertySet {
public:
    /// `pFilter` 不 AddRef（见上面的类注释）。`ppPin` 初始引用计数为 1。
    static HRESULT Create(VcamFilter* pFilter, VcamOutPin** ppPin);

    /// 滤镜析构时调：把回指切断。调用之后这个脚是**惰性**的。
    /// 幂等；如果推流线程还活着，会先把它停掉（带上限，见 [kStreamStopWaitMs]）。
    void Detach();

    // ---- 滤镜调用的内部接口（不走 COM）----

    /// 从 Stopped 出来：Commit 分配器、建帧源、开推流线程。没连上的话什么也不做。
    HRESULT Active();

    /// 回到 Stopped：停线程、关帧源、Decommit 分配器。可以被重复调用。
    HRESULT Inactive();

    /// 推流线程已经交出去多少帧（给状态显示和日志用）。
    UINT64 DeliveredFrames() const;

    /// 推流线程最后碰到的错误（S_OK = 没出错）。
    HRESULT StreamError() const;

    // ---- IPin ----
    STDMETHOD(Connect)(IPin* pReceivePin, const AM_MEDIA_TYPE* pmt) override;
    STDMETHOD(ReceiveConnection)(IPin* pConnector, const AM_MEDIA_TYPE* pmt) override;
    STDMETHOD(Disconnect)() override;
    STDMETHOD(ConnectedTo)(IPin** ppPin) override;
    STDMETHOD(ConnectionMediaType)(AM_MEDIA_TYPE* pmt) override;
    STDMETHOD(QueryPinInfo)(PIN_INFO* pInfo) override;
    STDMETHOD(QueryDirection)(PIN_DIRECTION* pPinDir) override;
    STDMETHOD(QueryId)(LPWSTR* Id) override;
    STDMETHOD(QueryAccept)(const AM_MEDIA_TYPE* pmt) override;
    STDMETHOD(EnumMediaTypes)(IEnumMediaTypes** ppEnum) override;
    STDMETHOD(QueryInternalConnections)(IPin** apPin, ULONG* nPin) override;
    STDMETHOD(EndOfStream)() override;
    STDMETHOD(BeginFlush)() override;
    STDMETHOD(EndFlush)() override;
    STDMETHOD(NewSegment)(REFERENCE_TIME tStart, REFERENCE_TIME tStop,
                          double dRate) override;

    // ---- IAMStreamConfig ----
    STDMETHOD(SetFormat)(AM_MEDIA_TYPE* pmt) override;
    STDMETHOD(GetFormat)(AM_MEDIA_TYPE** ppmt) override;
    STDMETHOD(GetNumberOfCapabilities)(int* piCount, int* piSize) override;
    STDMETHOD(GetStreamCaps)(int iIndex, AM_MEDIA_TYPE** ppmt, BYTE* pSCC) override;

    // ---- IKsPropertySet ----
    STDMETHOD(Set)(REFGUID guidPropSet, DWORD dwPropID, LPVOID pInstanceData,
                   DWORD cbInstanceData, LPVOID pPropData, DWORD cbPropData) override;
    STDMETHOD(Get)(REFGUID guidPropSet, DWORD dwPropID, LPVOID pInstanceData,
                   DWORD cbInstanceData, LPVOID pPropData, DWORD cbPropData,
                   DWORD* pcbReturned) override;
    STDMETHOD(QuerySupported)(REFGUID guidPropSet, DWORD dwPropID,
                              DWORD* pTypeSupport) override;

    // ---- IUnknown ----
    STDMETHOD(QueryInterface)(REFIID riid, void** ppv) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;

private:
    explicit VcamOutPin(VcamFilter* pFilter);
    ~VcamOutPin();
    VcamOutPin(const VcamOutPin&) = delete;
    VcamOutPin& operator=(const VcamOutPin&) = delete;

    /// 推流线程的一整套状态。
    ///
    /// ★ **单独一个对象、自己带引用计数、线程自己也持一份**，这是为了
    ///   「线程卡住时还能安全地把脚拆掉」。
    ///
    ///   如果线程直接用 `this` 上的成员，那么 `Stop()` 等超时之后就没有第三条路：
    ///   要么无限等（拆图可能永远不返回），要么释放对象（线程醒来即在野指针上跑）。
    ///   把线程要碰的东西全搬进这个对象之后，两条路都成立：正常时它随脚一起走，
    ///   病态时**放弃它**（内存泄漏若干字节）而线程自始至终只碰自己那份状态。
    ///
    ///   顺带解决第二个问题：`Disconnect()` 会把脚上的分配器和下游 pin 清掉，
    ///   而线程正在用它们。线程持有的是自己的 ComPtr 副本，不受影响。
    struct StreamContext {
        /// 构造 / 析构各动一次 `g_cDllRefs`（见 `ClassFactory.h` 里那条规矩）。
        ///
        /// ★ 它**不是**一个交给 COM 的对象，所以按那条规矩的字面意思是轮不到它的 ——
        ///   而这条正是「照字面意思办就会漏」的地方。
        ///
        ///   饿死那条路上（`StopStreaming` 等两次都没等到），脚已经被拆掉、
        ///   `g_cDllRefs` 跟着降到 0，而**线程还在这份对象上执行本 DLL 的代码**。
        ///   下一个 `CoFreeUnusedLibraries` 就会把正在跑的映像卸掉 —— 崩溃在
        ///   别人的进程里，且时序上极难复现。
        ///
        ///   计数器问的是「还有东西活着吗」，这里问的是「现在能卸吗」，是同一个问题。
        ///   所以「谁的代码还在跑」也算持有者，哪怕它从没跟 COM 打过交道。
        ///   代价：真卡死那条路上计数永远下不来、模块卸不掉 —— 那是**正确的保守**，
        ///   线程还在映像里，本来就不该卸。
        StreamContext();
        ~StreamContext();

        ComPtr<IMemAllocator> allocator;
        ComPtr<IMemInputPin> inputPin;
        ComPtr<IPin> connectedPin;
        std::unique_ptr<IFrameSource> frameSource;

        /// 手动重置事件。置位 = 「请退出」。所有等待都等它，所以停是即时的。
        HANDLE hStop = nullptr;
        /// 线程句柄。由创建者关闭（不是由线程自己关 —— 那会让等待方拿不到句柄）。
        HANDLE hThread = nullptr;

        UINT32 width = 0;
        UINT32 height = 0;
        UINT32 stride = 0;
        /// 一帧的时长，100ns。
        LONGLONG frameDuration = 0;
        /// 本轮流时间的起点（QPC 100ns）。sample 时间 = 帧号 × 时长，
        /// 帧号由「已经过去多少时间」算出来 —— 见 `VcamOutPin.cpp` 里那段说明。
        LONGLONG startHns = 0;

        LONG refCount = 1;
        /// 推流循环。**只碰本对象的成员**，绝不回调 `VcamFilter` ——
        /// 理由见 `VcamFilter` 类注释里那句「推流线程绝不回调这个对象」。
        void ThreadProc();

        void AddRef() { InterlockedIncrement(&refCount); }
        /// 返回 true = 这次调用把对象释放掉了，**调用方此后不得再碰它**。
        bool Release() { return InterlockedDecrement(&refCount) == 0; }

        // 线程和状态查询之间的两栏。`deliveredFrames` 用无符号 64 位读；
        // 两个字段都只做「读数」，不需要和推流线程做任何同步。
        volatile LONG64 deliveredFrames = 0;
        volatile LONG streamError = S_OK;
    };

    HRESULT CheckFilterAlive() const;

    /// 线程入口和收尾都做成静态成员（而不是匿名 namespace 里的自由函数），
    /// 只为一个理由：`StreamContext` 是私有嵌套类型，自由函数碰不到它。
    static DWORD WINAPI StreamThreadEntry(void* param);
    static void DestroyStreamContext(StreamContext* ctx);

    /// 连接的协商：拿下游的分配器（拿不到就自己造 `CLSID_MemoryAllocator`），
    /// 按一帧的大小设属性。**不 Commit** —— Commit 是 [Active] 的事。
    HRESULT DecideAllocator(IMemInputPin* pInputPin, IMemAllocator** ppAllocator);

    /// 按当前几何造一个媒体类型（CoTaskMemAlloc，调用方 DeleteMediaType）。
    HRESULT BuildCurrentMediaType(AM_MEDIA_TYPE** ppmt) const;

    /// 把进来的媒体类型和当前几何比对。返回 S_OK / VFW_E_INVALIDMEDIATYPE 等。
    HRESULT ValidateMediaType(const AM_MEDIA_TYPE* pmt) const;

    HRESULT StartStreaming();
    void StopStreaming();

    long m_refCount = 1;

    /// **借用**，滤镜析构时会被 [Detach] 清空。见类注释。
    VcamFilter* m_pFilter = nullptr;
    /// 脚名。`QueryPinInfo` 那边要的是一块 `WCHAR[]`，所以存成 `std::wstring`
    /// 然后 `lstrcpynW` 拷进去 —— 两边各存一份字面量容易改一处忘一处。
    std::wstring m_pinName = kCapturePinName;

    ComPtr<IPin> m_pConnectedPin;
    ComPtr<IMemInputPin> m_pInputPin;
    ComPtr<IMemAllocator> m_pAllocator;

    /// 当前声明的格式。`Create` 的时候从 `vcamrc` 读一次，之后**不再变**
    /// （除非应用调 `SetFormat` 成同一个几何 —— 那等于没变）。
    ///
    /// 为什么不每次 `GetStreamCaps` 都重读配置：媒体类型一旦被下游拿到，
    /// 就必须在整个连接期内稳定。中途换几何的正确做法是「应用重开一次摄像头」，
    /// 见 `docs/dshow-backend.md`。
    AM_MEDIA_TYPE m_mt{};
    UINT32 m_width = 0;
    UINT32 m_height = 0;
    UINT32 m_fps = 0;
    UINT32 m_stride = 0;

    /// 推流上下文。NotNull = 正在跑。所有权规则见 [StreamContext]。
    StreamContext* m_stream = nullptr;
};

}  // namespace vcam
