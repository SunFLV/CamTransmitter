#include "LoggingAttributes.h"

namespace vcam {

HRESULT LoggingAttributes::Create(IMFAttributes* inner, const char* owner,
                                  LoggingAttributes** ppAttributes) {
    if (inner == nullptr || ppAttributes == nullptr) return E_POINTER;
    *ppAttributes = nullptr;

    ComPtr<LoggingAttributes> attrs(new (std::nothrow) LoggingAttributes());
    VCM_RETURN_HR_IF_NULL(attrs.Get(), E_OUTOFMEMORY);

    attrs->m_attrs = inner;  // ComPtr 的赋值会 AddRef，内层仓库因此活过我们
    attrs->m_owner = owner;
    *ppAttributes = attrs.Detach();
    return S_OK;
}

STDMETHODIMP LoggingAttributes::QueryInterface(REFIID riid, void** ppv) {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;

    // 只认这两个。这是个纯粹的内部壳子，装作支持别的接口只会把「谁实现了什么」
    // 这件事搅浑 —— 而那张图正是排查时要看的东西。
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFAttributes)) {
        *ppv = static_cast<IMFAttributes*>(this);
    } else {
        return E_NOINTERFACE;
    }

    AddRef();
    return S_OK;
}

STDMETHODIMP_(ULONG) LoggingAttributes::AddRef() {
    return static_cast<ULONG>(InterlockedIncrement(&m_refCount));
}

STDMETHODIMP_(ULONG) LoggingAttributes::Release() {
    const ULONG count = static_cast<ULONG>(InterlockedDecrement(&m_refCount));
    if (count == 0) delete this;
    return count;
}

}  // namespace vcam
