#include "ClassFactory.h"

#include "Guids.h"
#include "Log.h"
#include "VcamActivate.h"

namespace vcam {

HRESULT ClassFactory::CreateInstance(REFCLSID clsid, REFIID riid, void** ppv) {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;

    if (clsid != CLSID_CamTransmitterVcamSource) return CLASS_E_CLASSNOTAVAILABLE;

    ComPtr<ClassFactory> factory(new (std::nothrow) ClassFactory());
    VCM_RETURN_HR_IF_NULL(factory.Get(), E_OUTOFMEMORY);

    return factory->QueryInterface(riid, ppv);
}

ClassFactory::ClassFactory() {
    // 工厂活着的时候 DLL 不能被卸 —— 否则 DllCanUnloadNow 会在一张
    // 仍然有效的虚表上把模块卸掉。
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

    // 聚合不支持。媒体源没有聚合的理由。
    if (pUnkOuter != nullptr) return CLASS_E_NOAGGREGATION;

    // ★ 造的是**激活器**，不是媒体源。Frame Server 拿到 CLSID 建出对象之后要的是
    //   IMFActivate（实测，见 VcamActivate.h 的类注释），媒体源要等它调
    //   ActivateObject 才被建出来。
    ComPtr<VcamActivate> activate;
    VCM_RETURN_IF_FAILED(VcamActivate::Create(&activate));

    // VcamActivate::QueryInterface 会把每个认不出来的 IID 打到日志里 —— 那是
    // 计划里风险 2 的唯一答案来源，也是「还缺哪个接口」的唯一答案来源。
    const HRESULT hr = activate->QueryInterface(riid, ppv);
    if (FAILED(hr)) {
        Log("ClassFactory::CreateInstance: QI 失败 hr=0x%08lX", (unsigned long)hr);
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
