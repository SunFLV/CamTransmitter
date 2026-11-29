#include "VcamFilter.h"

#include "ClassFactory.h"
#include "Enumerators.h"
#include "GuidUtil.h"
#include "Guids.h"
#include "Log.h"
#include "VcamOutPin.h"

#include <cstring>

namespace vcam {

// ===========================================================================
// 构造 / 析构
// ===========================================================================

VcamFilter::VcamFilter() {
    InterlockedIncrement(&g_cDllRefs);
    InitializeCriticalSection(&m_lock);
}

VcamFilter::~VcamFilter() {
    // ★ 先停，再拆脚。
    //
    // 直接 Release 掉一个还在 Running 的滤镜是**合法用法** —— 图析构、
    // 或者应用干脆忘了 Stop 就这么放掉。而这时候推流线程可能正在往一个
    // 马上要被释放的分配器里写。所以这里自己先回到 Stopped。
    //
    // 这里不需要持锁（引用计数已经到 0，没有任何别的线程能拿到我们），
    // 但拿着也无害，而且能让「所有状态转换都在锁里」这条规则没有例外。
    EnterCriticalSection(&m_lock);
    ChangeState(State_Stopped);
    if (m_pin != nullptr) {
        // ★ 切断脚对滤镜的回指。这是「滤镜 ↔ 脚不成环」的另一半：
        //   脚不强引用滤镜，于是滤镜能在这里被释放；释放之后脚如果还被应用
        //   握着，它就是一个惰性对象（所有方法回 E_UNEXPECTED），而不是野指针。
        m_pin->Detach();
    }
    m_pin.Reset();
    m_graph.Reset();
    m_clock.Reset();
    LeaveCriticalSection(&m_lock);
    DeleteCriticalSection(&m_lock);

    InterlockedDecrement(&g_cDllRefs);
}

HRESULT VcamFilter::Create(VcamFilter** ppFilter) {
    VCM_RETURN_HR_IF_NULL(ppFilter, E_POINTER);
    *ppFilter = nullptr;

    // ★ 两步写法（`Attach`）而不是 `ComPtr<VcamFilter> filter(new VcamFilter())`：
    //   后者会多漏一份引用。理由见 DshowCommon.h 顶上那段。
    ComPtr<VcamFilter> filter;
    filter.Attach(new (std::nothrow) VcamFilter());
    VCM_RETURN_HR_IF_NULL(filter.Get(), E_OUTOFMEMORY);

    // 唯一的输出脚在**构造期**就建好，之后不再变。这一条把「脚集合会变」
    // 带出来的一整类复杂度（版本号、枚举器失效、跑着的时候删脚）全部消掉。
    ComPtr<VcamOutPin> pin;
    VCM_RETURN_IF_FAILED(VcamOutPin::Create(filter.Get(), &pin));
    filter->m_pin = pin;

    *ppFilter = filter.Detach();
    return S_OK;
}

// ===========================================================================
// 状态机
// ===========================================================================

FILTER_STATE VcamFilter::State() const {
    // 这里**故意不加锁**：`State()` 是给脚用的（`SetFormat`/`Connect` 判断
    // 「现在是停着的吗」），而脚的那些方法本身就在图的状态转换里被调用 ——
    // 那把锁已经被外面的 `ChangeState` 拿着了，再加一次就是自锁。
    //
    // 不加锁能成立的前提是：`m_state` 是 `FILTER_STATE`（四字节，对齐），
    // 读写是原子的；而且判断它的那些方法全部要求「图是 Stopped」——
    // 那是一个**已经在锁里做完**的结论，读到的值最多是「刚刚变成别的」，
    // 那种情况下我们会拒掉一次 SetFormat，而那正是正确的保守方向。
    return m_state;
}

const wchar_t* VcamFilter::PinName() const {
    return kCapturePinName;
}

HRESULT VcamFilter::ChangeState(FILTER_STATE target) {
    // 调用方必须已经持有 m_lock（见头文件里的约定）。
    if (m_state == target) return S_OK;

    if (target == State_Stopped) {
        if (m_pin != nullptr) {
            const HRESULT hr = m_pin->Inactive();
            if (FAILED(hr)) {
                Log("DShow 滤镜：停失败 hr=0x%08lX", static_cast<unsigned long>(hr));
                return hr;
            }
        }
        m_state = State_Stopped;
        Log("DShow 滤镜：已停止");
        return S_OK;
    }

    // 走向 Paused / Running 都先要把输出脚激活（Commit 分配器 + 起推流线程）。
    // 只在「从 Stopped 出来」的时候做 —— Paused ↔ Running 之间不动，
    // 那样时间轴才是连的。
    if (m_state == State_Stopped) {
        if (m_pin != nullptr) {
            const HRESULT hr = m_pin->Active();
            if (FAILED(hr)) {
                // 激活失败就停在 Stopped：**不要**留下一个「状态说 Running、
                // 实际上没有帧源」的滤镜 —— 那种不一致会在后面变成
                // 「画面就是不出来，日志里什么也没有」。
                m_state = State_Stopped;
                Log("DShow 滤镜：激活失败 hr=0x%08lX，留在 Stopped",
                    static_cast<unsigned long>(hr));
                return hr;
            }
        }
        Log("DShow 滤镜：已激活（%s）", (target == State_Running) ? "Running" : "Paused");
    }
    m_state = target;
    return S_OK;
}

STDMETHODIMP VcamFilter::Stop() {
    EnterCriticalSection(&m_lock);
    const HRESULT hr = ChangeState(State_Stopped);
    LeaveCriticalSection(&m_lock);
    return hr;
}

STDMETHODIMP VcamFilter::Pause() {
    EnterCriticalSection(&m_lock);
    const HRESULT hr = ChangeState(State_Paused);
    LeaveCriticalSection(&m_lock);
    return hr;
}

STDMETHODIMP VcamFilter::Run(REFERENCE_TIME tStart) {
    // `tStart` **不存**。DirectShow 给了我们图的起播时刻，但我们的样本时间
    // 是 0 基流时间（见 VcamOutPin.cpp 里那段），起算点是每次 Active 时自己
    // 取的那一个 —— 存下来反而会多出一个「两套时间」的坑。
    (void)tStart;
    EnterCriticalSection(&m_lock);
    const HRESULT hr = ChangeState(State_Running);
    LeaveCriticalSection(&m_lock);
    return hr;
}

STDMETHODIMP VcamFilter::GetState(DWORD dwMilliSecsTimeout, FILTER_STATE* pState) {
    VCM_RETURN_HR_IF_NULL(pState, E_POINTER);
    // 参数是「最多等多久」而我们**从来不需要等**：这一侧的状态转换是同步做完的，
    // 而且整个转换过程都在这把锁里。所以任何时刻读到的 m_state 都是
    // 「已经到位」的值，不存在中间态 —— 于是永远回 S_OK，不回
    // VFW_S_STATE_INTERMEDIATE。（这是滤镜自己说的「我没有异步中间态」，
    // 而不是忽略调用方给的超时。）
    (void)dwMilliSecsTimeout;
    EnterCriticalSection(&m_lock);
    *pState = m_state;
    LeaveCriticalSection(&m_lock);
    return S_OK;
}

STDMETHODIMP VcamFilter::SetSyncSource(IReferenceClock* pClock) {
    EnterCriticalSection(&m_lock);
    m_clock = pClock;   // ComPtr 赋值 = 放旧的、加新的
    LeaveCriticalSection(&m_lock);
    // ★ 收下但从**不用**它。理由见 VcamFilter.h 里 `m_clock` 那段：
    //   活源的帧来自共享内存，用时钟去卡只会让画面停顿。
    //   收下来是为了 `GetSyncSource` 能老实回话（图有时候会设完再读回来校验）。
    Log("DShow 滤镜：SetSyncSource(%s) —— 已记录，但推流节奏按 QPC 走，不看时钟",
        pClock != nullptr ? "设置了时钟" : "清了时钟");
    return S_OK;
}

STDMETHODIMP VcamFilter::GetSyncSource(IReferenceClock** ppClock) {
    VCM_RETURN_HR_IF_NULL(ppClock, E_POINTER);
    EnterCriticalSection(&m_lock);
    const HRESULT hr = m_clock.CopyTo(ppClock);
    LeaveCriticalSection(&m_lock);
    // 没有时钟时 CopyTo 回 S_FALSE 且把 *ppClock 置空 —— 那正是这个方法的
    // 约定（「我没用时钟」不是错误）。
    return hr;
}

// ===========================================================================
// 图 / 脚
// ===========================================================================

STDMETHODIMP VcamFilter::EnumPins(IEnumPins** ppEnum) {
    VCM_RETURN_HR_IF_NULL(ppEnum, E_POINTER);
    *ppEnum = nullptr;

    Log("DShow 滤镜：EnumPins 被调用");
    ComPtr<VcamOutPin> pin;
    EnterCriticalSection(&m_lock);
    pin = m_pin;
    LeaveCriticalSection(&m_lock);
    if (pin == nullptr) return E_UNEXPECTED;

    IPin* pins[1] = {static_cast<IPin*>(pin.Get())};
    ComPtr<PinEnumerator> enumerator;
    VCM_RETURN_IF_FAILED(PinEnumerator::Create(pins, 1, &enumerator));
    *ppEnum = enumerator.Detach();
    return S_OK;
}

STDMETHODIMP VcamFilter::FindPin(LPCWSTR Id, IPin** ppPin) {
    VCM_RETURN_HR_IF_NULL(ppPin, E_POINTER);
    *ppPin = nullptr;
    VCM_RETURN_HR_IF_NULL(Id, E_POINTER);

    if (lstrcmpW(Id, kCapturePinName) != 0) {
        // 我们是单脚滤镜，「找不到」是正常回答（不是错误）。
        return VFW_E_NOT_FOUND;
    }

    EnterCriticalSection(&m_lock);
    const HRESULT hr = m_pin.CopyTo(ppPin);
    LeaveCriticalSection(&m_lock);
    return hr;
}

STDMETHODIMP VcamFilter::JoinFilterGraph(IFilterGraph* pGraph, LPCWSTR pName) {
    EnterCriticalSection(&m_lock);
    // ★ `m_graph` 这个赋值里含一次 AddRef，**必须留**：
    //   `QueryFilterInfo` 的约定是把 pGraph 连引用一起交给调用方。
    //   不 AddRef 的话调用方 Release 的是别人的引用 —— 拆图时崩在
    //   Filter Graph Manager 里，而且和这里看着毫无关系。
    m_graph = pGraph;
    m_name = (pName != nullptr) ? pName : L"";
    LeaveCriticalSection(&m_lock);

    Log("DShow 滤镜：JoinFilterGraph(%s) name=\"%s\"",
        pGraph != nullptr ? "加入图" : "从图里移除（pGraph=NULL）",
        pName != nullptr ? WideToUtf8(pName).c_str() : "");
    return S_OK;
}

STDMETHODIMP VcamFilter::QueryFilterInfo(FILTER_INFO* pInfo) {
    VCM_RETURN_HR_IF_NULL(pInfo, E_POINTER);

    EnterCriticalSection(&m_lock);
    // 连引用一起交出去（没在图里时就是 nullptr）。
    pInfo->pGraph = nullptr;
    m_graph.CopyTo(&pInfo->pGraph);
    // `achName` 是固定长度数组，截断也必须以 0 结尾 —— lstrcpynW 保证这一点。
    lstrcpynW(pInfo->achName, m_name.c_str(), MAX_FILTER_NAME);
    LeaveCriticalSection(&m_lock);
    return S_OK;
}

STDMETHODIMP VcamFilter::QueryVendorInfo(LPWSTR* pVendorInfo) {
    VCM_RETURN_HR_IF_NULL(pVendorInfo, E_POINTER);
    *pVendorInfo = nullptr;
    // 厂商名是个可选项（MSDN 明确写了可以回 E_NOTIMPL），而且返回的字符串
    // 归调用方 CoTaskMemFree —— 为一个没人看的名字去分配内存不值得。
    return E_NOTIMPL;
}

STDMETHODIMP VcamFilter::GetClassID(CLSID* pClassID) {
    VCM_RETURN_HR_IF_NULL(pClassID, E_POINTER);
    *pClassID = CLSID_CamTransmitterVcamDshow;
    return S_OK;
}

STDMETHODIMP_(ULONG) VcamFilter::GetMiscFlags() {
    // 「我是源」。这一条不是装饰：`IFilterGraph` 在决定「谁提供时间基准」
    // 「图里有没有源」的时候会问它，没有源标志的图在某些应用里会拒绝启动。
    return AM_FILTER_MISC_FLAGS_IS_SOURCE;
}

// ===========================================================================
// IUnknown
// ===========================================================================

STDMETHODIMP VcamFilter::QueryInterface(REFIID riid, void** ppv) {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;

    // 四个 IID 回**同一个**指针（`IBaseFilter` 那个子对象）：这是 COM 的规矩 ——
    // `IUnknown` 必须是「每次问都回同一个地址」，而 baseclasses 也是这么做的。
    // 注意不能写 `static_cast<IUnknown*>(this)`：这个类有两个 IUnknown 基类
    // （IBaseFilter 和 IAMFilterMiscFlags 各自带一个），那样写会直接编译不过。
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IPersist) ||
        riid == __uuidof(IMediaFilter) || riid == __uuidof(IBaseFilter)) {
        *ppv = static_cast<IBaseFilter*>(this);
    } else if (riid == __uuidof(IAMFilterMiscFlags)) {
        *ppv = static_cast<IAMFilterMiscFlags*>(this);
    } else {
        char name[40] = {};
        GuidToString(riid, name);
        Log("DShow 滤镜：QI 失败 %s（未实现该接口）", name);
        return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
}

STDMETHODIMP_(ULONG) VcamFilter::AddRef() {
    return static_cast<ULONG>(InterlockedIncrement(&m_refCount));
}

STDMETHODIMP_(ULONG) VcamFilter::Release() {
    const ULONG count = static_cast<ULONG>(InterlockedDecrement(&m_refCount));
    if (count == 0) delete this;
    return count;
}

}  // namespace vcam
