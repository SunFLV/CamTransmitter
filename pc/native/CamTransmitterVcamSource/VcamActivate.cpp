#include "VcamActivate.h"

#include "GuidUtil.h"
#include "Guids.h"
#include "InterfaceName.h"
#include "Log.h"
#include "VcamSource.h"

namespace vcam {

namespace {

/// 这个源在设备列表里显示的名字。
///
/// 和 `vcamctl start` 传给 `MFCreateVirtualCamera` 的 friendlyName 是**同一个字面量**
/// （`CamTransmitter`）。两处应当一致：一处决定用户在下拉框里看到什么，
/// 另一处是设备身份的一部分，对不上的症状是「列表里的名字和实际打开的不是一个东西」，
/// 排查时非常费解。
const wchar_t kFriendlyName[] = L"CamTransmitter";

/// `__uuidof(IMFMediaSource)` 那一族的 IID。
bool IsMediaSourceIid(REFIID riid) {
    return riid == __uuidof(IMFMediaSource) || riid == __uuidof(IMFMediaSourceEx) ||
           riid == __uuidof(IMFMediaEventGenerator) || riid == __uuidof(IMFGetService);
}

/// 打日志用：认识的给名字，不认识的给 GUID 文本。
/// **不认识的绝不返回空串** —— 日志里少一段的原因应当永远只是「没写日志」，
/// 而不是「写了但那段是空的」。
std::string NameOrGuid(REFIID riid) {
    const char* known = InterfaceName(riid);
    if (known != nullptr) return known;
    char text[40] = {};
    GuidToString(riid, text);
    return text;
}

}  // namespace

// ---------------------------------------------------------------------------
// 创建
// ---------------------------------------------------------------------------

HRESULT VcamActivate::Create(VcamActivate** ppActivate) {
    if (ppActivate == nullptr) return E_POINTER;
    *ppActivate = nullptr;

    ComPtr<VcamActivate> activate(new (std::nothrow) VcamActivate());
    VCM_RETURN_HR_IF_NULL(activate.Get(), E_OUTOFMEMORY);

    // 属性仓库在这里一次性建好，**不惰性**：下面 31 个转发函数都假定 m_attrs 非空，
    // 惰性的话每个都得补一次空指针检查，而那种检查漏一个就是一次崩溃 ——
    // 用一个「不可能为空」的成员换掉 31 处重复判断是划算的。
    VCM_RETURN_IF_FAILED(MFCreateAttributes(&activate->m_store, 8));

    // ---- 设备身份 ----
    //
    // ★ 这几个键不是可选的装饰：MF 的设备激活模型里，**激活器就是设备的身份证**。
    //   消费方（Frame Server、相机 App、`MFEnumDeviceSources`）先在这上面读
    //   「这是什么类型的设备」「叫什么名字」，再决定要不要激活它。
    //
    //   `MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE` 尤其关键：它回答的是
    //   「这是不是一个视频采集设备」。缺了它，`IMFVirtualCamera::Start` 会以
    //   `MF_E_ATTRIBUTENOTFOUND` (0xC00D36E6) 失败 —— 实测就是这么失败的，
    //   而那个错误码本身完全不说缺的是哪个键（这就是 LoggingAttributes 存在的理由）。
    VCM_RETURN_IF_FAILED(activate->m_store->SetGUID(
        MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID));
    VCM_RETURN_IF_FAILED(activate->m_store->SetGUID(
        MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_CATEGORY, CATEGORY_VideoCamera));
    VCM_RETURN_IF_FAILED(
        activate->m_store->SetString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, kFriendlyName));

    // ---- 虚拟摄像头的能力探针 ----
    //
    // ★ 这是实测里最关键的一个键。Frame Server 建好激活器之后**第一件事**就是
    //   读它（而且连读两次），读不到就返回 MF_E_ATTRIBUTENOTFOUND ——
    //   而 `IMFVirtualCamera::Start` 最终返回的正是那个错误码。
    //
    //   语义：这个摄像头会不会「附带」一路真实摄像头（典型例子：虚拟摄像头把物理
    //   摄像头的画面转出去，于是物理那路就是它的 associated source）。
    //   我们是合成源，什么都不附带，所以明确回答 FALSE ——
    //   **重点是「回答没有」而不是「不回答」**：读不到时 MF 返回的是
    //   MF_E_ATTRIBUTENOTFOUND，它不当成默认值。
    VCM_RETURN_IF_FAILED(activate->m_store->SetUINT32(
        MF_VIRTUALCAMERA_PROVIDE_ASSOCIATED_CAMERA_SOURCES, FALSE));

    VCM_RETURN_IF_FAILED(
        LoggingAttributes::Create(activate->m_store.Get(), "activate", &activate->m_attrs));

    *ppActivate = activate.Detach();
    return S_OK;
}

// ---------------------------------------------------------------------------
// IUnknown
// ---------------------------------------------------------------------------

STDMETHODIMP VcamActivate::QueryInterface(REFIID riid, void** ppv) {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFAttributes) ||
        riid == __uuidof(IMFActivate)) {
        *ppv = static_cast<IMFActivate*>(this);
    } else if (IsMediaSourceIid(riid)) {
        // 也放行直接 QI 媒体源接口。**这条冗余是有意的**：走 ActivateObject 是
        // 文档描述的那条路，但 MF 里确实存在「把 CLSID 建出来的对象直接 QI 成
        // IMFMediaSource」的路径（`MFEnumDeviceSources` 之后那一套就是这样）。
        // 两条路通向同一个 m_source，代价是十行，省掉的是一整类
        // 「枚举得到、一打开就失败」。
        VCM_RETURN_IF_FAILED(EnsureSource());
        return m_source->QueryInterface(riid, ppv);
    } else {
        // ★ 这一行是后续所有「还缺哪个接口」问题的唯一答案来源。
        //   永远带上 GUID：名字表可能不全，GUID 永远是准的。
        char guidText[40] = {};
        GuidToString(riid, guidText);
        Log("VcamActivate::QueryInterface 不支持的接口 %s (%s) -> E_NOINTERFACE",
            NameOrGuid(riid).c_str(), guidText);
        return E_NOINTERFACE;
    }

    AddRef();
    return S_OK;
}

STDMETHODIMP_(ULONG) VcamActivate::AddRef() {
    return static_cast<ULONG>(InterlockedIncrement(&m_refCount));
}

STDMETHODIMP_(ULONG) VcamActivate::Release() {
    const ULONG count = static_cast<ULONG>(InterlockedDecrement(&m_refCount));
    if (count == 0) delete this;
    return count;
}

// ---------------------------------------------------------------------------
// IMFActivate
// ---------------------------------------------------------------------------

STDMETHODIMP VcamActivate::ActivateObject(REFIID riid, void** ppv) {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;

    VCM_RETURN_IF_FAILED(CheckShutdown());
    VCM_RETURN_IF_FAILED(EnsureSource());

    // ★ 走到这一行，计划里的风险 2 就算彻底结了：Frame Server 确实是把
    //   激活器换成媒体源，而不是直接 QI 我们。
    const HRESULT hr = m_source->QueryInterface(riid, ppv);
    Log("VcamActivate::ActivateObject(%s) -> hr=0x%08lX", NameOrGuid(riid).c_str(),
        (unsigned long)hr);
    return hr;
}

STDMETHODIMP VcamActivate::ShutdownObject() {
    // 幂等：管线重复调用是常态，第二次不该报错。
    if (m_shutdown) return S_OK;
    m_shutdown = true;

    // DetachObject 之后媒体源的所有权**已经交出去了**，这里绝不能再 Shutdown 它 ——
    // 那等于把别人正用着的东西从底下抽走。这条正是 IMFActivate 文档里
    // DetachObject 存在的全部理由，也是它和 ShutdownObject 的唯一区别。
    if (!m_detached && m_source != nullptr) {
        m_source->Shutdown();
    }
    m_source.Reset();

    Log("VcamActivate::ShutdownObject 完成（detached=%d）", m_detached ? 1 : 0);
    return S_OK;
}

STDMETHODIMP VcamActivate::DetachObject() {
    // 只放引用，不 Shutdown —— 对象活下来，由调用方负责。
    m_detached = true;
    m_source.Reset();

    Log("VcamActivate::DetachObject：媒体源所有权已交出，之后的 ShutdownObject 不再动它");
    return S_OK;
}

// ---------------------------------------------------------------------------
// 内部
// ---------------------------------------------------------------------------

HRESULT VcamActivate::EnsureSource() {
    VCM_RETURN_IF_FAILED(CheckShutdown());
    if (m_source != nullptr) return S_OK;

    ComPtr<VcamSource> source;
    VCM_RETURN_IF_FAILED(VcamSource::Create(&source));

    // 用 Attach/Detach 而不是 ComPtr 的跨类型赋值：后者依赖 WRL 那个
    // 「U 派生自 T」的转换构造，行为对但对读的人不显眼，而这里只是想要一个薄的
    // 接口视图。
    //
    // **刻意不把 m_attrs 里的属性拷进媒体源**：媒体源在自己的 Initialize 里
    // 已经设好了它需要的那些，而「激活器上的属性要不要跟着过去」在没有证据之前
    // 只是猜测 —— 真需要的话，日志会先告诉我们 Frame Server 读了哪个键。
    m_source.Attach(source.Detach());

    Log("VcamActivate::EnsureSource: 媒体源已建出（第一次被激活）");
    return S_OK;
}

HRESULT VcamActivate::CheckShutdown() const {
    return m_shutdown ? MF_E_SHUTDOWN : S_OK;
}

}  // namespace vcam
