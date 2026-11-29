#include "DshowSelfTest.h"

#include "Guids.h"
#include "ShmemFrameSource.h"  // 契约那两个结构（vcam::ShmemHeader / ShmemSlot）

#include <dshow.h>
#include <dvdmedia.h>
#include <oaidl.h>    // IPropertyBag（`vcamctl list` 读 FriendlyName 用）
#include <objbase.h>  // CoInitializeEx（它是公开的 COM 初始化入口，不在 ole32.h 里）
// VariantInit / VariantClear 在 oleauto.h 里，**不在** oaidl.h 里 ——
// 少了它就是两条 LNK2019，而错误里出现的名字和「属性包」看着毫无关系。
#include <oleauto.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// ===========================================================================
// 自检怎么跑（轮次表）
//
//   1  新图        —— 新 graph、从类工厂新造一个滤镜、新 sink，连上再 Run
//   2  不拆连接再 Run —— 只 Stop 再 Run，连接一个字不动（"重开一次摄像头"的样子）
//   3  全拆重建    —— 全拆掉、丢掉 graph、再造一套新的。这一轮顺带覆盖
//                     「下游不提供分配器」那条路（见 kProvideAllocatorAtC）
//   4  内容轮      —— 共享内存那一段：无写方必须是彩条且不是黑；写方出现必须
//                     看到它的帧；写方消失必须**重复上一帧**而不是退回彩条
//   5  饿死·可解救 —— sink 扣住样本 ~4.5 s。证明「等一次 → Decommit → 再等一次」
//                     能把一个慢（但没坏）的下游救回来，线程被正常 join 掉
//   6  饿死·真卡死 —— sink 一直不还。走「放弃等待」那条路（默认不跑，见 --slow）
//
// ★ 顺序是有约束的，不是随便排的：
//   * 4 必须在 1/2/3 之后 —— 它要往共享内存段里写东西，而段是滤镜 Active 时建的，
//     前几轮每轮都会重建一次。放在后面跑，段就只属于第 4 轮。
//   * 6 必须是**最后一个**，而且跑完之后绝对不能再 `FreeLibrary`（那一轮里推流
//     线程是故意被放弃的，它还在本 DLL 的映像里跑）。
//
// ★ 每一轮都自己问 DLL 要一个 `IClassFactory`，用完立刻放掉 —— 因为持有工厂本身
//   就会让 `g_cDllRefs` 加一（见 ClassFactory.h 那条规矩）。想用 `DllCanUnloadNow`
//   当判据，就不能在探的那一刻还攥着工厂不放。
//
// ★ COM 单元：整个自检跑在 **MTA**（`COINIT_MULTITHREADED`）。这不是省事 ——
//   我们的滤镜和 pin 都是自由线程对象，STA 下跨单元调用要靠 proxy/stub，
//   而我们只注册了进程内服务器、没有任何代理。真消费者（ffmpeg、OBS）在工作线程上
//   建图，等价于 MTA。所以这里选 MTA 是**如实**，不是偷懒。
// ===========================================================================

namespace vcamctl {
namespace {

constexpr REFERENCE_TIME kOneSecond = 10000000LL;

/// 每轮收几帧。6 帧够看出「时间戳在走」和「步长对不对」，又不至于把日志刷满。
constexpr int kFramesPerRound = 6;

/// 等帧的墙钟上限。30 fps 下 6 帧是 200 ms，给到 5 秒是留给「机器正忙」的余量。
constexpr DWORD kFrameWaitMs = 5000;

/// 第 3 轮故意让下游**不**提供分配器，走 `DecideAllocator` 的第 ② 条路
/// （源自建 `CLSID_MemoryAllocator`）。两条路真消费者都会遇到，
/// 而且它们的失败症状完全不同，所以两条都得走一遍。
constexpr bool kProvideAllocatorAtC = false;

/// 饿死轮里 sink 扣住样本多久（可解救那条）。
///
/// 必须**明显大于** `kStreamStopWaitMs`（3 秒）：否则第一段等待就直接成功了，
/// 那条 Decommit 救援路根本没被走到，而这一轮的全部意义就是走它。
constexpr DWORD kRescueBlockMs = 4500;

/// 自检自己的段名。`ResolveSectionName` 认环境变量 `CAMTRANSMITTER_VCAM_SHMEM`，
/// 这里就靠它 —— 设成这个名字之后，滤镜和本文件里的测试写方会用同一个私有段，
/// **不会撞上真机上正在跑的那一对段和事件**。
constexpr wchar_t kTestSectionName[] = L"Local\\CamTransmitter.VCam.dshowselftest";

/// 测试写方画在 Y 平面上的东西：
///   第 0 行的前 [kHeadBytes] 个字节 = `kWriterMarkerBase + (帧号 & 0x0F)`
///     （**逐帧不同**，所以「来了新帧」和「重复上一帧」一眼能分开）
///   其余 Y = `kWriterLuma`
///   UV     = `kWriterChroma`（中性，这一轮不看）
///
/// 挑 0xB0 是因为它离得很远：合成彩条第 0 行是亮度斜坡（起点 16），
/// 中间那条色带大致落在 78~235。于是「彩条 / 黑帧 / 写方的帧」三个来源互不混淆。
constexpr BYTE kWriterMarkerBase = 0xB0;
constexpr BYTE kWriterLuma = 100;
constexpr BYTE kWriterChroma = 128;

/// sink 从每帧头上抄几个字节。
constexpr int kHeadBytes = 32;

/// 进度痕迹。**故意留着，不是调完就删的临时脚手架。**
///
/// 这个自检存在的理由之一就是抓「拆图会不会卡死」，而真卡死的时候进程是被杀掉的
/// （见 [RunDshowSelfTest] 里那句 `setvbuf`）—— 那时候唯一有用的信息就是
/// 「上一次走到哪一步」。所以每个**可能无限阻塞**的调用前面都留一行。
///
/// 刻意做得很轻：一行一个动作、不带时间戳、不带帧号，让「停在哪一行」一眼可见，
/// 也让 diff 里这些行可以整片地看。
void Trace(const wchar_t* what) {
    wprintf(L"    · %ls\n", what);
}

// ---------------------------------------------------------------------------
// 本进程里 LoadLibrary 进来的那一份 DLL
// ---------------------------------------------------------------------------

using DllGetClassObjectFn = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, void**);
using DllCanUnloadNowFn = HRESULT(STDAPICALLTYPE*)();

struct Dll {
    HMODULE module = nullptr;
    DllGetClassObjectFn getClassObject = nullptr;
    DllCanUnloadNowFn canUnload = nullptr;

    /// 要一个新的类工厂。**用完就放** —— 见文件顶上的说明。
    ///
    /// ★ 这里**不能**写 `IID_PPV_ARGS(out)`：那个宏要展开成 `__uuidof(**out)`，
    ///   而 `ComPtr` 没有 `operator*`（`IID_PPV_ARGS(&comPtr)` 那个常见写法靠的是
    ///   `operator&` 返回的 `ComPtrRef`，和这里是两回事）。手动收一次裸指针再
    ///   `Attach` 更直白：谁加了引用、谁接手，一眼看得见。
    HRESULT MakeFactory(ComPtr<IClassFactory>* out) const {
        if (out == nullptr) return E_POINTER;
        IClassFactory* raw = nullptr;
        const HRESULT hr = getClassObject(CLSID_CamTransmitterVcamDshow,
                                         __uuidof(IClassFactory),
                                         reinterpret_cast<void**>(&raw));
        if (FAILED(hr)) return hr;
        out->Attach(raw);
        return S_OK;
    }

    /// 模块现在能不能卸。放掉所有对象之后它必须回 `S_OK`（没有引用环），
    /// 而推流线程还在跑的时候它必须回 `S_FALSE`（线程本身也是持有者）。
    HRESULT CanUnload() const { return canUnload != nullptr ? canUnload() : E_FAIL; }
};

// ---------------------------------------------------------------------------
// sink 记录下来的东西
// ---------------------------------------------------------------------------

struct SampleRecord {
    REFERENCE_TIME start = 0;
    REFERENCE_TIME end = 0;
    LONG length = 0;
    bool discontinuity = false;
    bool syncPoint = false;
    /// 第一行前 [kHeadBytes] 个字节。
    BYTE head[kHeadBytes] = {};
    /// 「画面正中间」的一个字节（第 h/2 行、第 w/2 列）。
    ///
    /// 为什么非要看中间：合成彩条第 0 行是**横向亮度斜坡**，它的起点正好是纯黑（16）——
    /// 只看头顶那 32 个字节的话，「彩条」和「全黑帧」看起来一模一样。
    /// 而画面中间那一列永远落在色条带上（或者那根移动的白条上），一定不是 16。
    /// 有这一对，「彩条 / 黑帧 / 写方的帧」三个来源就完全分得开了。
    BYTE middle = 0;
    bool haveMiddle = false;
};

/// sink 和测试之间共享的一坨状态。**sink 在推流线程上写、测试在主线程上读**，
/// 所以每一栏都走 `cs`。
class SinkState {
public:
    SinkState() {
        InitializeCriticalSection(&cs);
        hProgress = CreateEventW(nullptr, FALSE /*自动重置*/, FALSE, nullptr);
        hEnteredGate = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        hGate = CreateEventW(nullptr, TRUE /*手动重置*/, FALSE, nullptr);
    }
    ~SinkState() {
        if (hProgress != nullptr) CloseHandle(hProgress);
        if (hEnteredGate != nullptr) CloseHandle(hEnteredGate);
        if (hGate != nullptr) CloseHandle(hGate);
        DeleteCriticalSection(&cs);
    }
    SinkState(const SinkState&) = delete;
    SinkState& operator=(const SinkState&) = delete;

    CRITICAL_SECTION cs{};

    std::vector<SampleRecord> samples;
    int newSegmentCalls = 0;
    int endOfStreamCalls = 0;
    bool allocatorNotified = false;
    bool allocatorReadOnly = false;
    bool providedAllocator = false;
    int receiveCalls = 0;

    /// 连接时谈成的媒体类型里的几何。sink 用它算「画面正中间」在哪。
    UINT32 width = 0;
    UINT32 height = 0;
    UINT32 fps = 0;
    LONG expectedBytes = 0;

    /// 每记录一帧就 SetEvent 一次，测试那边靠它等而不是轮询。
    HANDLE hProgress = nullptr;

    /// `Receive` 进入阻塞之前 SetEvent 一次。测试**必须**等它 ——
    /// 否则「调用 Stop 时线程恰好在推流循环的睡眠里」（那是 99% 的时间）
    /// 会让饿死轮什么都没饿到，而那一轮会**假装**通过。
    HANDLE hEnteredGate = nullptr;
    HANDLE hGate = nullptr;
    DWORD gateMs = 0;
    bool gateArmed = false;

    size_t Count() {
        EnterCriticalSection(&cs);
        const size_t n = samples.size();
        LeaveCriticalSection(&cs);
        return n;
    }

    SampleRecord At(size_t i) {
        EnterCriticalSection(&cs);
        const SampleRecord r = (i < samples.size()) ? samples[i] : SampleRecord{};
        LeaveCriticalSection(&cs);
        return r;
    }

    /// 从 `from` 开始，等到攒够 `count` 帧或者超时。返回实际攒到的帧数。
    ///
    /// 等待用的是 sink 置的进度事件而不是 `Sleep` 轮询：帧是 33 ms 一格的，
    /// 轮询要么太密（白烧 CPU）要么太疏（把「来了几帧」量错）。
    size_t WaitFor(size_t from, size_t count, DWORD timeoutMs) {
        const ULONGLONG deadline = GetTickCount64() + timeoutMs;
        for (;;) {
            const size_t have = Count();
            if (have >= from + count) return have - from;
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) return (have > from) ? (have - from) : 0;
            WaitForSingleObject(hProgress, static_cast<DWORD>(deadline - now));
        }
    }

    /// 武装阻塞闸门：**下一次** `Receive` 会先置 `hEnteredGate` 再等 `ms`（0 = 一直等）。
    void ArmGate(DWORD ms) {
        EnterCriticalSection(&cs);
        gateMs = ms;
        gateArmed = true;
        LeaveCriticalSection(&cs);
        ResetEvent(hGate);
    }

    /// 真正传给 `WaitForSingleObject` 的超时值。
    ///
    /// ★★ 这里有个**非常容易踩的坑**：Win32 的 `WaitForSingleObject` 里
    /// **0 的意思是「不等，看一眼就返回」**，而「一直等」是 `INFINITE`
    /// （`0xFFFFFFFF`）。两者相差 40 亿，写错了不会有任何报错 ——
    /// 第 6 轮（饿死·真卡死）第一版就是直接把 `gateMs` 传进去的，于是
    /// 「一直按住」变成了「立刻放手」：线程照常退出、Stop 只花 15 ms，
    /// 而那一轮的断言（模块必须被线程钉住）就一直失败。
    /// 所以这一层转换单独放一个函数，别在调用点手写。
    DWORD GateWaitMs() const { return (gateMs == 0) ? INFINITE : gateMs; }
};

// ---------------------------------------------------------------------------
// 自写的 sink 滤镜
//
// 它只做三件事：接样本、把要看的东西记下来、（饿死轮里）按住不放。
//
// 手写而不是用 Sample Grabber / Null Renderer，理由和滤镜那一侧一样：这台机器上
// 没有 baseclasses（`streams.h` 不在整个 Kits 树里）。而更实际的一条是 ——
// 我们要**能按住 Receive**，那是现成组件给不了的控制点，而「下游卡住时拆图会不会死」
// 这件事只有它能验。
// ---------------------------------------------------------------------------

class SinkFilter;

class SinkPin final : public IPin, public IMemInputPin {
public:
    SinkPin(SinkState* state, SinkFilter* filter, bool provideAllocator)
        : m_state(state), m_filter(filter), m_provideAllocator(provideAllocator) {}

    // ---- IPin ----
    STDMETHOD(Connect)(IPin* pReceivePin, const AM_MEDIA_TYPE* pmt) override {
        // 输入脚不主动连出去。baseclasses 里 `CBaseInputPin::Connect` 也是这么答的。
        (void)pReceivePin;
        (void)pmt;
        return E_UNEXPECTED;
    }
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
    STDMETHOD(EndOfStream)();
    STDMETHOD(BeginFlush)();
    STDMETHOD(EndFlush)();
    STDMETHOD(NewSegment)(REFERENCE_TIME tStart, REFERENCE_TIME tStop, double dRate);

    // ---- IMemInputPin ----
    STDMETHOD(GetAllocator)(IMemAllocator** ppAllocator) override;
    STDMETHOD(NotifyAllocator)(IMemAllocator* pAllocator, BOOL bReadOnly) override;
    STDMETHOD(GetAllocatorRequirements)(ALLOCATOR_PROPERTIES* pProps) override;
    STDMETHOD(Receive)(IMediaSample* pSample) override;
    STDMETHOD(ReceiveMultiple)(IMediaSample** pSamples, long nSamples, long* nProcessed) override;
    STDMETHOD(ReceiveCanBlock)() override;

    // ---- IUnknown ----
    STDMETHOD(QueryInterface)(REFIID riid, void** ppv) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;

private:
    ~SinkPin() = default;

    long m_ref = 1;
    SinkState* m_state;    ///< 借用，测试持有
    SinkFilter* m_filter;  ///< 借用，构造方持有
    bool m_provideAllocator = true;

    ComPtr<IPin> m_connector;
    ComPtr<IMemAllocator> m_ownAllocator;
};

/// 输入脚的枚举器。只有一路，但图管理器**一定会**枚举 —— 不实现的话 `AddFilter`
/// 之后的第一步就失败，而错误会指向「滤镜没连上」这种完全无关的方向。
class SinkEnumPins final : public IEnumPins {
public:
    SinkEnumPins(SinkFilter* filter, SinkPin* pin) : m_filter(filter), m_pin(pin) {}

    /// **必须真的推进位置，末尾一定要回 `S_FALSE`。**
    ///
    /// 只有一路脚，很容易写成「永远回同一个 pin 的 S_OK」—— 那样就完了：
    /// 调用方是照 `while (Next(1, &pin, &n) == S_OK)` 写的（图管理器枚举脚
    /// 就是这条），永远回 S_OK 的枚举器会把它送进死循环。
    ///
    /// 症状极难反推：`IMediaControl::Run()` 一声不响地卡死，**而滤镜那条日志
    /// 一行都不多** —— 因为图管理器那时还没走到任何滤镜方法上，它卡在枚举脚里。
    /// 第一版就是这样的，查了整整一轮。（DLL 那边 `Enumerators.cpp` 的
    /// `PinEnumerator` 是照着 libstdc++ 的常规写法写的，一直是对的；错的是
    /// 这个临时 sink。）
    STDMETHOD(Next)(ULONG cPins, IPin** ppPins, ULONG* pcFetched) override {
        if (ppPins == nullptr) return E_POINTER;
        // 约定：可能取多于一个时必须给 pcFetched。
        if (cPins != 1 && pcFetched == nullptr) return E_INVALIDARG;
        const ULONG remaining = (m_pos == 0) ? 1 : 0;
        const ULONG fetched = (cPins < remaining) ? cPins : remaining;
        if (pcFetched != nullptr) *pcFetched = fetched;
        if (fetched == 0) return S_FALSE;
        m_pos += fetched;
        // ★ 必须给一份**新的引用**（QueryInterface 内部会 AddRef）。
        //   把 m_pin 裸交出去的话，调用方 Release 的是我们那一份。
        return m_pin->QueryInterface(IID_IPin, reinterpret_cast<void**>(ppPins));
    }
    STDMETHOD(Skip)(ULONG cPins) override {
        if (cPins == 0) return S_OK;
        if (m_pos != 0) return S_FALSE;  // 已经在末尾，一个也跳不过去
        m_pos = 1;
        return (cPins == 1) ? S_OK : S_FALSE;
    }
    STDMETHOD(Reset)() override {
        m_pos = 0;
        return S_OK;
    }
    STDMETHOD(Clone)(IEnumPins** ppEnum) override {
        if (ppEnum == nullptr) return E_POINTER;
        SinkEnumPins* clone = new (std::nothrow) SinkEnumPins(m_filter, m_pin.Get());
        if (clone == nullptr) return E_OUTOFMEMORY;
        clone->m_pos = m_pos;  // MSDN：Clone 是**同一位置**的副本，不是重置过的
        *ppEnum = clone;
        return S_OK;
    }
    STDMETHOD(QueryInterface)(REFIID riid, void** ppv) override {
        if (ppv == nullptr) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IEnumPins) {
            *ppv = static_cast<IEnumPins*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    STDMETHOD_(ULONG, AddRef)() override { return static_cast<ULONG>(InterlockedIncrement(&m_ref)); }
    STDMETHOD_(ULONG, Release)() override {
        const LONG n = InterlockedDecrement(&m_ref);
        if (n == 0) delete this;
        return static_cast<ULONG>(n);
    }

private:
    ~SinkEnumPins() = default;
    long m_ref = 1;
    SinkFilter* m_filter;
    ComPtr<SinkPin> m_pin;  ///< 持有引用：枚举器可能比调用方以为的活得久
    ULONG m_pos = 0;
};

/// sink 滤镜。基本上是个壳 —— 握手全在 `SinkPin` 上。
class SinkFilter final : public IBaseFilter {
public:
    SinkFilter(SinkState* state, bool provideAllocator) {
        m_pin.Attach(new (std::nothrow) SinkPin(state, this, provideAllocator));
    }

    SinkPin* Pin() const { return m_pin.Get(); }

    // ---- IBaseFilter（含 IMediaFilter / IPersist）----
    STDMETHOD(GetClassID)(CLSID* pClassID) override {
        if (pClassID == nullptr) return E_POINTER;
        // 一个只在本文件里有意义的假 CLSID。图管理器不靠它做任何事 ——
        // 我们是用裸指针 `AddFilter` 进去的，没经过注册表。
        *pClassID =
            CLSID{0x7e2a51d0, 0x3b6c, 0x4f18, {0x9d, 0x21, 0x5a, 0xc4, 0x60, 0x17, 0x8b, 0x33}};
        return S_OK;
    }
    STDMETHOD(Stop)() override { return ChangeState(State_Stopped); }
    STDMETHOD(Pause)() override { return ChangeState(State_Paused); }
    STDMETHOD(Run)(REFERENCE_TIME tStart) override {
        (void)tStart;
        return ChangeState(State_Running);
    }
    STDMETHOD(GetState)(DWORD dwMilliSecsTimeout, FILTER_STATE* pState) override;
    STDMETHOD(SetSyncSource)(IReferenceClock* pClock) override {
        m_clock = pClock;
        return S_OK;
    }
    STDMETHOD(GetSyncSource)(IReferenceClock** ppClock) override {
        if (ppClock == nullptr) return E_POINTER;
        *ppClock = nullptr;
        if (m_clock != nullptr) m_clock.CopyTo(ppClock);
        return S_OK;
    }
    STDMETHOD(EnumPins)(IEnumPins** ppEnum) override;
    STDMETHOD(FindPin)(LPCWSTR Id, IPin** ppPin) override;
    STDMETHOD(QueryFilterInfo)(FILTER_INFO* pInfo) override;
    STDMETHOD(JoinFilterGraph)(IFilterGraph* pGraph, LPCWSTR pName) override;
    STDMETHOD(QueryVendorInfo)(LPWSTR* pVendorInfo) override {
        if (pVendorInfo == nullptr) return E_POINTER;
        *pVendorInfo = nullptr;
        return E_NOTIMPL;
    }

    // ---- IUnknown ----
    STDMETHOD(QueryInterface)(REFIID riid, void** ppv) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;

    /// 状态转换。**必须真的记住状态** —— 见 [ChangeState] 的说明。
    HRESULT ChangeState(FILTER_STATE target);

private:
    ~SinkFilter() = default;

    long m_ref = 1;
    ComPtr<SinkPin> m_pin;
    /// `QueryFilterInfo` 要把图**连引用一起**交出去，所以必须存一份。
    ComPtr<IFilterGraph> m_graph;
    std::wstring m_name;
    ComPtr<IReferenceClock> m_clock;

    /// 本 sink 的状态。
    ///
    /// ★★ 这一栏**不是装饰，是必须的** ★★
    ///
    /// 第一版这里没有它：`Stop/Pause/Run` 一律 `return S_OK`，`GetState` 一律回
    /// `State_Stopped` —— 「反正这个 sink 没有状态机」。
    ///
    /// 结果是 `IMediaControl::Run()` **永远不返回**，而且**一个回调都到不了我们的源滤镜**
    /// （日志里 `推流开始` 那一行根本不出现，`Run` 之前一切正常）。
    /// 原因：Filter Graph Manager 在把图推到 Paused/Running 的时候会**逐个问每个滤镜
    /// `GetState`**，要等到所有滤镜都报出目标状态才继续（`CFilterGraph::ChangeState`
    /// 里那个「问一圈、没齐就 Sleep 一下再问」的循环）。一个永远回 `State_Stopped`
    /// 的滤镜让那个循环永远等不到齐 —— 死循环，而且**没有任何超时**。
    ///
    /// 这就是「图里塞了一个不像滤镜的滤镜」的代价：图管理器会拿状态机、时钟、
    /// 媒体类型这些约定去套它，坏掉的表现不是报错而是**卡住**。
    /// 教训写在这里，因为下一个自写 sink 的人会犯一模一样的错。
    FILTER_STATE m_state = State_Stopped;

    /// `GetState` 被问过几次（只打前几次，避免轮询循环把日志冲垮）。
    int m_getStateCalls = 0;
};

/// 状态名，只给痕迹用。
const wchar_t* StateName(FILTER_STATE s) {
    switch (s) {
        case State_Stopped: return L"Stopped";
        case State_Paused: return L"Paused";
        case State_Running: return L"Running";
        default: return L"?";
    }
}

// ---- SinkPin 的实现 ----

/// 这个媒体类型是不是我们认的 NV12。
///
/// **故意不复用滤镜那边的 `IsNv12Type`**：自检的价值有一半来自「另一份独立实现」。
/// 两边都调同一个函数的话，那个函数本身写错时两边一起错，谁也看不出来。
bool LooksLikeNv12(const AM_MEDIA_TYPE* pmt, UINT32* w, UINT32* h, UINT32* fps) {
    if (pmt == nullptr || pmt->pbFormat == nullptr) return false;
    if (pmt->majortype != MEDIATYPE_Video) return false;

    // 比 `subtype.Data1` 而不是 `== MEDIASUBTYPE_NV12`：Data1 就是 FOURCC 'NV12'
    // （'N' | 'V'<<8 | '1'<<16 | '2'<<24），这样这个比较不依赖 strmiids.lib 的值。
    if (pmt->subtype.Data1 != VCM_FOURCC('N', 'V', '1', '2')) return false;

    if (pmt->formattype == FORMAT_VideoInfo2 && pmt->cbFormat >= sizeof(VIDEOINFOHEADER2)) {
        const auto* vih2 = reinterpret_cast<const VIDEOINFOHEADER2*>(pmt->pbFormat);
        *w = static_cast<UINT32>(vih2->bmiHeader.biWidth);
        *h = static_cast<UINT32>(vih2->bmiHeader.biHeight);
        *fps = (vih2->AvgTimePerFrame > 0)
                   ? static_cast<UINT32>(kOneSecond / vih2->AvgTimePerFrame)
                   : 0;
        return *w != 0 && *h != 0;
    }
    if (pmt->formattype == FORMAT_VideoInfo && pmt->cbFormat >= sizeof(VIDEOINFOHEADER)) {
        const auto* vih = reinterpret_cast<const VIDEOINFOHEADER*>(pmt->pbFormat);
        *w = static_cast<UINT32>(vih->bmiHeader.biWidth);
        *h = static_cast<UINT32>(vih->bmiHeader.biHeight);
        *fps = (vih->AvgTimePerFrame > 0) ? static_cast<UINT32>(kOneSecond / vih->AvgTimePerFrame)
                                          : 0;
        return *w != 0 && *h != 0;
    }
    return false;
}

STDMETHODIMP SinkPin::ReceiveConnection(IPin* pConnector, const AM_MEDIA_TYPE* pmt) {
    if (pConnector == nullptr || pmt == nullptr) return E_POINTER;
    if (m_connector != nullptr) return VFW_E_ALREADY_CONNECTED;

    UINT32 w = 0, h = 0, fps = 0;
    if (!LooksLikeNv12(pmt, &w, &h, &fps)) return VFW_E_TYPE_NOT_ACCEPTED;

    // 源声明的是**紧密排列**（stride == width，和共享内存契约里那个 stride 同值）。
    // 这里按 width 算期望字节数，然后拿 sample 的 `GetActualDataLength` 去对 ——
    // 对不上就说明这个前提破了，而那正是「画面整体斜切」的前兆。
    m_state->width = w;
    m_state->height = h;
    m_state->fps = fps;
    m_state->expectedBytes = static_cast<LONG>(static_cast<UINT64>(w) * h * 3 / 2);
    m_connector = pConnector;
    return S_OK;
}

STDMETHODIMP SinkPin::Disconnect() {
    // ★ 先清自己这一侧再通知对方 —— 对方的 `Disconnect` 会回调回来，
    //   两边互相调就是栈溢出。源那边是同样的写法（`VcamOutPin::Disconnect`）。
    ComPtr<IPin> other = m_connector;
    m_connector.Reset();
    m_ownAllocator.Reset();
    if (other != nullptr) other->Disconnect();
    return S_OK;
}

STDMETHODIMP SinkPin::ConnectedTo(IPin** ppPin) {
    if (ppPin == nullptr) return E_POINTER;
    *ppPin = nullptr;
    if (m_connector == nullptr) return VFW_E_NOT_CONNECTED;
    return m_connector.CopyTo(ppPin);
}

STDMETHODIMP SinkPin::ConnectionMediaType(AM_MEDIA_TYPE* pmt) {
    if (pmt == nullptr) return E_POINTER;
    *pmt = AM_MEDIA_TYPE{};
    if (m_connector == nullptr) return VFW_E_NOT_CONNECTED;
    // 自检用不到内容（几何在 ReceiveConnection 里已经读出来了）。回 E_NOTIMPL
    // 会让某些消费者路径失败，但那些路径我们没走 —— 这里回一个「已连接」就够。
    pmt->majortype = MEDIATYPE_Video;
    return S_OK;
}

STDMETHODIMP SinkPin::QueryPinInfo(PIN_INFO* pInfo) {
    if (pInfo == nullptr) return E_POINTER;
    pInfo->pFilter = m_filter;
    if (m_filter != nullptr) m_filter->AddRef();  // 连引用一起交出去
    pInfo->dir = PINDIR_INPUT;
    lstrcpynW(pInfo->achName, L"Input", 128);
    return S_OK;
}

STDMETHODIMP SinkPin::QueryDirection(PIN_DIRECTION* pPinDir) {
    if (pPinDir == nullptr) return E_POINTER;
    *pPinDir = PINDIR_INPUT;
    return S_OK;
}

STDMETHODIMP SinkPin::QueryId(LPWSTR* Id) {
    if (Id == nullptr) return E_POINTER;
    const wchar_t* name = L"Input";
    const size_t bytes = (wcslen(name) + 1) * sizeof(wchar_t);
    auto* copy = static_cast<LPWSTR>(CoTaskMemAlloc(bytes));
    if (copy == nullptr) return E_OUTOFMEMORY;
    memcpy(copy, name, bytes);
    *Id = copy;
    return S_OK;
}

STDMETHODIMP SinkPin::QueryAccept(const AM_MEDIA_TYPE* pmt) {
    UINT32 w = 0, h = 0, fps = 0;
    return LooksLikeNv12(pmt, &w, &h, &fps) ? S_OK : S_FALSE;
}

STDMETHODIMP SinkPin::EnumMediaTypes(IEnumMediaTypes** ppEnum) {
    // 输入脚不声明候选类型 —— 上游给什么它接什么（`QueryAccept` 已经把过关了）。
    if (ppEnum != nullptr) *ppEnum = nullptr;
    return E_NOTIMPL;
}

STDMETHODIMP SinkPin::QueryInternalConnections(IPin** apPin, ULONG* nPin) {
    (void)apPin;
    if (nPin != nullptr) *nPin = 0;
    return E_NOTIMPL;
}

STDMETHODIMP SinkPin::EndOfStream() {
    EnterCriticalSection(&m_state->cs);
    ++m_state->endOfStreamCalls;
    LeaveCriticalSection(&m_state->cs);
    return S_OK;
}

STDMETHODIMP SinkPin::BeginFlush() { return S_OK; }
STDMETHODIMP SinkPin::EndFlush() { return S_OK; }

STDMETHODIMP SinkPin::NewSegment(REFERENCE_TIME tStart, REFERENCE_TIME tStop, double dRate) {
    (void)tStart;
    (void)tStop;
    (void)dRate;
    EnterCriticalSection(&m_state->cs);
    ++m_state->newSegmentCalls;
    LeaveCriticalSection(&m_state->cs);
    return S_OK;
}

STDMETHODIMP SinkPin::GetAllocator(IMemAllocator** ppAllocator) {
    if (ppAllocator == nullptr) return E_POINTER;
    *ppAllocator = nullptr;

    if (!m_provideAllocator) {
        // 走这一条 = 让上游自建分配器（`DecideAllocator` 的第 ② 条路）。
        // baseclasses 的输入脚在没连上时就是这么答的。
        return VFW_E_NOT_IN_GRAPH;
    }

    // 标准分配器。真消费者（渲染器、Sample Grabber）给上游的也是它或它的亲戚，
    // 所以这条路是「像真的一样」的那条。
    const HRESULT hr = CoCreateInstance(CLSID_MemoryAllocator, nullptr, CLSCTX_INPROC_SERVER,
                                        IID_PPV_ARGS(&m_ownAllocator));
    if (FAILED(hr)) return hr;
    EnterCriticalSection(&m_state->cs);
    m_state->providedAllocator = true;
    LeaveCriticalSection(&m_state->cs);
    return m_ownAllocator.CopyTo(ppAllocator);
}

STDMETHODIMP SinkPin::NotifyAllocator(IMemAllocator* pAllocator, BOOL bReadOnly) {
    (void)pAllocator;
    EnterCriticalSection(&m_state->cs);
    m_state->allocatorNotified = true;
    m_state->allocatorReadOnly = (bReadOnly != FALSE);
    LeaveCriticalSection(&m_state->cs);
    return S_OK;
}

STDMETHODIMP SinkPin::GetAllocatorRequirements(ALLOCATOR_PROPERTIES* pProps) {
    (void)pProps;
    return E_NOTIMPL;
}

STDMETHODIMP SinkPin::Receive(IMediaSample* pSample) {
    if (pSample == nullptr) return E_POINTER;

    SampleRecord rec;

    // ★ 每帧都必须有时间戳。没有的话渲染器没法对齐，而**这个自检就是来验它的**，
    //   所以缺了直接失败，不装作没看见。
    if (FAILED(pSample->GetTime(&rec.start, &rec.end))) return VFW_E_SAMPLE_TIME_NOT_SET;

    rec.length = pSample->GetActualDataLength();
    rec.discontinuity = (pSample->IsDiscontinuity() == S_OK);
    rec.syncPoint = (pSample->IsSyncPoint() == S_OK);

    BYTE* p = nullptr;
    if (SUCCEEDED(pSample->GetPointer(&p)) && p != nullptr) {
        memcpy(rec.head, p, kHeadBytes);

        // 「画面正中间」那一个字节。几何和期望长度在 `ReceiveConnection` 里已经谈好。
        const UINT32 w = m_state->width;
        const UINT32 h = m_state->height;
        if (w >= 2 && h >= 2) {
            const SIZE_T off = static_cast<SIZE_T>(h / 2) * w + (w / 2);
            if (off < static_cast<SIZE_T>(rec.length)) {
                rec.middle = p[off];
                rec.haveMiddle = true;
            }
        }
    }

    EnterCriticalSection(&m_state->cs);
    ++m_state->receiveCalls;
    m_state->samples.push_back(rec);
    const bool block = m_state->gateArmed;
    const DWORD blockMs = m_state->GateWaitMs();
    HANDLE gate = m_state->hGate;
    LeaveCriticalSection(&m_state->cs);

    SetEvent(m_state->hProgress);

    if (block) {
        // 饿死轮：先告诉测试「我进来了」，再按住不放。
        //
        // ★ 这两个动作的顺序是关键 —— 反过来的话测试可能在置事件之前就调 Stop，
        //   而那时线程还在推流循环的睡眠里（那是 99% 的时间），醒来看见停止信号
        //   就干净退出了。这一轮会一帧都没饿到，却显示通过。
        SetEvent(m_state->hEnteredGate);
        // `blockMs` 已经是 `GateWaitMs()` 换过的真超时值（0 → INFINITE），
        // 千万别在这里再判一次 `== 0` —— 那正是上面那个坑。
        WaitForSingleObject(gate, blockMs);
    }
    return S_OK;
}

STDMETHODIMP SinkPin::ReceiveMultiple(IMediaSample** pSamples, long nSamples, long* nProcessed) {
    if (pSamples == nullptr || nProcessed == nullptr) return E_POINTER;
    long done = 0;
    for (long i = 0; i < nSamples; ++i) {
        const HRESULT hr = Receive(pSamples[i]);
        if (FAILED(hr)) break;
        ++done;
    }
    *nProcessed = done;
    return S_OK;
}

STDMETHODIMP SinkPin::ReceiveCanBlock() {
    // 如实回答：饿死轮里它就是会块住。今天上游不看这一栏（`VcamOutPin` 从来没调过
    // 它），但真消费者会看，而一个说谎的答案只会让别人的设计跑偏。
    return S_OK;
}

STDMETHODIMP SinkPin::QueryInterface(REFIID riid, void** ppv) {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;
    if (riid == IID_IUnknown || riid == IID_IPin) {
        *ppv = static_cast<IPin*>(this);
    } else if (riid == IID_IMemInputPin) {
        *ppv = static_cast<IMemInputPin*>(this);
    } else {
        return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
}

STDMETHODIMP_(ULONG) SinkPin::AddRef() { return static_cast<ULONG>(InterlockedIncrement(&m_ref)); }

STDMETHODIMP_(ULONG) SinkPin::Release() {
    const LONG n = InterlockedDecrement(&m_ref);
    if (n == 0) delete this;
    return static_cast<ULONG>(n);
}

// ---- SinkFilter 的实现 ----

STDMETHODIMP SinkFilter::GetState(DWORD dwMilliSecsTimeout, FILTER_STATE* pState) {
    (void)dwMilliSecsTimeout;
    if (pState == nullptr) return E_POINTER;
    *pState = m_state;
    // 只打前几次：图管理器会把这一栏问成轮询，全打出来会把痕迹冲垮，
    // 而「有没有人在问我状态」这个信息前三次就够了。
    if (m_getStateCalls < 3) {
        wprintf(L"    · sink GetState -> %ls\n", StateName(m_state));
        ++m_getStateCalls;
    }
    // 永远回 S_OK，不回 VFW_S_STATE_INTERMEDIATE：这个 sink 没有异步中间态
    // （和 `VcamFilter::GetState` 同一个理由）。
    return S_OK;
}

HRESULT SinkFilter::ChangeState(FILTER_STATE target) {
    // 转换**必须真的记下来**：图管理器是靠 `GetState` 问「你到位了没有」来推进
    // 整张图的（`Run` 要所有滤镜都进 Running 才算成），对自己撒谎会把它绕进
    // 没完没了的等待里。滤镜像这样如实记账是基线的要求，不是这里才有的讲究。
    wprintf(L"    · sink %ls -> %ls\n", StateName(m_state), StateName(target));
    m_state = target;
    return S_OK;
}

STDMETHODIMP SinkFilter::EnumPins(IEnumPins** ppEnum) {
    if (ppEnum == nullptr) return E_POINTER;
    *ppEnum = new (std::nothrow) SinkEnumPins(this, m_pin.Get());
    return (*ppEnum != nullptr) ? S_OK : E_OUTOFMEMORY;
}

STDMETHODIMP SinkFilter::FindPin(LPCWSTR Id, IPin** ppPin) {
    if (ppPin == nullptr) return E_POINTER;
    *ppPin = nullptr;
    if (Id == nullptr) return E_POINTER;
    if (lstrcmpW(Id, L"Input") != 0) return VFW_E_NOT_FOUND;
    return m_pin->QueryInterface(IID_IPin, reinterpret_cast<void**>(ppPin));
}

STDMETHODIMP SinkFilter::QueryFilterInfo(FILTER_INFO* pInfo) {
    if (pInfo == nullptr) return E_POINTER;
    lstrcpynW(pInfo->achName, m_name.empty() ? L"sink" : m_name.c_str(), 128);
    // ★ 连引用一起交出去 —— 少一次 AddRef 的症状是拆图时随机崩，
    //   而且崩在 Filter Graph Manager 里（源那边是同一个坑）。
    pInfo->pGraph = m_graph.Get();
    if (pInfo->pGraph != nullptr) pInfo->pGraph->AddRef();
    return S_OK;
}

STDMETHODIMP SinkFilter::JoinFilterGraph(IFilterGraph* pGraph, LPCWSTR pName) {
    m_graph = pGraph;
    m_name = (pName != nullptr) ? pName : L"";
    return S_OK;
}

STDMETHODIMP SinkFilter::QueryInterface(REFIID riid, void** ppv) {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;
    if (riid == IID_IUnknown || riid == IID_IBaseFilter) {
        *ppv = static_cast<IBaseFilter*>(this);
    } else if (riid == IID_IPersist) {
        *ppv = static_cast<IPersist*>(this);
    } else if (riid == IID_IMediaFilter) {
        *ppv = static_cast<IMediaFilter*>(this);
    } else {
        return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
}

STDMETHODIMP_(ULONG) SinkFilter::AddRef() {
    return static_cast<ULONG>(InterlockedIncrement(&m_ref));
}

STDMETHODIMP_(ULONG) SinkFilter::Release() {
    const LONG n = InterlockedDecrement(&m_ref);
    if (n == 0) delete this;
    return static_cast<ULONG>(n);
}

// ---------------------------------------------------------------------------
// 一个图 + 一个 sink 的打包
// ---------------------------------------------------------------------------

struct GraphRun {
    HRESULT buildHr = E_FAIL;
    HRESULT connectHr = E_FAIL;
    HRESULT runHr = E_FAIL;

    ComPtr<IFilterGraph> graph;
    ComPtr<IMediaControl> control;
    ComPtr<IBaseFilter> source;  ///< 从 DLL 的类工厂造出来的
    /// sink 滤镜。★ 它**持有**自己那个脚，所以脚不用在这里再存一份 ——
    /// 多存一份只是多一个「谁先放」的问题，而那个问题的症状是偶发崩溃。
    ComPtr<SinkFilter> sink;
    ComPtr<IPin> sourcePin;

    /// 建图并连线。`provideAllocator` 见 `kProvideAllocatorAtC`。
    HRESULT Build(IClassFactory* factory, SinkState* state, const wchar_t* tag,
                  bool provideAllocator) {
        sink.Attach(new (std::nothrow) SinkFilter(state, provideAllocator));
        if (sink == nullptr) return E_OUTOFMEMORY;

        Trace(L"建图：CoCreateInstance(CLSID_FilterGraph)");
        buildHr = CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&graph));
        if (FAILED(buildHr)) return buildHr;

        // `IFilterGraph` 只给了 AddFilter/ConnectDirect；Run/Stop 在 `IMediaControl` 上。
        buildHr = graph.As(&control);
        if (FAILED(buildHr)) return buildHr;

        // 类工厂造滤镜。第二个参数 nullptr = 不是聚合（COM 的规矩）。
        Trace(L"建图：类工厂 CreateInstance（造采集滤镜）");
        buildHr = factory->CreateInstance(nullptr, IID_PPV_ARGS(&source));
        if (FAILED(buildHr)) return buildHr;

        // 名字要唯一：图里重名的 AddFilter 会失败。
        const std::wstring srcName = std::wstring(L"CamTransmitter ") + tag;
        const std::wstring sinkName = std::wstring(L"sink ") + tag;
        Trace(L"建图：AddFilter(采集滤镜)");
        buildHr = graph->AddFilter(source.Get(), srcName.c_str());
        if (FAILED(buildHr)) return buildHr;
        Trace(L"建图：AddFilter(sink)");
        buildHr = graph->AddFilter(sink.Get(), sinkName.c_str());
        if (FAILED(buildHr)) return buildHr;

        // ★ 输出脚是**枚举出来**的，不按名字写死。真消费者也是这么干的，
        //   而且这样自检不会因为改个脚名就和滤镜对不上。
        Trace(L"建图：枚举输出脚");
        buildHr = FindOutputPin(source.Get(), &sourcePin);
        if (FAILED(buildHr)) return buildHr;

        // 媒体类型传 nullptr = 「你自己挑一个」。真消费者也常常这么连。
        // sink 那个脚是**借用**着取的：它的命由 `sink` 那份引用管着，
        // 而这一整段里 `sink` 一定活着（两者都是本对象的成员）。
        Trace(L"建图：ConnectDirect（媒体类型交给上游自己挑）");
        connectHr = graph->ConnectDirect(sourcePin.Get(), sink->Pin(), nullptr);
        return connectHr;
    }

    static HRESULT FindOutputPin(IBaseFilter* filter, ComPtr<IPin>* out) {
        ComPtr<IEnumPins> en;
        HRESULT hr = filter->EnumPins(&en);
        if (FAILED(hr)) return hr;
        for (;;) {
            IPin* raw = nullptr;
            ULONG fetched = 0;
            hr = en->Next(1, &raw, &fetched);
            if (hr != S_OK || fetched != 1 || raw == nullptr) return VFW_E_NOT_FOUND;
            ComPtr<IPin> pin;
            pin.Attach(raw);
            PIN_DIRECTION dir = PINDIR_INPUT;
            if (SUCCEEDED(pin->QueryDirection(&dir)) && dir == PINDIR_OUTPUT) {
                *out = pin;
                return S_OK;
            }
        }
    }

    HRESULT Run() {
        Trace(L"IMediaControl::Run()");
        runHr = control->Run();
        Trace(L"IMediaControl::Run() 返回");
        return runHr;
    }

    /// 停图。**会等推流线程**（三联式：等 3 秒 → Decommit → 再等 3 秒 → 放弃），
    /// 所以最坏情况要 6 秒才回 —— 这个自检的量法就是围着这段计时做的。
    HRESULT StopGraph() {
        Trace(L"IMediaControl::Stop()");
        const HRESULT hr = control->Stop();
        Trace(L"IMediaControl::Stop() 返回");
        return hr;
    }

    /// 拆连接 + 从图里摘掉。**先 Stop**：`IPin::Disconnect` 在非 Stopped 下会拒。
    /// 可以重复调用（第二次 Stop 是空操作）。
    void Unhook() {
        if (control != nullptr) StopGraph();
        if (sourcePin != nullptr) {
            Trace(L"IPin::Disconnect");
            sourcePin->Disconnect();
        }
        if (graph != nullptr) {
            if (source != nullptr) graph->RemoveFilter(source.Get());
            if (sink != nullptr) graph->RemoveFilter(sink.Get());
        }
    }

    /// 把手里的引用全放掉。`keepSink` = 留住 sink 那一对（饿死轮要在放弃之后
    /// 继续拿它做断言，而且**不能**在线程还卡在里面的时候把对象析构掉）。
    void ReleaseAll(bool keepSink) {
        sourcePin.Reset();
        if (graph != nullptr) {
            if (source != nullptr) graph->RemoveFilter(source.Get());
            if (sink != nullptr) graph->RemoveFilter(sink.Get());
        }
        control.Reset();
        // ★ `graph.Reset()` 是**有可能阻塞**的一步：Filter Graph Manager 析构时会
        //   先把自己的状态收回去、再等内部那个工作线程结束。所以它前后也留痕 ——
        //   「拆图卡在释放图管理器上」和「卡在 Stop 上」是两个完全不同的方向。
        Trace(L"ReleaseAll：放掉 IFilterGraph");
        graph.Reset();
        source.Reset();
        if (!keepSink) {
            sink.Reset();
        }
    }
};

// ---------------------------------------------------------------------------
// 1/2/3 轮：帧本身的形状
// ---------------------------------------------------------------------------

struct FrameRound {
    int index = 0;
    bool restartOnly = false;  ///< 这一轮是「不拆连接再 Run」
    bool selfBuiltAllocator = false;
    HRESULT runHr = E_FAIL;
    HRESULT stopHr = E_FAIL;
    int got = 0;
    int newSegmentDelta = 0;
    DWORD stopWallMs = 0;
    LONG expectedBytes = 0;
    UINT32 width = 0;
    UINT32 height = 0;
    UINT32 fps = 0;
    int badStep = 0;  ///< 时间戳步长不是「整数格」的帧数
    int wrongLength = 0;
    int notSyncPoint = 0;
    int badEnd = 0;  ///< end - start 不等于一格
    int discontinuityCount = 0;
    bool firstOnGrid = false;
    bool ahead = false;  ///< 流时间跑到真实时间前面去了
    std::vector<SampleRecord> records;
};

/// 跑一轮：`g` 已经建好图并连上线（调用方负责）→ Run → 收帧 → Stop → 判定。
FrameRound RunFrameRound(int index, GraphRun* g, SinkState* st, bool restartOnly,
                         bool selfBuiltAllocator) {
    FrameRound r;
    r.index = index;
    r.restartOnly = restartOnly;
    r.selfBuiltAllocator = selfBuiltAllocator;
    r.expectedBytes = st->expectedBytes;
    r.width = st->width;
    r.height = st->height;
    r.fps = st->fps;

    size_t before = 0;
    int nsBefore = 0;
    {
        EnterCriticalSection(&st->cs);
        before = st->samples.size();
        nsBefore = st->newSegmentCalls;
        LeaveCriticalSection(&st->cs);
    }

    r.runHr = g->Run();
    if (FAILED(r.runHr)) return r;

    r.got = static_cast<int>(st->WaitFor(before, kFramesPerRound, kFrameWaitMs));
    Trace(L"等帧结束（收满了或者 5 秒超时）");

    // ★ Stop 要计时。它里面会等推流线程，而「等到」和「放弃等待」是两条完全不同的
    //   路 —— 正常路径必须是**毫秒级**的。这里量到的值就是那个上限的证据。
    const ULONGLONG t0 = GetTickCount64();
    r.stopHr = g->StopGraph();
    r.stopWallMs = static_cast<DWORD>(GetTickCount64() - t0);

    EnterCriticalSection(&st->cs);
    r.newSegmentDelta = st->newSegmentCalls - nsBefore;
    for (int i = 0; i < r.got && (before + i) < st->samples.size(); ++i) {
        r.records.push_back(st->samples[before + i]);
    }
    LeaveCriticalSection(&st->cs);

    // ---- 逐条断言 ----
    const REFERENCE_TIME frameDur =
        (r.fps != 0) ? (kOneSecond / static_cast<REFERENCE_TIME>(r.fps)) : (kOneSecond / 30);

    for (size_t i = 0; i < r.records.size(); ++i) {
        const SampleRecord& s = r.records[i];
        if (s.length != r.expectedBytes) ++r.wrongLength;
        if (s.end - s.start != frameDur) ++r.badEnd;
        if (!s.syncPoint) ++r.notSyncPoint;
        if (s.discontinuity) ++r.discontinuityCount;
        if (i == 0) {
            // 0 基：第一帧落在第 0 格上。机器极忙时可能落在第 1 格，所以判
            // 「是整格」而不是「恰好等于 0」—— 那是网络抖动，不是契约问题。
            r.firstOnGrid = (s.start >= 0) && (s.start % frameDur == 0);
        } else {
            const REFERENCE_TIME step = s.start - r.records[i - 1].start;
            if (step <= 0 || step % frameDur != 0) ++r.badStep;
        }
    }

    if (!r.records.empty()) {
        // ★ 流时间不许跑到真实时间前面。这一条是**照着 MF 那侧那次事故**加的：
        //   那边老实现每被拉一次就把时间戳加一格，几秒钟就跑到实时前面一百多秒，
        //   于是消费端一个「到点」的帧都等不到 —— 画面永远不出来，而错误一个都没有。
        //   这里给足余量（收到 6 帧至少要 6 格的时间，多算 1 秒墙钟，再乘 1.5），
        //   只抓「跑飞了」那种量级的偏差。
        const double streamSeconds =
            static_cast<double>(r.records.back().start) / static_cast<double>(kOneSecond);
        r.ahead = streamSeconds > (kFramesPerRound / 30.0 + 1.0) * 1.5;
    }
    return r;
}

bool FrameRoundIsGood(const FrameRound& r) {
    return SUCCEEDED(r.runHr) && SUCCEEDED(r.stopHr) && r.got == kFramesPerRound &&
           r.newSegmentDelta == 1 && r.badStep == 0 && r.wrongLength == 0 &&
           r.notSyncPoint == 0 && r.badEnd == 0 && r.firstOnGrid && r.discontinuityCount == 1 &&
           r.records.front().discontinuity && !r.ahead && r.expectedBytes != 0;
}

void ReportFrameRound(const FrameRound& r, const wchar_t* what) {
    wprintf(L"  第 %d 轮 %ls\n", r.index, what);
    wprintf(L"    Run hr=0x%08lX  收 %d/%d 帧  声明 %ux%u @%u（NV12 一帧 %ld 字节）\n",
            (unsigned long)r.runHr, r.got, kFramesPerRound, r.width, r.height, r.fps,
            r.expectedBytes);
    if (r.records.empty()) {
        wprintf(L"    × 一帧都没收到（Stop hr=0x%08lX，耗时 %lu ms）\n",
                (unsigned long)r.stopHr, r.stopWallMs);
        wprintf(L"\n");
        return;
    }
    const SampleRecord& f = r.records.front();
    const SampleRecord& l = r.records.back();
    wprintf(L"    时间戳 %lld → %lld（%zu 帧），每帧 [start,end) 跨 %lld，一格是 %lld\n",
            (long long)f.start, (long long)l.start, r.records.size(),
            (long long)(f.end - f.start),
            (long long)((r.fps != 0) ? (kOneSecond / r.fps) : (kOneSecond / 30)));
    wprintf(L"    每 Run 的 NewSegment 次数 %d（该是 1）  非同步点 %d 帧  长度不符 %d 帧  "
            L"步长不符 %d 帧  IsDiscontinuity %d 帧（只有首帧该是 1）\n",
            r.newSegmentDelta, r.notSyncPoint, r.wrongLength, r.badStep, r.discontinuityCount);
    wprintf(L"    Stop 耗时 %lu ms  分配器：%ls\n", r.stopWallMs,
            r.selfBuiltAllocator ? L"下游没提供，源自建" : L"用下游提供的");
    if (!r.firstOnGrid) wprintf(L"    × 时间戳不是 0 基的整格\n");
    if (r.ahead) wprintf(L"    × 流时间跑到真实时间前面去了\n");
    // 机器读的那一行。★ 前面那个换行不能省：`SelfTest.cpp` 里踩过一次同形的坑 ——
    //   MARKER 被接到上一行末尾，探针按整行抓就抓不到，然后把人指向完全无关的方向。
    wprintf(L"\n");
    wprintf(L"MARKER %02X%02X%02X%02X%02X%02X%02X%02X\n", l.head[0], l.head[1], l.head[2],
            l.head[3], l.head[4], l.head[5], l.head[6], l.head[7]);
    wprintf(L"\n");
}

/// 1/2/3 轮串起来跑，顺带在最后验一次「全放掉之后模块能不能卸」。
///
/// 那个 `DllCanUnloadNow() == S_OK` 是**证明没有引用环**的那一条：filter 强引用脚、
/// 脚不强引用 filter（见 `VcamOutPin` 的类注释）。做成环的话，图拆完了模块却永远
/// 卸不掉 —— 而真消费进程里那意味着每次开关摄像头都多留一份 DLL 映像。
HRESULT RunShapeRounds(const Dll& dll, bool* unloadClean) {
    *unloadClean = false;
    SinkState stABC;

    ComPtr<IClassFactory> factory;
    VCM_RETURN_IF_FAILED(dll.MakeFactory(&factory));

    GraphRun g;
    VCM_RETURN_IF_FAILED(g.Build(factory.Get(), &stABC, L"ABC", /*provideAllocator=*/true));

    const FrameRound r1 = RunFrameRound(1, &g, &stABC, /*restartOnly=*/false,
                                        /*selfBuiltAllocator=*/false);
    ReportFrameRound(r1, L"新图");

    const FrameRound r2 = RunFrameRound(2, &g, &stABC, /*restartOnly=*/true,
                                        /*selfBuiltAllocator=*/false);
    ReportFrameRound(r2, L"不拆连接再 Run（重开一次摄像头的样子）");

    // 全拆重建：先把这个图整个放掉，再用**新的** sink 状态和新图重来一遍。
    // （`SinkState` 的拷贝是显式删掉的 —— 帧记录和事件句柄都归一个实例管，
    //   赋值语义只会带来「句柄被关两遍」那一类问题，所以这里直接换一个新对象。）
    g.Unhook();
    g.ReleaseAll(/*keepSink=*/false);

    SinkState stC;
    GraphRun g2;
    const HRESULT buildC =
        g2.Build(factory.Get(), &stC, L"C", kProvideAllocatorAtC);
    if (FAILED(buildC)) {
        fwprintf(stderr, L"  × 第 3 轮建图失败 hr=0x%08lX\n", (unsigned long)buildC);
        factory.Reset();
        return buildC;
    }
    const FrameRound r3 = RunFrameRound(3, &g2, &stC, /*restartOnly=*/false,
                                        /*selfBuiltAllocator=*/!kProvideAllocatorAtC);
    ReportFrameRound(r3, L"全拆重建");

    g2.Unhook();
    g2.ReleaseAll(/*keepSink=*/false);
    // ★ 工厂也要放掉才谈得上「模块能不能卸」—— 持有工厂本身就占着一个 DLL 引用。
    factory.Reset();
    *unloadClean = (dll.CanUnload() == S_OK);
    wprintf(L"  全部放掉之后 DllCanUnloadNow = %ls（证明 filter 和 pin 之间没有引用环）\n",
            *unloadClean ? L"S_OK √" : L"S_FALSE ×");
    wprintf(L"\n");

    return (FrameRoundIsGood(r1) && FrameRoundIsGood(r2) && FrameRoundIsGood(r3)) ? S_OK : E_FAIL;
}

// ---------------------------------------------------------------------------
// 第 4 轮：内容轮 —— 共享内存那一段
// ---------------------------------------------------------------------------

/// **只给自检用的极简写方。**
///
/// 为什么不复用 PC 端那个 C# `SharedMemoryWriter`：自检必须是一条自足的命令
/// （不注册、不提权、不依赖 PC 端应用在跑）。而且这里要的是一个**独立实现** ——
/// 拿写方自己的代码去验读方，两边同时错成一样的话谁也看不出来。
///
/// 它只实现契约第 3 节里「发布一帧」那一小段：打开段、读头拿几何、按 seqlock
/// 写一个槽、置 FrameReady。旋转/镜像、逐行拷贝那些都不做 —— 自检喂的是我们
/// **自己造**的紧密排列的帧，没有一行是多出来的。
class TestWriter {
public:
    ~TestWriter() { Close(); }
    TestWriter() = default;
    TestWriter(const TestWriter&) = delete;
    TestWriter& operator=(const TestWriter&) = delete;

    HRESULT Open(const std::wstring& sectionName) {
        // 段是滤镜那一侧建的（契约 5.0），而滤镜现在就在**本进程**里，
        // 所以这里打开的一定是它刚建出来的那一个。
        m_map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, sectionName.c_str());
        if (m_map == nullptr) return HRESULT_FROM_WIN32(GetLastError());
        m_view = static_cast<BYTE*>(MapViewOfFile(m_map, FILE_MAP_ALL_ACCESS, 0, 0, 0));
        if (m_view == nullptr) return HRESULT_FROM_WIN32(GetLastError());

        MEMORY_BASIC_INFORMATION mi{};
        if (VirtualQuery(m_view, &mi, sizeof(mi)) == 0) {
            return HRESULT_FROM_WIN32(GetLastError());
        }
        m_viewSize = mi.RegionSize;

        // ---- 读头，seqlock 两头夹一次（契约 2.1）----
        const auto* hdr = reinterpret_cast<const vcam::ShmemHeader*>(m_view);
        bool stable = false;
        UINT32 w = 0, h = 0, stride = 0;
        for (int attempt = 0; attempt < 8; ++attempt) {
            const LONG64 s1 = hdr->headerSeqlock;
            if (s1 & 1) continue;
            w = hdr->width;
            h = hdr->height;
            stride = hdr->stride;
            const LONG64 s2 = hdr->headerSeqlock;
            if (s1 == s2) {
                stable = true;
                break;
            }
        }
        if (!stable || hdr->magic != 0x4D534354u || hdr->version != 1 || w < 2 || h < 2 ||
            stride < w) {
            return E_UNEXPECTED;
        }

        m_w = w;
        m_h = h;
        m_stride = stride;
        // ★ 槽偏移用**头里的几何**算，和读方 `ShmemFrameSource::GetFrame` 一字不差。
        //   段是按上限开的，但每个槽只按生效尺寸占位 —— 这两件事不是一回事，
        //   混了就会写出界（或者读出错位的帧）。
        m_slotBytes =
            sizeof(vcam::ShmemSlot) + static_cast<SIZE_T>(vcam::Nv12FrameBytes(stride, h));
        if (sizeof(vcam::ShmemHeader) + 3 * m_slotBytes > m_viewSize) return E_UNEXPECTED;

        // 事件打不开不是致命的（读方 100 ms 超时兜底），所以它失败也不报错。
        const std::wstring evName = sectionName + L".FrameReady";
        m_frameReady = OpenEventW(EVENT_MODIFY_STATE, FALSE, evName.c_str());
        return S_OK;
    }

    void Close() {
        if (m_view != nullptr) {
            UnmapViewOfFile(m_view);
            m_view = nullptr;
        }
        if (m_map != nullptr) {
            CloseHandle(m_map);
            m_map = nullptr;
        }
        if (m_frameReady != nullptr) {
            CloseHandle(m_frameReady);
            m_frameReady = nullptr;
        }
    }

    bool HaveEvent() const { return m_frameReady != nullptr; }
    UINT32 Width() const { return m_w; }
    UINT32 Height() const { return m_h; }
    UINT32 Stride() const { return m_stride; }
    BYTE MarkerFor(UINT64 index) const {
        return static_cast<BYTE>(kWriterMarkerBase + (index & 0x0F));
    }

    /// 发布第 `index` 帧（契约：从 1 开始）。
    HRESULT Publish(UINT64 index, LONGLONG ptsUs) {
        if (m_view == nullptr || index == 0) return E_INVALIDARG;

        const SIZE_T off =
            sizeof(vcam::ShmemHeader) + static_cast<SIZE_T>(index % 3) * m_slotBytes;
        auto* slot = reinterpret_cast<vcam::ShmemSlot*>(m_view + off);
        BYTE* pixels = m_view + off + sizeof(vcam::ShmemSlot);

        // ---- seqlock 的奇数窗口（契约第 3 节）----
        InterlockedIncrement64(&slot->slotSeqlock);
        slot->frameIndex = static_cast<LONG64>(index);
        slot->ptsUs = ptsUs;
        slot->width = m_w;
        slot->reserved = 0;

        const BYTE marker = MarkerFor(index);
        const UINT32 yBytes = m_stride * m_h;
        memset(pixels, kWriterLuma, yBytes);
        memset(pixels, marker, kHeadBytes);
        memset(pixels + yBytes, kWriterChroma, yBytes / 2);

        InterlockedIncrement64(&slot->slotSeqlock);

        auto* hdr = reinterpret_cast<vcam::ShmemHeader*>(m_view);
        hdr->frameIndex = static_cast<LONG64>(index);
        hdr->ptsUs = ptsUs;
        hdr->flags |= 1;
        if (m_frameReady != nullptr) SetEvent(m_frameReady);
        return S_OK;
    }

private:
    HANDLE m_map = nullptr;
    HANDLE m_frameReady = nullptr;
    BYTE* m_view = nullptr;
    SIZE_T m_viewSize = 0;
    UINT32 m_w = 0, m_h = 0, m_stride = 0;
    SIZE_T m_slotBytes = 0;
};

struct ContentResult {
    bool barsOk = false;      ///< 无写方时是彩条，**不是黑屏**
    bool writerSeen = false;  ///< 写方出现后画面确实换成了它给的
    bool repeatOk = false;    ///< 写方消失后重复上一帧，**没有退回彩条**
    BYTE barsHead = 0;
    BYTE barsMiddle = 0;
    BYTE writerHead = 0;
    BYTE writerMiddle = 0;
    BYTE repeatHead = 0;
    BYTE repeatMiddle = 0;
    BYTE expectedMarker = 0;
    UINT64 markerIndex = 5;
    UINT32 width = 0, height = 0, fps = 0;
    LONG expectedBytes = 0;
    bool haveWriterEvent = false;
    std::wstring note;
};

/// 跑内容轮。调用方保证此时没有别的写方在写这个私有段。
HRESULT RunContentRound(const Dll& dll, ContentResult* c) {
    SinkState st;
    ComPtr<IClassFactory> factory;
    VCM_RETURN_IF_FAILED(dll.MakeFactory(&factory));

    GraphRun g;
    HRESULT hr = g.Build(factory.Get(), &st, L"D", /*provideAllocator=*/true);
    if (FAILED(hr)) {
        c->note = L"建图或连线失败";
        return hr;
    }
    c->width = st.width;
    c->height = st.height;
    c->fps = st.fps;
    c->expectedBytes = st.expectedBytes;

    hr = g.Run();
    if (FAILED(hr)) {
        c->note = L"Run 失败";
        g.Unhook();
        return hr;
    }

    // ---- 4a：一个写方都没有，画面必须是彩条 ----
    //
    // 这一步**不能省**。契约 4.1 说「没有第一帧时吐全黑」是对的 —— 那是只有一个源
    // 时的唯一正确选择。而这一侧多了一条信息可用（段是它自己建的，所以「段在、
    // 写方还没连上」是**常态**），于是它转交给合成彩条。黑屏在 Zoom 里是一秒一闪的
    // 黑框，是最容易被当成「摄像头坏了」的那种症状。
    size_t got = st.WaitFor(0, 4, kFrameWaitMs);
    if (got == 0) {
        c->note = L"没有写方时一帧都没收到";
        g.Unhook();
        return E_FAIL;
    }
    {
        const SampleRecord s = st.At(0);
        c->barsHead = s.head[0];
        c->barsMiddle = s.middle;
        // 合成源的招牌：第 0 行是**横向亮度斜坡**，起点是纯黑（16）。
        // 画面中间落在色条带上，一定不是 16 —— 有这一对，「彩条」和「黑屏」就分开了。
        c->barsOk = (s.head[0] == 16) && s.haveMiddle && (s.middle != 16);
    }

    // ---- 4b：写方出现，画面必须换成它给的 ----
    TestWriter writer;
    hr = writer.Open(kTestSectionName);
    if (FAILED(hr)) {
        c->note = L"打不开自检段 —— 段是滤镜建的，这里打得开才对";
        g.Unhook();
        return hr;
    }
    c->haveWriterEvent = writer.HaveEvent();
    // 帧号挑 5 而不是 1：头几个槽可能正被清、正被写，用中间的号能顺便验到
    // 「槽号 = 帧号 % 3」这条轮转规则，而不是永远落在第 0 槽。
    c->expectedMarker = writer.MarkerFor(c->markerIndex);
    hr = writer.Publish(c->markerIndex, 1000000);
    if (FAILED(hr)) {
        c->note = L"写第一帧失败";
        g.Unhook();
        return hr;
    }

    const size_t beforeWriter = st.Count();
    got = st.WaitFor(beforeWriter, 3, kFrameWaitMs);
    if (got == 0) {
        c->note = L"写方发布了帧，读方却没换过来";
        g.Unhook();
        return E_FAIL;
    }
    {
        const SampleRecord s = st.At(beforeWriter);
        c->writerHead = s.head[0];
        c->writerMiddle = s.middle;
        c->writerSeen = (s.head[0] == c->expectedMarker) && (s.middle == kWriterLuma);
    }

    // ---- 4c：写方消失，必须**重复上一帧**，不能退回彩条 ----
    //
    // 验的是契约 4.1 那条最要命的规则。写方一停，读方唯一能给的「上一帧」就是槽里
    // 那一份，而它必须继续给 —— 退回彩条等于用户正在开会时画面突然变成彩条。
    const size_t beforeRepeat = st.Count();
    got = st.WaitFor(beforeRepeat, 6, kFrameWaitMs);
    if (got == 0) {
        c->note = L"写方停了之后读方一帧都不给了";
        g.Unhook();
        return E_FAIL;
    }
    {
        const SampleRecord s = st.At(beforeRepeat + got - 1);
        c->repeatHead = s.head[0];
        c->repeatMiddle = s.middle;
        // 「重复上一帧」= 还是写方那一帧（首字节仍是那个标记、中间仍是底色），
        // 而**不是**彩条（首字节会回到 16）。
        c->repeatOk = (s.head[0] == c->expectedMarker) && (s.middle == kWriterLuma);
    }

    writer.Close();
    g.Unhook();
    g.ReleaseAll(/*keepSink=*/false);
    factory.Reset();
    return S_OK;
}

bool ContentRoundIsGood(const ContentResult& c) {
    return c.note.empty() && c.barsOk && c.writerSeen && c.repeatOk;
}

void ReportContentRound(const ContentResult& c, HRESULT hr) {
    wprintf(L"  第 4 轮 内容轮（共享内存那一段，段名 %ls）\n", kTestSectionName);
    wprintf(L"    对外声明 %ux%u @%u fps（NV12 一帧 %ld 字节）  Run hr=0x%08lX\n", c.width,
            c.height, c.fps, c.expectedBytes, (unsigned long)hr);
    if (!c.note.empty()) wprintf(L"    × %ls\n", c.note.c_str());
    wprintf(L"    4a 无写方：首字节 %u（合成源第 0 行是亮度斜坡，起点 = 16），画面中间 %u"
            L"（色条带上，必须 ≠ 16）\n",
            c.barsHead, c.barsMiddle);
    wprintf(L"    4b 写方发布第 %llu 帧（标记 %02X）：读到首字节 %02X，画面中间 %u\n",
            (unsigned long long)c.markerIndex, c.expectedMarker, c.writerHead, c.writerMiddle);
    wprintf(L"    4c 写方停掉之后再读 6 帧：首字节 %02X，画面中间 %u\n", c.repeatHead,
            c.repeatMiddle);
    wprintf(L"    判据：彩条 = 首字节 16；写方的帧 = 首字节 %02X、中间 %u\n", c.expectedMarker,
            kWriterLuma);
    wprintf(L"    彩条（不是黑屏）%ls  /  看到写方的帧 %ls  /  重复上一帧 %ls  /  "
            L"FrameReady 事件 %ls\n",
            c.barsOk ? L"√" : L"×", c.writerSeen ? L"√" : L"×", c.repeatOk ? L"√" : L"×",
            c.haveWriterEvent ? L"打开成功" : L"没打开（读方靠 100 ms 超时兜底）");
    // 机器读的那一行：写方停掉之后画面还在不在（= 有没有退回彩条）。
    wprintf(L"\n");
    wprintf(L"MARKER %02X%02X%02X%02X%02X%02X%02X%02X\n", c.repeatHead, c.repeatHead,
            c.repeatHead, c.repeatHead, c.repeatHead, c.repeatHead, c.repeatHead, c.repeatHead);
    wprintf(L"\n");
}

// ---------------------------------------------------------------------------
// 5/6 轮：饿死
// ---------------------------------------------------------------------------

struct StarveResult {
    bool armed = false;
    HRESULT stopHr = E_FAIL;
    DWORD stopWallMs = 0;
    HRESULT unloadWhileRunning = E_FAIL;
    HRESULT unloadAfterDrain = E_FAIL;
    DWORD drainMs = 0;
    bool drained = false;
};

/// 跑一轮饿死。
///
/// `blockMs` = sink 按住样本多久（0 = 一直按住，走「真卡死」那条路）。
///
/// 这一轮验的是 `StopStreaming` 里那三段式：**等 → Decommit → 再等 → 放弃**。
/// 三段各自对应一类下游：
///   * 正常下游 —— 第一段就回来了（1/2/3/4 轮量到的就是它，毫秒级）
///   * 慢但没坏（`blockMs = kRescueBlockMs`）—— 第一段超时，第二段救回来，
///     **线程被正常 join 掉**，所以放闸门之前 `DllCanUnloadNow` 就该是 S_OK
///   * 真卡死（`blockMs = 0`）—— 两段都超时，放弃等待。这时线程还在本 DLL 的映像里
///     跑，所以 `DllCanUnloadNow` 必须是 **S_FALSE**
///
/// 最后那一条是这个自检里最值钱的断言：**「有线程在跑本模块的代码」必须和
/// 「有对象被交出去」一样把模块钉住**。少了这一条，应用拆完图调一次
/// `CoFreeUnusedLibraries` 就会把正在执行的映像卸掉 —— 崩在别人的进程里，
/// 而且时序上极难复现。
HRESULT RunStarveRound(const Dll& dll, DWORD blockMs, StarveResult* s) {
    SinkState st;
    ComPtr<IClassFactory> factory;
    VCM_RETURN_IF_FAILED(dll.MakeFactory(&factory));

    GraphRun g;
    HRESULT hr = g.Build(factory.Get(), &st, blockMs == 0 ? L"F" : L"E",
                         /*provideAllocator=*/true);
    if (FAILED(hr)) return hr;
    hr = g.Run();
    if (FAILED(hr)) {
        g.Unhook();
        return hr;
    }

    // 先收两帧，确认它真的在推（不然下面等的那个闸门等不到）。
    if (st.WaitFor(0, 2, kFrameWaitMs) == 0) {
        g.Unhook();
        return E_FAIL;
    }

    // ★ 武装闸门，然后**等线程真的进到 Receive 里面**才调 Stop。
    //   不等的话，Stop 很可能落在推流循环的睡眠里（那是 99% 的时间），
    //   线程醒来看见停止信号就干净退出了 —— 这一轮什么都没验到，却会显示通过。
    st.ArmGate(blockMs);
    if (WaitForSingleObject(st.hEnteredGate, 2000) != WAIT_OBJECT_0) {
        // 撤掉闸门，别让线程永远按住（下面 Unhook 会 Stop，线程得能退出）。
        st.ArmGate(0);
        SetEvent(st.hGate);
        g.Unhook();
        return E_FAIL;
    }
    s->armed = true;

    const ULONGLONG t0 = GetTickCount64();
    s->stopHr = g.StopGraph();
    s->stopWallMs = static_cast<DWORD>(GetTickCount64() - t0);

    // ---- 拆到只剩「线程那一份」 ----
    //
    // 顺序有讲究：先 Disconnect（它会顺带调 sink 的 Disconnect），再从图里摘，
    // 最后把手里和工厂的引用全放掉。做完整了 `g_cDllRefs` 里就只剩那个被放弃的
    // `StreamContext` —— 于是下面那个 S_FALSE 才说明问题。
    g.Unhook();
    g.ReleaseAll(/*keepSink=*/true);
    factory.Reset();

    // 被放弃的线程可能不在 Receive 里（它可能正卡在别处），给它一拍。
    Sleep(50);
    s->unloadWhileRunning = dll.CanUnload();

    // ---- 放闸门，线程应该自己收尾退出 ----
    const ULONGLONG d0 = GetTickCount64();
    SetEvent(st.hGate);
    for (;;) {
        if (dll.CanUnload() == S_OK) {
            s->drained = true;
            break;
        }
        if (GetTickCount64() - d0 > 5000) break;
        Sleep(20);
    }
    s->drainMs = static_cast<DWORD>(GetTickCount64() - d0);
    s->unloadAfterDrain = dll.CanUnload();

    // ★ sink 是我们的对象，**必须**等线程真退出了才能析构：线程被放弃的时候
    //   它可能正卡在 `SinkPin::Receive` 里面，那时析构它就是让一个活着的线程
    //   去访问已经还回去的内存。上面那个循环转回 S_OK 就说明 `StreamContext`
    //   已经析构、线程走完了 —— 那时才算安全。
    //
    //   没转回来（卡到连开闸门都叫不醒）就**故意泄漏**这一小坨：进程马上就要退，
    //   而「泄漏几百字节」和「在别人的进程里偶发崩溃」不是一个量级的事。
    if (s->drained) {
        g.sink.Reset();
    } else {
        (void)g.sink.Detach();
    }
    return S_OK;
}

bool StarveRoundIsGood(const StarveResult& s, bool rescue) {
    if (!s.armed) return false;
    if (rescue) {
        // 第一段（3000 ms）必须**超时**，否则没走到 Decommit 那条路；
        // 第二段必须**成功**，所以总耗时要落在 3 秒和 6 秒之间。
        // 线程被正常 join 掉 → 放弃那一刻模块就该能卸。
        return s.stopWallMs > 3000 && s.stopWallMs < 6500 &&
               s.unloadWhileRunning == S_OK && s.drained;
    }
    // 真卡死：两段都超时（≥ 6 秒），放弃时线程还活着 —— 模块必须钉住。
    return s.stopWallMs >= 5900 && s.unloadWhileRunning == S_FALSE && s.drained;
}

void ReportStarveRound(const StarveResult& s, bool rescue, HRESULT hr) {
    wprintf(L"  第 %d 轮 饿死·%ls（%ls）\n", rescue ? 5 : 6, rescue ? L"可解救" : L"真卡死",
            rescue ? L"sink 按住样本 4.5 秒后自己松手" : L"sink 一直按住，直到测试放闸门");
    wprintf(L"    Run hr=0x%08lX  进了闸门 %ls\n", (unsigned long)hr, s.armed ? L"是" : L"否");
    if (!s.armed) {
        wprintf(L"    × 没等到线程进 Receive —— 这一轮什么都没验到，判失败\n\n");
        return;
    }
    wprintf(L"    Stop 耗时 %lu ms（三段式的第一段是 3000 ms；4.5 秒那档应当落在 3000~6500，"
            L"一直按住那档应当 ≥ 5900）\n",
            s.stopWallMs);
    // ★ 这一行「该是什么」在两轮里是**反的**，别照着一轮的印象写死：
    //   · 可解救那轮 —— `Stop` 里第二段等待把线程 join 回来了（`StreamContext`
    //     跟着析构），所以这里**应当**已经是 S_OK；是 S_FALSE 才说明没等回来。
    //   · 真卡死那轮 —— 线程还在本模块的映像里执行代码，**必须**是 S_FALSE。
    //   真正的判据在 `StarveRoundIsGood` 里，这里只是把读数说清楚。
    const bool pinnedNow = (s.unloadWhileRunning == S_FALSE);
    const bool wantPinned = !rescue;
    const wchar_t* verdict = nullptr;
    if (pinnedNow == wantPinned) {
        verdict = rescue ? L"S_OK —— 线程已经被 Stop 等回来收尾了，对"
                         : L"S_FALSE —— 线程把模块钉住了，对";
    } else {
        verdict = rescue ? L"应当已经是 S_OK 才对（线程没在 Stop 里被等回来）"
                         : L"应当被钉住才对（线程正在本 DLL 的映像里执行代码）";
    }
    wprintf(L"    线程还在跑时 DllCanUnloadNow = 0x%08lX（%ls）\n",
            (unsigned long)s.unloadWhileRunning, verdict);
    wprintf(L"    放闸门之后 %lu ms 回到 0x%08lX（%ls）\n", s.drainMs,
            (unsigned long)s.unloadAfterDrain,
            s.drained ? L"S_OK —— 线程自己收尾退出了" : L"没回来（线程卡住了？）");
    wprintf(L"\n");
}

// ---------------------------------------------------------------------------
// 杂项
// ---------------------------------------------------------------------------

/// 默认用 vcamctl 旁边那个 DLL —— 两个工程的 OutDir 是同一个目录。
std::wstring DefaultDllPath() {
    wchar_t self[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, self, MAX_PATH) == 0) return std::wstring();
    std::wstring path(self);
    const size_t slash = path.find_last_of(L'\\');
    if (slash == std::wstring::npos) return std::wstring();
    return path.substr(0, slash) + L"\\CamTransmitterVcamDshow.dll";
}

/// 读一个属性包里的一栏（`vcamctl list` 用）。
std::wstring ReadPropBag(IPropertyBag* bag, const wchar_t* name) {
    if (bag == nullptr) return std::wstring();
    VARIANT v;
    VariantInit(&v);
    std::wstring out;
    if (SUCCEEDED(bag->Read(name, &v, nullptr)) && v.vt == VT_BSTR && v.bstrVal != nullptr) {
        out = v.bstrVal;
    }
    VariantClear(&v);
    return out;
}

}  // namespace

// ===========================================================================
// 对外的两个入口
// ===========================================================================

HRESULT RunDshowSelfTest(const std::wstring& dllPathIn, bool slow) {
    const std::wstring dllPath = dllPathIn.empty() ? DefaultDllPath() : dllPathIn;
    if (dllPath.empty()) {
        fwprintf(stderr, L"× 拿不到自己的路径，用 --dll 显式指定\n");
        return E_FAIL;
    }

    // ★ 关掉 stdout 的缓冲，**这不是洁癖**。
    //
    //   这个自检的目的之一就是抓「拆图会不会卡死」，而真卡死的时候进程是被杀掉的 ——
    //   那一刻带缓冲的输出全部丢失，正好丢掉「它卡在哪一轮」这个唯一有用的信息
    //   （重定向到文件或管道时 CRT 是整块缓冲，4 KB 以下的输出会一直压在内存里）。
    //   不缓冲之后，输出重定向到哪里都能实时看到它停在哪一行。
    setvbuf(stdout, nullptr, _IONBF, 0);

    wprintf(L"自检：把 DLL 当采集源直接驱动一遍（不注册、不提权、不经过任何消费应用）\n");
    wprintf(L"  DLL: %ls\n", dllPath.c_str());
    wprintf(L"  COM 单元：MTA（和 ffmpeg / OBS 建图的方式一致）\n\n");

    if (GetFileAttributesW(dllPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        fwprintf(stderr, L"× 找不到 %ls\n  先构建：build-native.cmd Release\n", dllPath.c_str());
        return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    }

    // ★ 把段名挪到自检私有的名字上，**在 LoadLibrary 之前**。
    //   滤镜是在推流线程起来的时候才去解析这个名字的（`ResolveSectionName` 每次
    //   现读环境变量），所以顺序上这里够早。这样一来本自检不会碰到真机上正在跑的
    //   那一对段和事件 —— 也就不会把用户正在用的摄像头画面搅了。
    SetEnvironmentVariableW(L"CAMTRANSMITTER_VCAM_SHMEM", kTestSectionName);

    // COM 必须在 CoCreateInstance 之前初始化。MTA 的理由见文件顶上那段。
    const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hrCo) && hrCo != RPC_E_CHANGED_MODE) {
        fwprintf(stderr, L"× CoInitializeEx 失败 hr=0x%08lX\n", (unsigned long)hrCo);
        return hrCo;
    }

    Dll dll;
    dll.module = LoadLibraryExW(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (dll.module == nullptr) {
        const DWORD err = GetLastError();
        fwprintf(stderr, L"× LoadLibrary 失败（GetLastError=%lu）\n", err);
        return HRESULT_FROM_WIN32(err);
    }

    // ★ 直接调 DllGetClassObject，而不是 CoCreateInstance。
    //   CoCreateInstance 要先在注册表里找到 CLSID —— 那正是我们要避开的东西：
    //   这条自检必须在**没注册、没提权**的情况下也能跑，否则它就只能用来验
    //   「已经装好了的那一份」，而装一次要一次 UAC。
    dll.getClassObject = reinterpret_cast<DllGetClassObjectFn>(
        GetProcAddress(dll.module, "DllGetClassObject"));
    dll.canUnload = reinterpret_cast<DllCanUnloadNowFn>(
        GetProcAddress(dll.module, "DllCanUnloadNow"));
    if (dll.getClassObject == nullptr || dll.canUnload == nullptr) {
        fwprintf(stderr, L"× DLL 缺导出：DllGetClassObject %ls / DllCanUnloadNow %ls"
                        L"（.def 里那个 EXPORTS 是不是丢了）\n",
                 dll.getClassObject != nullptr ? L"有" : L"没有",
                 dll.canUnload != nullptr ? L"有" : L"没有");
        FreeLibrary(dll.module);
        return E_FAIL;
    }
    wprintf(L"  DllGetClassObject / DllCanUnloadNow 都在\n\n");

    bool ok = true;
    bool unloadClean = false;

    // ---- 1/2/3 轮 ----
    wprintf(L"1~3 轮：帧的形状\n");
    const HRESULT hrShape = RunShapeRounds(dll, &unloadClean);
    if (FAILED(hrShape) || !unloadClean) ok = false;

    // ---- 4 轮 ----
    wprintf(L"4 轮：共享内存那一段的内容\n");
    ContentResult content;
    const HRESULT hrContent = RunContentRound(dll, &content);
    ReportContentRound(content, hrContent);
    if (FAILED(hrContent) || !ContentRoundIsGood(content)) ok = false;

    // ---- 5 轮（可解救） ----
    wprintf(L"5 轮：饿死·可解救\n");
    StarveResult rescue;
    const HRESULT hrRescue = RunStarveRound(dll, kRescueBlockMs, &rescue);
    ReportStarveRound(rescue, /*rescue=*/true, hrRescue);
    if (FAILED(hrRescue) || !StarveRoundIsGood(rescue, /*rescue=*/true)) ok = false;

    // ---- 6 轮（真卡死） ----
    //
    // ★ 这一轮跑完之后**绝对不能再 FreeLibrary**：它故意放弃了一个还在本 DLL 映像里
    //   执行的线程，卸模块就是拿那个线程去跳一个已经不存在的虚表。
    //   所以它默认不跑，而且必须是最后一个。
    if (slow) {
        wprintf(L"6 轮：饿死·真卡死（--slow）\n");
        StarveResult stuck;
        const HRESULT hrStuck = RunStarveRound(dll, /*blockMs=*/0, &stuck);
        ReportStarveRound(stuck, /*rescue=*/false, hrStuck);
        if (FAILED(hrStuck) || !StarveRoundIsGood(stuck, /*rescue=*/false)) ok = false;
    } else {
        wprintf(L"6 轮：饿死·真卡死 —— 跳过（要跑加 --slow）\n");
        wprintf(L"  这一轮故意放弃一个还在本 DLL 映像里执行的线程，跑完之后模块就不能再卸了，\n");
        wprintf(L"  所以它不是日常回归的一部分，只在怀疑「拆图会不会卡死」时才加。\n\n");
    }

    // ---- 收尾 ----
    wprintf(L"\n");
    if (ok) {
        wprintf(L"√ 自检通过。\n");
        wprintf(L"  这意味着「滤镜这一侧的契约」是成立的：时间戳 0 基、步长 = 1/fps、\n");
        wprintf(L"  每次 Run 恰好一次 NewSegment、每帧一个整帧的 NV12、没有引用环；\n");
        wprintf(L"  没有写方时给彩条、写方走了重复上一帧；慢下游能被 Decommit 救回来，\n");
        wprintf(L"  真卡死的下游也不会把拆图拖死（而且那样线程仍把模块钉住）。\n");
        wprintf(L"  真机上再出问题，方向在**消费应用**那一侧，不在这个 DLL 里。\n");
    } else {
        wprintf(L"× 自检没过。逐轮看上面那一行「×」在哪 —— 每一轮验的是不同的一件事，\n");
        wprintf(L"  不要只看最后一行：第 4 轮挂了和「上游注册/编码器」无关，\n");
        wprintf(L"  第 1~3 轮挂了则和共享内存一点关系都没有。\n");
    }
    wprintf(L"\n");

    // ★ 机器读的那一行。全 ASCII，和 `vcamctl selftest` 的 MARKER 风格一致，
    //   探针（`ctprobe` 那一套）直接抓它判定，不用去解析中文。
    wprintf(L"DSHOW-SELFTEST RESULT=%s\n", ok ? L"OK" : L"FAIL");

    if (!slow) {
        // 只有没跑第 6 轮的时候才敢卸 —— 第 6 轮会留下一个还在本映像里跑的线程。
        FreeLibrary(dll.module);
    } else {
        wprintf(L"（--slow 跑过第 6 轮，故意不 FreeLibrary —— 有一个线程还在这个映像里）\n");
    }

    if (hrCo == S_OK) CoUninitialize();
    return ok ? S_OK : E_FAIL;
}

HRESULT ListDshowCameras() {
    wprintf(L"DirectShow 设备类别（CLSID_VideoInputDeviceCategory）里的摄像头：\n");
    wprintf(L"  —— OBS / Chrome / 微信 / ffmpeg -f dshow 看到的就是这一份名单\n");

    ComPtr<ICreateDevEnum> devEnum;
    HRESULT hr = CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&devEnum));
    if (FAILED(hr)) {
        // 没初始化 COM 的话 CoCreateInstance 会回 CO_E_NOTINITIALIZED，
        // 而那个错误号看着像「找不到 DeviceEnum」，很容易把人带偏。
        wprintf(L"  ！拿不到 ICreateDevEnum hr=0x%08lX%ls\n", (unsigned long)hr,
                hr == CO_E_NOTINITIALIZED ? L"（COM 没初始化）" : L"");
        return hr;
    }

    ComPtr<IEnumMoniker> en;
    hr = devEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &en, 0);
    if (hr == S_FALSE || en == nullptr) {
        // S_FALSE = 这一类里一个设备都没有。**这不是错误**。
        wprintf(L"  （这一类里一个设备都没有）\n");
        return S_OK;
    }
    if (FAILED(hr)) {
        wprintf(L"  ！枚举失败 hr=0x%08lX\n", (unsigned long)hr);
        return hr;
    }

    int count = 0;
    int ours = 0;
    for (;;) {
        ComPtr<IMoniker> moniker;
        ULONG fetched = 0;
        if (en->Next(1, &moniker, &fetched) != S_OK || fetched != 1) break;

        // ★ 先 `BindToStorage`：设备真的坏了（CLSID 指着的 DLL 不在了）的时候，
        //   `BindToObject` 会失败而 `BindToStorage` 还能给出名字 —— 那种「列表里
        //   有名字、选中却没画面」的状态正是最需要被看见的。
        ComPtr<IPropertyBag> bag;
        if (FAILED(moniker->BindToStorage(nullptr, nullptr, IID_PPV_ARGS(&bag)))) continue;

        const std::wstring name = ReadPropBag(bag.Get(), L"FriendlyName");
        const std::wstring clsid = ReadPropBag(bag.Get(), L"CLSID");
        const std::wstring desc = ReadPropBag(bag.Get(), L"Description");
        const std::wstring devicePath = ReadPropBag(bag.Get(), L"DevicePath");

        const bool isOurs = (vcam::kDshowFilterFriendlyName == name);
        if (isOurs) ++ours;
        ++count;
        wprintf(L"  %d) %ls%ls\n", count, name.empty() ? L"（没有 FriendlyName）" : name.c_str(),
                isOurs ? L"   ← 我们的（CamTransmitter 的 DirectShow 后端）" : L"");
        if (!desc.empty()) wprintf(L"       Description : %ls\n", desc.c_str());
        if (!clsid.empty()) wprintf(L"       CLSID       : %ls\n", clsid.c_str());
        if (!devicePath.empty()) wprintf(L"       DevicePath  : %ls\n", devicePath.c_str());
    }

    if (count == 0) {
        wprintf(L"  （这一类里一个设备都没有 —— 连系统自带的摄像头都没有？）\n");
    } else if (ours == 0) {
        wprintf(L"\n  这一类里有 %d 个设备，但**没有我们的**。\n", count);
        wprintf(L"  装了 DirectShow 后端的话，这通常意味着注册表里那两半只写了一半：\n");
        wprintf(L"    HKLM\\SOFTWARE\\Classes\\CLSID\\{8A5C3D71-2E64-4B9F-9C58-7F1D0A3E6B24}\\InprocServer32\n");
        wprintf(L"    HKLM\\SOFTWARE\\Classes\\CLSID\\{860BB310-5D01-11D0-BD3B-00A0C911CE86}\\Instance\\CamTransmitter\n");
        wprintf(L"  后一半没有的话，应用列表里就不会出现这个设备（前一半没有则是「出现了但打不开」）。\n");
    }
    return S_OK;
}

}  // namespace vcamctl
