#include "ClassFactory.h"

#include "Guids.h"
#include "Log.h"
#include "VcamFilter.h"

namespace vcam {

HRESULT ClassFactory::Create(REFCLSID clsid, REFIID riid, void** ppv) {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;

    // 有别的 CLSID 找到这个 DLL 头上时**必须**回 CLASS_E_CLASSNOTAVAILABLE，
    // 而不是「随便造一个」：`CoCreateInstance` 的调用方靠这个错误值判断
    // 「这个模块里没有我要的东西」，然后去别处找。回错了会让它以为找到了。
    if (clsid != CLSID_CamTransmitterVcamDshow) return CLASS_E_CLASSNOTAVAILABLE;

    // ★ 两步写法（`Attach`），**不是** `ComPtr<ClassFactory> f(new ClassFactory())`
    //   —— 后者会多漏一份引用。理由见 DshowCommon.h 顶上那段。
    ComPtr<ClassFactory> factory;
    factory.Attach(new (std::nothrow) ClassFactory());
    VCM_RETURN_HR_IF_NULL(factory.Get(), E_OUTOFMEMORY);

    return factory->QueryInterface(riid, ppv);
}

ClassFactory::ClassFactory() {
    // 工厂活着的时候 DLL 不能被卸 —— 否则 DllCanUnloadNow 会在一张仍然有效的
    // 虚表上把模块卸掉。
    InterlockedIncrement(&g_cDllRefs);
}

ClassFactory::~ClassFactory() {
    InterlockedDecrement(&g_cDllRefs);
}

STDMETHODIMP ClassFactory::QueryInterface(REFIID riid, void** ppv) {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(IClassFactory)) {
        *ppv = static_cast<IClassFactory*>(this);
    } else {
        return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
}

STDMETHODIMP_(ULONG) ClassFactory::AddRef() {
    return static_cast<ULONG>(InterlockedIncrement(&m_refCount));
}

STDMETHODIMP_(ULONG) ClassFactory::Release() {
    const ULONG count = static_cast<ULONG>(InterlockedDecrement(&m_refCount));
    if (count == 0) delete this;
    return count;
}

STDMETHODIMP ClassFactory::CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppv) {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;

    // 聚合不支持。滤镜没有聚合的理由，而且我们内部三个接口各自带一份引用计数
    // （见 VcamOutPin 的类注释），被聚合时那套计数就不再是「整对象的引用数」
    // 了 —— 与其半支持，不如明确不支持。
    if (pUnkOuter != nullptr) return CLASS_E_NOAGGREGATION;

    ComPtr<VcamFilter> filter;
    VCM_RETURN_IF_FAILED(VcamFilter::Create(&filter));

    // ★ 造的是**滤镜**（`IBaseFilter`），不是 MF 那侧的 `IMFActivate`。
    //   两边是两种完全不同的 COM 对象、不同的宿主，共用一个 CLSID 会让
    //   `CoCreateInstance` 只能靠猜 —— 这就是 Guids.h 里为什么要两个 CLSID。
    const HRESULT hr = filter->QueryInterface(riid, ppv);
    if (FAILED(hr)) {
        // 应用要的接口我们没实现。这一行是排查「设备能被枚举、但一连就失败」
        // 的第一手材料（滤镜的 QI 失败会记在 VcamFilter::QueryInterface 里，
        // 这里补记的是「从工厂这条路失败」这个上下文）。
        Log("ClassFactory::CreateInstance: QI 失败 hr=0x%08lX", static_cast<unsigned long>(hr));
    }
    return hr;
}

STDMETHODIMP ClassFactory::LockServer(BOOL bLock) {
    if (bLock) {
        InterlockedIncrement(&g_cDllRefs);
    } else {
        InterlockedDecrement(&g_cDllRefs);
    }
    return S_OK;
}

}  // namespace vcam
