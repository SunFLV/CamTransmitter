#include "VcamOutPin.h"

#include "ClassFactory.h"
#include "Clock.h"
#include "Enumerators.h"
#include "GuidUtil.h"
#include "Log.h"
#include "MediaTypeUtils.h"
#include "ShmemFrameSource.h"
#include "VcamConfig.h"
#include "VcamFilter.h"

#include <cstring>

namespace vcam {

// ===========================================================================
// 构造 / 析构 / 内部接口
// ===========================================================================

/// 线程入口。`CreateThread` 收的是 `void*`，这里只做转发。
DWORD WINAPI VcamOutPin::StreamThreadEntry(void* param) {
    auto* ctx = static_cast<StreamContext*>(param);
    ctx->ThreadProc();
    if (ctx->Release()) {
        // 走到这里说明脚那一份引用早就没了（图拆完、线程还在收尾）。
        // 于是收尾就在线程里做。
        DestroyStreamContext(ctx);
    }
    return 0;
}

/// 关句柄 + 释放。脚和线程**都可能**是最后一个持有者，所以两个句柄
/// 都只在这里关，不在别处。
void VcamOutPin::DestroyStreamContext(StreamContext* ctx) {
    if (ctx->hStop != nullptr) CloseHandle(ctx->hStop);
    if (ctx->hThread != nullptr) CloseHandle(ctx->hThread);
    delete ctx;
}

VcamOutPin::StreamContext::StreamContext() {
    // 理由见头里 StreamContext 上面那段。这一句和下面那句是**成对**的，
    // 中间无论从哪条路出去（正常析构 / 被 `delete`）都会走到析构。
    InterlockedIncrement(&g_cDllRefs);
}

VcamOutPin::StreamContext::~StreamContext() {
    InterlockedDecrement(&g_cDllRefs);
}

VcamOutPin::VcamOutPin(VcamFilter* pFilter) : m_pFilter(pFilter) {
    InterlockedIncrement(&g_cDllRefs);
}

VcamOutPin::~VcamOutPin() {
    if (m_stream != nullptr) {
        // 正常路径上 `Inactive()` 已经把它清掉了。这里兜底：滤镜是被直接释放
        // （没走 Stop）的，那也先把线程停掉 —— 停不掉的话 [StopStreaming]
        // 会放弃等待并让线程自己去收尾，不会在这里悬空。
        StopStreaming();
    }
    FreeMediaType(m_mt);
    InterlockedDecrement(&g_cDllRefs);
}

HRESULT VcamOutPin::Create(VcamFilter* pFilter, VcamOutPin** ppPin) {
    VCM_RETURN_HR_IF_NULL(ppPin, E_POINTER);
    *ppPin = nullptr;
    VCM_RETURN_HR_IF_NULL(pFilter, E_POINTER);

    // ★ 两步写法（`Attach`）而不是 `ComPtr<VcamOutPin> pin(new VcamOutPin(...))`：
    //   后者会多漏一份引用。理由见 DshowCommon.h 顶上那段。
    ComPtr<VcamOutPin> pin;
    pin.Attach(new (std::nothrow) VcamOutPin(pFilter));
    VCM_RETURN_HR_IF_NULL(pin.Get(), E_OUTOFMEMORY);

    // 几何在**建脚的时候读一次**，之后就固定。理由见 VcamOutPin.h 里 `m_mt` 那段。
    const VcamGeometry geo = ReadVcamConfig();
    pin->m_width = geo.width;
    pin->m_height = geo.height;
    pin->m_fps = geo.fps;
    // 行跨距 = 宽度（紧密排列）。共享内存契约里的 stride 就是这个值 ——
    // 两边必须一致，否则同一帧在 MF 和 DShow 两个后端里会被解释成两种排布。
    pin->m_stride = geo.width;
    pin->m_pinName = kCapturePinName;

    AM_MEDIA_TYPE* pmt = nullptr;
    VCM_RETURN_IF_FAILED(CreateNv12MediaTypeDshow(geo.width, geo.height, geo.fps, &pmt));
    // ★ 把内容搬进来、把**壳**放掉：`pbFormat` 的所有权跟着搬，不能连着壳一起
    //   DeleteMediaType（那会把 pbFormat 也释放掉）。这行之后 pmt 只剩一个空壳。
    pin->m_mt = *pmt;
    CoTaskMemFree(pmt);

    if (geo.adjusted || !geo.fromFile) {
        // 读不到配置不算错（缺省值本来就是合法几何），但**要说一句**：
        // 用户看到的画面尺寸和他在界面上填的不一样时，这是唯一能解释的地方。
        Log("DShow 输出脚：几何来自%s %ux%u @ %u fps%s",
            geo.fromFile ? "vcamrc" : "缺省值（vcamrc 没读到）", geo.width, geo.height,
            geo.fps, geo.adjusted ? "（有值超出范围被规整过）" : "");
    } else {
        Log("DShow 输出脚：几何 %ux%u @ %u fps（来自 vcamrc）", geo.width, geo.height,
            geo.fps);
    }

    *ppPin = pin.Detach();
    return S_OK;
}

HRESULT VcamOutPin::CheckFilterAlive() const {
    // 滤镜已经析构而应用还握着这个脚：**所有方法都到这里为止**。
    // 返回 E_UNEXPECTED 而不是去访问 m_pFilter —— 那才是这个函数存在的全部意义。
    return (m_pFilter != nullptr) ? S_OK : E_UNEXPECTED;
}

UINT64 VcamOutPin::DeliveredFrames() const {
    return (m_stream != nullptr) ? static_cast<UINT64>(m_stream->deliveredFrames) : 0;
}

HRESULT VcamOutPin::StreamError() const {
    return (m_stream != nullptr) ? static_cast<HRESULT>(m_stream->streamError) : S_OK;
}

void VcamOutPin::Detach() {
    // 先停线程（有上限），再切断回指 —— 顺序不能反：线程那一侧虽然是独立的，
    // 但 `Inactive()` 里要读 m_pFilter 的状态，切断之后就读不到了。
    if (m_stream != nullptr) {
        StopStreaming();
    }
    // 这就是「已失效」的**唯一**标志 —— 所有方法都经 [CheckFilterAlive] 看它，
    // 不再另设一个 bool：两个标志总有一天会不一致，而不一致的那天症状是
    // 某个方法在野指针上跑。
    m_pFilter = nullptr;
}

// ===========================================================================
// IUnknown
// ===========================================================================

STDMETHODIMP VcamOutPin::QueryInterface(REFIID riid, void** ppv) {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(IPin)) {
        *ppv = static_cast<IPin*>(this);
    } else if (riid == __uuidof(IAMStreamConfig)) {
        *ppv = static_cast<IAMStreamConfig*>(this);
        Log("DShow 输出脚：QI 命中 IAMStreamConfig");
    } else if (riid == __uuidof(IKsPropertySet)) {
        *ppv = static_cast<IKsPropertySet*>(this);
        Log("DShow 输出脚：QI 命中 IKsPropertySet");
    } else {
        // ★ **查不到接口要记一笔**，而且这一次和 MF 那侧的理由不同：
        //   MF 那侧是为了查出「Frame Server 需要哪些必需接口」；
        //   这里是因为「应用要的某个接口我们没实现」是**唯一**能解释
        //   「设备出现在列表里但连不上」的线索。第一次上真消费者时，
        //   这一行日志就是答案（计划里风险 3 的答案来源）。
        char name[40] = {};
        GuidToString(riid, name);
        Log("DShow 输出脚：QI 失败 %s（未实现该接口）", name);
        return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
}

STDMETHODIMP_(ULONG) VcamOutPin::AddRef() {
    return static_cast<ULONG>(InterlockedIncrement(&m_refCount));
}

STDMETHODIMP_(ULONG) VcamOutPin::Release() {
    const ULONG count = static_cast<ULONG>(InterlockedDecrement(&m_refCount));
    if (count == 0) delete this;
    return count;
}

// ===========================================================================
// 连接的协商
// ===========================================================================

HRESULT VcamOutPin::BuildCurrentMediaType(AM_MEDIA_TYPE** ppmt) const {
    return CreateNv12MediaTypeDshow(m_width, m_height, m_fps, ppmt);
}

HRESULT VcamOutPin::ValidateMediaType(const AM_MEDIA_TYPE* pmt) const {
    // pmt == nullptr 是**合法**的：`IPin::Connect(pin, NULL)` 的意思是
    // 「你挑一个类型」。这时我们当然挑自己声明的那一个，所以直接成功。
    if (pmt == nullptr) return S_OK;

    if (!IsNv12Type(pmt)) {
        Log("DShow 输出脚：拒绝媒体类型 —— 只声明 NV12（majortype/subtype 对不上）");
        return VFW_E_TYPE_NOT_ACCEPTED;
    }

    UINT32 w = 0;
    UINT32 h = 0;
    UINT32 fps = 0;
    if (!ReadVideoGeometry(pmt, &w, &h, &fps)) {
        Log("DShow 输出脚：拒绝媒体类型 —— 格式头读不出宽高（cbFormat 或 formattype 不对）");
        return VFW_E_INVALIDMEDIATYPE;
    }

    // ★ 几何必须**完全一致**，这是硬要求而不是保守：
    //   段（共享内存）是在写方那边按配置开的，我们来什么尺寸就声明什么尺寸的话，
    //   一旦应用要的不是配置里的那个尺寸，画面就会整帧错位（宽高对不上），
    //   而不是「小一点但正常」。宁可在连接期就失败。
    //   改几何的正确路径：PC 端界面改 → 应用重开一次摄像头（那时滤镜会被重建，
    //   几何自然跟着变）。见 docs/dshow-backend.md。
    if (w != m_width || h != m_height) {
        Log("DShow 输出脚：拒绝媒体类型 —— 应用要 %ux%u，声明的是 %ux%u"
            "（改尺寸要在 PC 端界面里改，然后重开一次摄像头）",
            w, h, m_width, m_height);
        return VFW_E_INVALIDMEDIATYPE;
    }

    // ★ 帧率**不卡**，只记一笔。理由是它和几何不是一类东西：
    //   几何不符会让画面直接坏掉，而帧率不符只会让「应用以为的节奏」和
    //   「实际节奏」不一致 —— 而实际节奏由样本时间戳表达，应用看的是时间戳。
    //   为了一个 AvgTimePerFrame 把连接拒掉，代价是摄像头在这个应用里彻底不可用。
    if (fps != m_fps) {
        Log("DShow 输出脚：应用要 %u fps，我们按 vcamrc 的 %u fps 发"
            "（帧率由写方决定，这里只是声明）",
            fps, m_fps);
    }
    return S_OK;
}

HRESULT VcamOutPin::DecideAllocator(IMemInputPin* pInputPin, IMemAllocator** ppAllocator) {
    VCM_RETURN_HR_IF_NULL(pInputPin, E_POINTER);
    VCM_RETURN_HR_IF_NULL(ppAllocator, E_POINTER);
    *ppAllocator = nullptr;

    const UINT32 frameBytes = Nv12FrameBytes(m_stride, m_height);

    // 先问下游对分配器有什么要求（对齐、前缀这类）。我们只覆盖「一帧要多大」
    // 和「要几个」，其余原样带着走 —— 那是下游自己声明的约束，改它就是给自己挖坑。
    ALLOCATOR_PROPERTIES req{};
    const HRESULT reqHr = pInputPin->GetAllocatorRequirements(&req);
    if (FAILED(reqHr)) {
        req = ALLOCATOR_PROPERTIES{};
    }
    if (req.cbAlign == 0) {
        req.cbAlign = 1;   // 0 在这里的约定是「随便」，而 0 直接传给 SetProperties 是无效值
    }
    req.cbBuffer = static_cast<LONG>(frameBytes);
    // 两个缓冲。一个也不是不行，但那样 `GetBuffer` 必然要等到下游把上一帧还回来
    // 才能拿到下一个 —— 只要下游稍微慢一点，推流线程就整帧整帧地卡在等待上，
    // 而 `Stop()` 的等待上限也会更容易被顶到。两个是最小的、能吸收一拍抖动的值。
    req.cBuffers = 2;
    req.cbPrefix = 0;

    // ① 优先用下游自己的分配器。这是 DShow 的正规做法：它可能不是普通内存
    //    （D3D 纹理、共享内存），换成我们自己的会破坏下游的性能路径，
    //    甚至让某些下游直接拒绝。
    ComPtr<IMemAllocator> allocator;
    HRESULT hr = pInputPin->GetAllocator(&allocator);
    if (SUCCEEDED(hr) && allocator != nullptr) {
        ALLOCATOR_PROPERTIES actual{};
        hr = allocator->SetProperties(&req, &actual);
        if (SUCCEEDED(hr)) {
            if (actual.cbBuffer < static_cast<LONG>(frameBytes) ||
                actual.cBuffers < 1) {
                Log("DShow 输出脚：下游的分配器只给到 cbBuffer=%ld cBuffers=%ld，"
                    "装不下一帧（%u 字节）—— 作废，改建我们自己的",
                    actual.cbBuffer, actual.cBuffers, frameBytes);
                hr = E_FAIL;
            } else {
                Log("DShow 输出脚：用下游的分配器 cbBuffer=%ld cBuffers=%ld",
                    actual.cbBuffer, actual.cBuffers);
                *ppAllocator = allocator.Detach();
                return S_OK;
            }
        } else {
            Log("DShow 输出脚：下游的分配器 SetProperties 失败 hr=0x%08lX —— 改建我们自己的",
                static_cast<unsigned long>(hr));
        }
        // 走到这里说明下游的分配器不能用。**放了它**再自己造，
        // 不能留着上一份引用（下面 CoCreateInstance 会覆盖 allocator）。
        allocator.Reset();
    } else {
        Log("DShow 输出脚：下游没提供分配器（hr=0x%08lX）—— 我们自己造一个",
            static_cast<unsigned long>(hr));
    }

    // ② 自己造一个。这是 MSDN 给出的标准兜底：`CLSID_MemoryAllocator` 在 quartz.dll 里。
    hr = CoCreateInstance(CLSID_MemoryAllocator, nullptr, CLSCTX_INPROC_SERVER,
                          IID_PPV_ARGS(&allocator));
    VCM_RETURN_IF_FAILED(hr);
    VCM_RETURN_HR_IF_NULL(allocator.Get(), E_OUTOFMEMORY);

    ALLOCATOR_PROPERTIES actual{};
    hr = allocator->SetProperties(&req, &actual);
    if (FAILED(hr)) {
        Log("DShow 输出脚：自己的分配器 SetProperties 失败 hr=0x%08lX",
            static_cast<unsigned long>(hr));
        return hr;
    }
    // 告诉下游「用这个」。**必须调** —— 不调的话下游会以为自己那个还在用。
    //
    // 第二个参数是 `bReadOnly`：**「这些样本对下游是只读的」**，不是「这个分配器
    // 是我们建的」。（这一栏的名字很不显眼，`strmif.h` 里连注释都没有，
    // 只有官方文档那一页写了 `bReadOnly` 三个字。）
    //
    // 我们传 TRUE：采集缓冲本来就不该被下游改写，这是一条**声明**而不是一条检查。
    // 实践上绝大多数下游（渲染器、Sample Grabber）根本不看这一栏；看它的那些
    // 是「需要原地改像素」的滤镜，而它们接到采集源上本来也不成立。
    // 万一真撞上一个因此拒收的下游，症状会是 QueryAccept/ReceiveConnection 失败 ——
    // 那时候把这里改成 FALSE 再试。
    hr = pInputPin->NotifyAllocator(allocator.Get(), TRUE);
    if (FAILED(hr)) {
        Log("DShow 输出脚：NotifyAllocator 失败 hr=0x%08lX", static_cast<unsigned long>(hr));
        return hr;
    }
    Log("DShow 输出脚：自建分配器 cbBuffer=%ld cBuffers=%ld", actual.cbBuffer,
        actual.cBuffers);
    *ppAllocator = allocator.Detach();
    return S_OK;
}

STDMETHODIMP VcamOutPin::Connect(IPin* pReceivePin, const AM_MEDIA_TYPE* pmt) {
    const HRESULT alive = CheckFilterAlive();
    if (FAILED(alive)) return alive;
    VCM_RETURN_HR_IF_NULL(pReceivePin, E_POINTER);

    if (m_pConnectedPin != nullptr) return VFW_E_ALREADY_CONNECTED;
    if (m_pFilter->State() != State_Stopped) return VFW_E_NOT_STOPPED;

    // 我们要真的往对方推样本，所以对方必须是输入脚（实现 IMemInputPin）。
    ComPtr<IMemInputPin> inputPin;
    HRESULT hr = pReceivePin->QueryInterface(IID_PPV_ARGS(&inputPin));
    if (FAILED(hr)) {
        Log("DShow 输出脚：对方不实现 IMemInputPin（hr=0x%08lX）—— 推不了样本",
            static_cast<unsigned long>(hr));
        return VFW_E_NO_TRANSPORT;
    }

    hr = ValidateMediaType(pmt);
    if (FAILED(hr)) return hr;

    // 无论应用给的是 NULL 还是它自己挑的（我们已经验过几何一致），
    // 真正连的都用**我们声明的那一个**：`m_mt` 里的 AvgTimePerFrame、biSizeImage
    // 这些都是和共享内存契约对上的，让应用那份替换进来只会引入不一致。
    hr = pReceivePin->QueryAccept(&m_mt);
    if (FAILED(hr)) {
        Log("DShow 输出脚：对方 QueryAccept 拒了 NV12 %ux%u（hr=0x%08lX）",
            m_width, m_height, static_cast<unsigned long>(hr));
        return VFW_E_TYPE_NOT_ACCEPTED;
    }

    hr = pReceivePin->ReceiveConnection(this, &m_mt);
    if (FAILED(hr)) {
        Log("DShow 输出脚：ReceiveConnection 失败 hr=0x%08lX", static_cast<unsigned long>(hr));
        return hr;
    }

    ComPtr<IMemAllocator> allocator;
    hr = DecideAllocator(inputPin.Get(), &allocator);
    if (FAILED(hr)) {
        // 连接已经建立了，分配器却没谈成 —— 必须**撤回**，否则对方会一直以为
        // 连上了，而图重连时对方会回 VFW_E_ALREADY_CONNECTED，症状是
        // 「第一次连不上，之后永远连不上」。
        pReceivePin->Disconnect();
        Log("DShow 输出脚：分配器没谈成 hr=0x%08lX，已撤回这次连接",
            static_cast<unsigned long>(hr));
        return hr;
    }

    m_pConnectedPin = pReceivePin;
    m_pInputPin = inputPin;
    m_pAllocator = allocator;

    Log("DShow 输出脚：已连接（NV12 %ux%u @ %u fps，stride=%u，一帧 %u 字节）",
        m_width, m_height, m_fps, m_stride, Nv12FrameBytes(m_stride, m_height));
    return S_OK;
}

STDMETHODIMP VcamOutPin::ReceiveConnection(IPin*, const AM_MEDIA_TYPE*) {
    // 这是个**输出脚**：主动方是我们，所以「别人拿类型来要求连到我身上」
    // 这件事在拓扑上不成立。（输入脚才实现 ReceiveConnection。）
    return E_UNEXPECTED;
}

STDMETHODIMP VcamOutPin::Disconnect() {
    if (m_pFilter != nullptr && m_pFilter->State() != State_Stopped) {
        return VFW_E_NOT_STOPPED;
    }

    Log("DShow 输出脚：Disconnect 进入");
    ComPtr<IPin> other = m_pConnectedPin;
    // ★★ 顺序是关键：**先把我们这一侧清空，再通知对方。**
    //    对方的 `Disconnect()` 会回调进这个方法；那时我们已经是「未连接」，
    //    上面那句 `m_pConnectedPin != nullptr` 为假时会走到这里又清一次空 ——
    //    这一路必须立刻收敛，否则两边互相调就是栈溢出。
    //    （baseclasses 里那个 `IsConnected()` 早退是同一个技巧。）
    m_pConnectedPin.Reset();
    Log("DShow 输出脚：Disconnect 清掉对端");
    m_pInputPin.Reset();
    Log("DShow 输出脚：Disconnect 清掉 IMemInputPin");
    m_pAllocator.Reset();
    Log("DShow 输出脚：Disconnect 清掉分配器");

    if (other != nullptr) {
        Log("DShow 输出脚：Disconnect 通知对端");
        other->Disconnect();
        Log("DShow 输出脚：Disconnect 对端返回");
    }
    Log("DShow 输出脚：Disconnect 返回");
    return S_OK;
}

STDMETHODIMP VcamOutPin::ConnectedTo(IPin** ppPin) {
    VCM_RETURN_HR_IF_NULL(ppPin, E_POINTER);
    *ppPin = nullptr;
    if (m_pConnectedPin == nullptr) return VFW_E_NOT_CONNECTED;
    return m_pConnectedPin.CopyTo(ppPin);
}

STDMETHODIMP VcamOutPin::ConnectionMediaType(AM_MEDIA_TYPE* pmt) {
    VCM_RETURN_HR_IF_NULL(pmt, E_POINTER);
    // 先清零：`CopyMediaType` 会把目标整块覆盖，里面那个 pbFormat 指针
    // 如果是垃圾值就没人能回收了。调用方**不需要**预初始化这个结构体。
    *pmt = AM_MEDIA_TYPE{};
    if (m_pConnectedPin == nullptr) return VFW_E_NOT_CONNECTED;
    return CopyMediaType(pmt, &m_mt);
}

STDMETHODIMP VcamOutPin::QueryPinInfo(PIN_INFO* pInfo) {
    VCM_RETURN_HR_IF_NULL(pInfo, E_POINTER);

    // ★ `pFilter` 是要**连引用一起交出去**的（调用方会 Release）。
    //   少一次 AddRef 的症状是拆图时随机崩，而且崩在 Filter Graph Manager 里。
    pInfo->pFilter = nullptr;
    if (m_pFilter != nullptr) {
        m_pFilter->AddRef();
        pInfo->pFilter = m_pFilter;
    }
    pInfo->dir = PINDIR_OUTPUT;
    // lstrcpynW 保证以 0 结尾（不用 strsafe 是因为那要多拉一个头，
    // 而这里只需要「截断也一定收尾」这一条性质）。
    lstrcpynW(pInfo->achName, m_pinName.c_str(), MAX_FILTER_NAME);
    return S_OK;
}

STDMETHODIMP VcamOutPin::QueryDirection(PIN_DIRECTION* pPinDir) {
    VCM_RETURN_HR_IF_NULL(pPinDir, E_POINTER);
    *pPinDir = PINDIR_OUTPUT;
    return S_OK;
}

STDMETHODIMP VcamOutPin::QueryId(LPWSTR* Id) {
    VCM_RETURN_HR_IF_NULL(Id, E_POINTER);
    *Id = nullptr;
    const size_t bytes = (m_pinName.size() + 1) * sizeof(wchar_t);
    auto* copy = static_cast<LPWSTR>(CoTaskMemAlloc(bytes));
    VCM_RETURN_HR_IF_NULL(copy, E_OUTOFMEMORY);
    std::memcpy(copy, m_pinName.c_str(), bytes);
    *Id = copy;
    return S_OK;
}

STDMETHODIMP VcamOutPin::QueryAccept(const AM_MEDIA_TYPE* pmt) {
    const HRESULT alive = CheckFilterAlive();
    if (FAILED(alive)) return alive;
    return ValidateMediaType(pmt);
}

STDMETHODIMP VcamOutPin::EnumMediaTypes(IEnumMediaTypes** ppEnum) {
    VCM_RETURN_HR_IF_NULL(ppEnum, E_POINTER);
    *ppEnum = nullptr;

    Log("DShow 输出脚：EnumMediaTypes 被调用");
    // 只声明一种格式（见计划的取舍：不加 YUY2/RGB24）。枚举器的构造会**深拷贝**，
    // 所以这里传地址就行。
    const AM_MEDIA_TYPE* types[1] = {&m_mt};
    ComPtr<MediaTypeEnumerator> enumerator;
    VCM_RETURN_IF_FAILED(MediaTypeEnumerator::Create(types, 1, &enumerator));
    *ppEnum = enumerator.Detach();
    return S_OK;
}

STDMETHODIMP VcamOutPin::QueryInternalConnections(IPin**, ULONG*) {
    // 「不是切换滤镜」的正规回答。MSDN：非切换滤镜（源、渲染器）返回 E_NOTIMPL。
    return E_NOTIMPL;
}

STDMETHODIMP VcamOutPin::EndOfStream() {
    // 源不收到 EndOfStream（它是往下游发的，方向相反）。
    return E_UNEXPECTED;
}

STDMETHODIMP VcamOutPin::BeginFlush() {
    return E_UNEXPECTED;
}

STDMETHODIMP VcamOutPin::EndFlush() {
    return E_UNEXPECTED;
}

STDMETHODIMP VcamOutPin::NewSegment(REFERENCE_TIME, REFERENCE_TIME, double) {
    return E_UNEXPECTED;
}

// ===========================================================================
// IAMStreamConfig
// ===========================================================================

STDMETHODIMP VcamOutPin::SetFormat(AM_MEDIA_TYPE* pmt) {
    VCM_RETURN_HR_IF_NULL(pmt, E_POINTER);
    const HRESULT alive = CheckFilterAlive();
    if (FAILED(alive)) return alive;

    // 连接之后再改格式会让「已经发出去的样本」和「新声明的格式」对不上，
    // DShow 的正规做法就是只在 Stopped 下允许改。
    if (m_pFilter->State() != State_Stopped) return VFW_E_NOT_STOPPED;

    const HRESULT hr = ValidateMediaType(pmt);
    if (FAILED(hr)) return hr;

    // 几何一致（`ValidateMediaType` 已经保证了）—— 于是 `m_mt` 不需要任何改动。
    //
    // ★ 这里**故意不把 pmt 抄进 m_mt**：应用那份里的 `biSizeImage`、
    //   `AvgTimePerFrame`、`lSampleSize` 都可能是它自己填的，抄进来的结果
    //   是「对外声明的」和「实际发的」不一致 —— 而这两者必须逐字节相等，
    //   否则消费端按声明去解读缓冲就会读出斜的、或者半帧的画面。
    Log("DShow 输出脚：SetFormat 收到 NV12 %ux%u，和当前声明一致，保持不变",
        m_width, m_height);
    return S_OK;
}

STDMETHODIMP VcamOutPin::GetFormat(AM_MEDIA_TYPE** ppmt) {
    VCM_RETURN_HR_IF_NULL(ppmt, E_POINTER);
    *ppmt = nullptr;
    Log("DShow 输出脚：GetFormat 被调用");
    AM_MEDIA_TYPE* pmt = nullptr;
    VCM_RETURN_IF_FAILED(BuildCurrentMediaType(&pmt));
    *ppmt = pmt;
    return S_OK;
}

STDMETHODIMP VcamOutPin::GetNumberOfCapabilities(int* piCount, int* piSize) {
    VCM_RETURN_HR_IF_NULL(piCount, E_POINTER);
    VCM_RETURN_HR_IF_NULL(piSize, E_POINTER);
    // **只有一个**档。理由见下面 `GetStreamCaps` 里那段。
    *piCount = 1;
    *piSize = sizeof(VIDEO_STREAM_CONFIG_CAPS);
    Log("DShow 输出脚：GetNumberOfCapabilities -> count=1 size=%u",
        static_cast<unsigned>(sizeof(VIDEO_STREAM_CONFIG_CAPS)));
    return S_OK;
}

STDMETHODIMP VcamOutPin::GetStreamCaps(int iIndex, AM_MEDIA_TYPE** ppmt, BYTE* pSCC) {
    VCM_RETURN_HR_IF_NULL(ppmt, E_POINTER);
    *ppmt = nullptr;
    Log("DShow 输出脚：GetStreamCaps(%d)", iIndex);
    if (iIndex != 0) return S_FALSE;

    AM_MEDIA_TYPE* pmt = nullptr;
    VCM_RETURN_IF_FAILED(BuildCurrentMediaType(&pmt));

    if (pSCC != nullptr) {
        // ★ 输出尺寸的上下限**都**是当前几何（min == max）。
        //
        //   这不是偷懒，是这一层唯一诚实的选择：段是按配置开的、写方是按配置发帧的，
        //   我们没有任何缩放能力。声明一个「160x120 ~ 4096x4096」的区间，
        //   等于告诉应用「这些尺寸都行」—— 而应用真的挑一个别的尺寸时，
        //   我们要么拒绝（连接失败，用户看到的是「摄像头打不开」），
        //   要么假装接受然后发错位的画面。两个都比「只有一个档」差。
        //
        //   代价：应用里那个分辨率下拉框只有一个选项。这是**如实**的，
        //   改尺寸要去 PC 端界面改（那会让写方按新尺寸解码、重开一次摄像头后生效）。
        auto* caps = reinterpret_cast<VIDEO_STREAM_CONFIG_CAPS*>(pSCC);
        *caps = VIDEO_STREAM_CONFIG_CAPS{};
        caps->guid = FORMAT_VideoInfo2;   // 和上面 BuildCurrentMediaType 声明的一致
        caps->VideoStandard = 0;   // 数字源，没有模拟制式可报
        caps->InputSize = SIZE{static_cast<LONG>(m_width), static_cast<LONG>(m_height)};
        caps->MinCroppingSize = caps->InputSize;
        caps->MaxCroppingSize = caps->InputSize;
        caps->CropGranularityX = 0;
        caps->CropGranularityY = 0;
        caps->CropAlignX = 0;
        caps->CropAlignY = 0;
        caps->MinOutputSize = caps->InputSize;
        caps->MaxOutputSize = caps->InputSize;
        caps->OutputGranularityX = 0;
        caps->OutputGranularityY = 0;
        caps->StretchTapsX = 0;   // 不做拉伸
        caps->StretchTapsY = 0;
        caps->ShrinkTapsX = 0;
        caps->ShrinkTapsY = 0;
        const LONGLONG interval = (m_fps != 0) ? (10000000LL / m_fps) : (10000000LL / 30);
        caps->MinFrameInterval = interval;
        caps->MaxFrameInterval = interval;
        const LONG bitsPerSecond =
            static_cast<LONG>(static_cast<LONGLONG>(Nv12FrameBytes(m_stride, m_height)) *
                              10000000LL / interval);
        caps->MinBitsPerSecond = bitsPerSecond;
        caps->MaxBitsPerSecond = bitsPerSecond;
    }

    *ppmt = pmt;
    return S_OK;
}

// ===========================================================================
// IKsPropertySet
// ===========================================================================

STDMETHODIMP VcamOutPin::Set(REFGUID, DWORD, LPVOID, DWORD, LPVOID, DWORD) {
    // 这两条属性都是只读的（`QuerySupported` 也是这么答的）。
    return E_PROP_SET_UNSUPPORTED;
}

STDMETHODIMP VcamOutPin::Get(REFGUID guidPropSet, DWORD dwPropID, LPVOID pInstanceData,
                            DWORD cbInstanceData, LPVOID pPropData, DWORD cbPropData,
                            DWORD* pcbReturned) {
    if (pcbReturned == nullptr) return E_POINTER;
    *pcbReturned = 0;

    if (guidPropSet != AMPROPSETID_Pin) return E_PROP_SET_UNSUPPORTED;
    // 这两条属性都没有实例数据。传了实例数据的调用方找的是另一条属性。
    if (pInstanceData != nullptr || cbInstanceData != 0) return E_PROP_ID_UNSUPPORTED;
    if (dwPropID != static_cast<DWORD>(AMPROPERTY_PIN_CATEGORY) &&
        dwPropID != static_cast<DWORD>(AMPROPERTY_PIN_MEDIUM)) {
        return E_PROP_ID_UNSUPPORTED;
    }

    const DWORD need = sizeof(GUID);
    // 「问多大」这种调用（不传缓冲，只给一个长度变量）是常见写法，
    // 直接回答长度最省事，也不会有歧义。
    if (pPropData == nullptr) {
        *pcbReturned = need;
        return S_OK;
    }
    if (cbPropData < need) {
        *pcbReturned = need;
        return E_UNEXPECTED;
    }

    auto* out = static_cast<GUID*>(pPropData);
    if (dwPropID == static_cast<DWORD>(AMPROPERTY_PIN_CATEGORY)) {
        // ★ 报 PIN_CATEGORY_CAPTURE 是**必需**的，不是锦上添花：
        //   `ICaptureGraphBuilder2::FindPin(设备, PINDIR_OUTPUT, PIN_CATEGORY_CAPTURE, ...)`
        //   就靠问这一条来认出采集脚。不报的话，用 ICaptureGraphBuilder2 搭图的应用
        //   （老式采集程序、一部分 Qt/OpenCV 封装）会报「找不到采集输出脚」。
        *out = PIN_CATEGORY_CAPTURE;
    } else {
        // 我们的「介质」是 GUID_NULL —— 也就是「没有特定的传输介质」，
        // 这是数字源表达「我就是直连」的正规写法（注册进 IFilterMapper2 时
        // 也是按 GUID_NULL 注册的，两边必须一致）。
        *out = GUID_NULL;
    }
    *pcbReturned = need;
    return S_OK;
}

STDMETHODIMP VcamOutPin::QuerySupported(REFGUID guidPropSet, DWORD dwPropID,
                                       DWORD* pTypeSupport) {
    VCM_RETURN_HR_IF_NULL(pTypeSupport, E_POINTER);
    *pTypeSupport = 0;

    if (guidPropSet != AMPROPSETID_Pin) return E_PROP_SET_UNSUPPORTED;
    if (dwPropID != static_cast<DWORD>(AMPROPERTY_PIN_CATEGORY) &&
        dwPropID != static_cast<DWORD>(AMPROPERTY_PIN_MEDIUM)) {
        return E_PROP_ID_UNSUPPORTED;
    }
    // 只支持 GET。
    *pTypeSupport = KSPROPERTY_SUPPORT_GET;
    return S_OK;
}

// ===========================================================================
// 推流
// ===========================================================================

HRESULT VcamOutPin::Active() {
    const HRESULT alive = CheckFilterAlive();
    if (FAILED(alive)) return alive;

    // 没连上就没有分配器，也就没有推流可谈。返回 S_OK 而不是失败：
    // 「图上有个没连的输出脚」是完全正常的中间状态（比如应用只是打开设备但
    // 还没决定连谁），图照样要能从 Stopped 走到 Running。
    if (m_pAllocator == nullptr || m_pConnectedPin == nullptr) {
        return S_OK;
    }
    if (m_stream != nullptr) {
        return S_OK;   // 已经活着了（Paused → Running 再走一次不该重启一轮）
    }

    HRESULT hr = m_pAllocator->Commit();
    if (FAILED(hr)) {
        Log("DShow 输出脚：分配器 Commit 失败 hr=0x%08lX", static_cast<unsigned long>(hr));
        return hr;
    }

    hr = StartStreaming();
    if (FAILED(hr)) {
        Log("DShow 输出脚：启动推流线程失败 hr=0x%08lX", static_cast<unsigned long>(hr));
        m_pAllocator->Decommit();
        return hr;
    }
    return S_OK;
}

HRESULT VcamOutPin::Inactive() {
    StopStreaming();
    if (m_pAllocator != nullptr) {
        // Decommit 之后 GetBuffer 会回 VFW_E_NOT_COMMITTED，线程正常退出。
        // 重复 Decommit 是幂等的。
        m_pAllocator->Decommit();
    }
    return S_OK;
}

HRESULT VcamOutPin::StartStreaming() {
    // ★ 这里用 `unique_ptr` 而不是 `ComPtr`：`StreamContext` 不是 COM 对象，
    //   它的 `Release()` 返回 bool（「这次是不是把对象销毁了」），和 ComPtr
    //   要的 `ULONG Release()` 对不上。手工引用计数 + unique_ptr 管「脚之前」
    //   那一段，`release()` 之后交给 `m_stream` 管，两段都清清楚楚。
    std::unique_ptr<StreamContext> ctx(new (std::nothrow) StreamContext());
    VCM_RETURN_HR_IF_NULL(ctx.get(), E_OUTOFMEMORY);

    ctx->allocator = m_pAllocator;
    ctx->inputPin = m_pInputPin;
    ctx->connectedPin = m_pConnectedPin;
    ctx->width = m_width;
    ctx->height = m_height;
    ctx->stride = m_stride;
    ctx->frameDuration = (m_fps != 0) ? (10000000LL / m_fps) : (10000000LL / 30);

    // 帧源在 **Active 里建**，而不是建脚的时候就建。
    //
    // ★ 这一段是有意的时序：段（75 MB）只在真有消费者把摄像头打开的时候存在。
    //   「装了驱动就有个常驻的段」和「谁打开谁建」是两种设计，契约选的是后者
    //   （没人开摄像头时，写方探不到段，于是它自己也不发帧 —— 这正是我们想要的）。
    ctx->frameSource =
        std::make_unique<ShmemFrameSource>(ResolveSectionName(kDshowSectionName));
    HRESULT hr = ctx->frameSource->Initialize(m_width, m_height, m_fps);
    if (FAILED(hr)) {
        Log("DShow 输出脚：帧源 Initialize 失败 hr=0x%08lX", static_cast<unsigned long>(hr));
        return hr;
    }
    ctx->frameSource->OnStreamStart();

    ctx->hStop = CreateEventW(nullptr, TRUE /*手动重置*/, FALSE, nullptr);
    VCM_RETURN_HR_IF_NULL(ctx->hStop, HRESULT_FROM_WIN32(GetLastError()));

    // 时间轴的起点。sample 时间 = 帧号 × 帧时长，而帧号由「从这里开始过了多久」
    // 算出来 —— 见 `StreamContext::ThreadProc` 里那段。
    ctx->startHns = NowHns();

    // ★ 引用计数的交接，共两份：
    //     ① 脚这一份 —— 下面 `release()` 出来的裸指针存进 `m_stream`。
    //     ② 线程那一份 —— 上面先 `AddRef` 再把它作为参数传给 `CreateThread`。
    //   谁最后放谁负责销毁，所以「线程卡住、脚已经被拆掉」这条路也是安全的：
    //   那时计数还剩 1（线程那份），线程醒来自己收尾。
    ctx->AddRef();
    ctx->hThread = CreateThread(nullptr, 0, &VcamOutPin::StreamThreadEntry, ctx.get(), 0, nullptr);
    if (ctx->hThread == nullptr) {
        const HRESULT threadHr = HRESULT_FROM_WIN32(GetLastError());
        ctx->Release();   // 撤掉给线程的那份；存活计数回到 1，由 unique_ptr 收
        // 帧源的手柄要显式关掉（不能指望析构 —— 正常路径上那几个句柄的关闭
        // 是**线程**在收尾时做的，这里根本没有线程）。
        ctx->frameSource->Shutdown();
        Log("DShow 输出脚：CreateThread 失败 hr=0x%08lX，已回滚", static_cast<unsigned long>(threadHr));
        return threadHr;
    }

    m_stream = ctx.release();
    const std::string section = WideToUtf8(ResolveSectionName(kDshowSectionName).c_str());
    Log("DShow 输出脚：推流开始（%ux%u NV12，stride=%u，%u fps，段=%s）", m_width, m_height,
        m_stride, m_fps, section.c_str());
    return S_OK;
}

void VcamOutPin::StopStreaming() {
    StreamContext* ctx = m_stream;
    m_stream = nullptr;
    if (ctx == nullptr) return;

    // ① 先请求退出。所有等待（睡眠、帧源的等新帧、分配器的等待都被它包住）
    //    都会立刻醒来，所以正常路径上这一步就够了。
    SetEvent(ctx->hStop);
    DWORD waited = WaitForSingleObject(ctx->hThread, kStreamStopWaitMs);
    if (waited != WAIT_OBJECT_0) {
        // ② 还卡着 —— 最可能是卡在 `IMemAllocator::GetBuffer` 里（下游一直不还缓冲）。
        //    `Decommit` 是**唯一**一个公开的、能把卡在 GetBuffer 里的调用顶出来的手段
        //    （MSDN《IMemAllocator::Decommit》：「If another thread is blocked in a
        //    call to the GetBuffer method, Decommit unblocks it」）。
        Log("DShow 输出脚：等推流线程退出超时（%lu ms），调 Decommit 顶它一下",
            static_cast<unsigned long>(kStreamStopWaitMs));
        if (ctx->allocator != nullptr) {
            ctx->allocator->Decommit();
        }
        waited = WaitForSingleObject(ctx->hThread, kStreamStopWaitMs);
        if (waited != WAIT_OBJECT_0) {
            // ③ 还不走。**这里不再等，也不再想办法** —— 再等下去就是拿拆图去赌，
            //    而拆图卡死是「退出应用时要按任务管理器」那种问题。
            //    放手是安全的：线程只碰 `ctx`（它自己还持有一份引用），
            //    而 `ctx` 里的分配器、帧源、下游 pin 全是它自己的 ComPtr。
            //    代价只是这几百字节加上那个线程本身（下游一还缓冲它就会退出）。
            Log("DShow 输出脚：推流线程两次等待都没退出 —— **放弃等待**"
                "（它只持有自己那份状态，不会碰已经拆掉的对象；"
                "下游一旦还回缓冲它就会自己收尾退出）");
        }
    }

    // 放掉脚那一份引用。线程还活着的话，销毁由线程自己完成。
    if (ctx->Release()) {
        DestroyStreamContext(ctx);
    }
}

void VcamOutPin::StreamContext::ThreadProc() {
    // ★★ 时间戳的规矩：**0 基流时间**，步长 = 1/fps。★★
    //
    // 这和 MF 那侧**故意不同**（那边是 `MFGetSystemTime()` 的 QPC 绝对时间）。
    // 两边的约定本来就相反：MF 的 Frame Server 要绝对时间，而 DirectShow 的
    // 渲染器按「流时间」工作 —— 图的参考时钟在 `IMediaFilter::Run(tStart)` 那一刻
    // 起算，我们要做的就是让第一帧落在 0 上、之后每帧往前一格。
    //
    // 而「帧号」不是「被调用一次加一」，是**按真实流逝的时间算出来的**：
    //   index = (现在 - 本轮起点) / 帧时长
    // 两个理由：
    //   1) 只靠加一的话，每帧的误差（睡醒总比预定的晚一点）会一直累积，
    //      几分钟后就明显落后于真实时间 —— 而下游是拿着参考时钟在对齐的，
    //      落后到一定程度它会开始丢帧、然后画面对不上。
    //   2) 跟不上的时候（下游卡了一下）必须**跳格**而不是硬挤：
    //      硬挤等于把「已经过去的时间」重新塞回过去，下游只会更乱。
    // 注意调用顺序：先算 index 再等它到点，所以正常情况下每一格都会走到，
    // 步长正好是一格 —— 只有真的落后了才会出现「一次跳两格」。
    HRESULT hr = connectedPin->NewSegment(0, 0, 1.0);
    if (FAILED(hr)) {
        InterlockedExchange(&streamError, static_cast<LONG>(hr));
        Log("DShow 输出脚：NewSegment 失败 hr=0x%08lX —— 推流不起来",
            static_cast<unsigned long>(hr));
        return;
    }

    LONGLONG lastIndex = -1;
    UINT64 delivered = 0;
    UINT64 staleFrames = 0;
    UINT64 dropped = 0;
    UINT64 rejectedBySink = 0;
    bool firstSample = true;
    int loggedDrops = 0;
    bool bufferTooSmallLogged = false;

    for (;;) {
        if (WaitForSingleObject(hStop, 0) == WAIT_OBJECT_0) {
            Log("DShow 输出脚：推流线程收到停止信号，已交 %llu 帧"
                "（其中 %llu 帧是重复上一帧、丢 %llu 帧、下游拒收 %llu 帧）",
                delivered, staleFrames, dropped, rejectedBySink);
            break;
        }

        const LONGLONG elapsed = NowHns() - startHns;
        LONGLONG index = (frameDuration > 0) ? (elapsed / frameDuration) : 0;
        if (index < lastIndex + 1) {
            index = lastIndex + 1;
        }
        const LONGLONG due = index * frameDuration;
        if (elapsed < due) {
            // 等到这一格到点。用等事件而不是 `Sleep`：停止请求能立刻把它叫醒，
            // 于是「停」的延迟是毫秒级而不是最多一格（33 ms）。
            const DWORD ms = static_cast<DWORD>((due - elapsed + 9999) / 10000);
            if (WaitForSingleObject(hStop, (ms > 0) ? ms : 1) == WAIT_OBJECT_0) {
                Log("DShow 输出脚：推流线程收到停止信号，已交 %llu 帧"
                    "（其中 %llu 帧是重复上一帧、丢 %llu 帧、下游拒收 %llu 帧）",
                    delivered, staleFrames, dropped, rejectedBySink);
                break;
            }
            continue;   // 醒来之后重算一遍 —— 一格已经过去了
        }

        ComPtr<IMediaSample> sample;
        hr = allocator->GetBuffer(&sample, nullptr, nullptr, 0);
        if (FAILED(hr)) {
            if (WaitForSingleObject(hStop, 0) == WAIT_OBJECT_0) {
                // 正常：我们要停，Decommit 让 GetBuffer 立刻返回了。
                Log("DShow 输出脚：推流线程收到停止信号，已交 %llu 帧"
                    "（其中 %llu 帧是重复上一帧、丢 %llu 帧、下游拒收 %llu 帧）",
                    delivered, staleFrames, dropped, rejectedBySink);
            } else {
                // 不是我们要停，下游却一个缓冲都不给 —— 这是真的坏了，别空转。
                InterlockedExchange(&streamError, static_cast<LONG>(hr));
                Log("DShow 输出脚：GetBuffer 失败 hr=0x%08lX（已经交了 %llu 帧）—— 推流线程退出",
                    static_cast<unsigned long>(hr), delivered);
            }
            break;
        }

        BYTE* pData = nullptr;
        sample->GetPointer(&pData);
        const LONG capacity = sample->GetSize();
        const UINT32 need = Nv12FrameBytes(stride, height);
        if (pData == nullptr || capacity < static_cast<LONG>(need)) {
            // ★ **绝不能往一个装不下一帧的缓冲里写。** 那是一次堆越界，
            //   而症状会是下游进程里莫名其妙的崩溃（离这里十万八千里）。
            InterlockedExchange(&streamError, static_cast<LONG>(E_UNEXPECTED));
            if (!bufferTooSmallLogged) {
                Log("DShow 输出脚：拿到的缓冲装不下一帧（容量 %ld，需要 %u）—— 推流线程退出",
                    capacity, need);
                bufferTooSmallLogged = true;
            }
            break;   // 样本由 `sample` 那一份引用归还，理由见下面那一段长注释
        }

        FrameRequest req;
        req.dst = pData;
        req.dstCapacity = static_cast<UINT32>(capacity);
        req.dstStride = stride;
        req.width = width;
        req.height = height;

        LONGLONG ptsUs = 0;
        UINT64 frameIndex = 0;
        bool isNew = false;
        hr = frameSource->GetFrame(req, &ptsUs, &frameIndex, &isNew);
        if (FAILED(hr)) {
            // 同上：样本由 `sample` 归还，这里不碰。
            if (hr == VCM_E_SHUTDOWN) {
                Log("DShow 输出脚：帧源已经关了，推流线程退出（已交 %llu 帧）", delivered);
            } else {
                InterlockedExchange(&streamError, static_cast<LONG>(hr));
                Log("DShow 输出脚：取帧失败 hr=0x%08lX —— 推流线程退出（已交 %llu 帧）",
                    static_cast<unsigned long>(hr), delivered);
            }
            break;
        }
        if (!isNew) {
            ++staleFrames;
        }

        // 非 const 是 `IMediaSample::SetTime` 的签名要的（`REFERENCE_TIME*`，
        // 不是 `const REFERENCE_TIME*`）—— 它其实不会改这两个值。整个 DirectShow
        // 里这一类「明明只读却写成裸指针」的签名很多，别去纠结。
        REFERENCE_TIME startTime = static_cast<REFERENCE_TIME>(index * frameDuration);
        REFERENCE_TIME endTime = startTime + frameDuration;
        sample->SetTime(&startTime, &endTime);
        sample->SetSyncPoint(TRUE);
        sample->SetActualDataLength(static_cast<LONG>(need));
        // 第一帧，以及**跳格之后**的那一帧，都要打上不连续标记：
        // 下游（尤其是有自己的时间映射的渲染器）靠它知道「时间轴在这里没有连上」。
        // 漏打不会有崩溃，但会让画面在跳格之后持续卡一小段。
        if (firstSample || index > lastIndex + 1) {
            sample->SetDiscontinuity(TRUE);
            firstSample = false;
        }

        if (index > lastIndex + 1 && lastIndex >= 0) {
            const UINT64 jumped = static_cast<UINT64>(index - lastIndex - 1);
            dropped += jumped;
            // 每一次丢帧都打日志会把日志冲垮（下游卡一秒就是 30 行），
            // 所以前 20 次逐条记，之后只在退出时的汇总里体现。
            if (loggedDrops < 20) {
                Log("DShow 输出脚：时间轴跳了 %llu 格（第 %lld 帧，已交 %llu 帧）"
                    "—— 下游没跟上，这几帧被丢掉",
                    jumped, index, delivered);
                ++loggedDrops;
            }
        }

        const HRESULT receiveHr = inputPin->Receive(sample.Get());
        // ★★ 交出去之后**必须**还给分配器，而且**只能还一次**。★★
        //
        // 还的办法有两个：`IMemAllocator::ReleaseBuffer(sample)`，或者把样本的
        // 引用计数放掉（`sample->Release()`）—— 计数归零时样本自己会回到池子里。
        // 这两个是**同一个动作的两种写法**，做两次就是把同一个样本还了两遍：
        // 池子里于是有两条指向同一个样本的记录，分配器析构时 `delete` 它两遍。
        //
        // 症状极其隐蔽，值得记下来：**推流期间一切正常**（画面、时间戳、缓冲复用
        // 都对，堆检查也查不出问题 —— 那两次「归还」只是往池子的链表里塞了两次，
        // 还没碰堆），**直到图拆掉、分配器被销毁的那一刻整个进程 0xC0000374
        // (STATUS_HEAP_CORRUPTION) 当场死掉**。而 `__fastfail` 不走 SEH，连
        // dump 都拿不到，只能靠二分。第一版就是既 `ReleaseBuffer` 又放引用。
        //
        // 这里选「放引用」这一种：`GetBuffer` 给的样本引用计数是 1，而这一份
        // 就是我们的。谁最后放掉谁归还 —— 下游要是自己 `AddRef` 留着样本
        // （真渲染器就会），那它拿到手就是一帧完整的缓冲，池子要等它用完才收回，
        // 这也是对的。而 `sample` 这个 `ComPtr` 在循环体末尾出作用域，退出路径
        // （容量不够、取帧失败、Receive 失败、停止信号）**全都**会走到它，
        // 不用每条路径各写一遍。
        sample.Reset();

        lastIndex = index;
        ++delivered;
        InterlockedExchange64(&deliveredFrames, static_cast<LONG64>(delivered));

        if (receiveHr == S_FALSE) {
            // S_FALSE 是**正常**的：下游说「这一帧我丢了」（它自己的调度决定的，
            // 比如它还在渲染上一帧）。这不是错误，继续发。
            ++rejectedBySink;
        } else if (FAILED(receiveHr)) {
            InterlockedExchange(&streamError, static_cast<LONG>(receiveHr));
            Log("DShow 输出脚：下游 Receive 失败 hr=0x%08lX —— 推流线程退出（已交 %llu 帧）",
                static_cast<unsigned long>(receiveHr), delivered);
            break;
        }
    }

    InterlockedExchange64(&deliveredFrames, static_cast<LONG64>(delivered));
    // 收尾：帧源的手柄、事件在这里关。放在线程里而不是 `Inactive()` 里，
    // 是因为线程可能比脚活得久（见 `StreamContext` 的注释）—— 谁最后走谁收。
    if (frameSource != nullptr) {
        frameSource->Shutdown();
    }
}

}  // namespace vcam
