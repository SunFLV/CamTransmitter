#include "Enumerators.h"

#include "ClassFactory.h"
#include "MediaTypeUtils.h"

namespace vcam {

// ===========================================================================
// PinEnumerator
// ===========================================================================

// ★ 这两个也动 `g_cDllRefs`，理由见 ClassFactory.h 里那段「为什么 DShow 这侧
//   每个对象都算」。枚举器被应用单独握着（它 AddRef 了里面的 pin，但并不因此
//   让 pin 把滤镜、把我们这个模块一起拴住），所以它必须自己把模块钉住 ——
//   否则「应用拿了 IEnumPins、把滤镜放了、再去调 Next」就是在一张卸掉的虚表上跳。
PinEnumerator::PinEnumerator() {
    InterlockedIncrement(&g_cDllRefs);
}

HRESULT PinEnumerator::Create(IPin* const* ppins, ULONG count, PinEnumerator** ppEnum) {
    VCM_RETURN_HR_IF_NULL(ppEnum, E_POINTER);
    *ppEnum = nullptr;
    if (ppins == nullptr && count != 0) return E_POINTER;

    // ★ 两步写法（`Attach`）—— 见 DshowCommon.h 顶上那段。
    ComPtr<PinEnumerator> enumerator;
    enumerator.Attach(new (std::nothrow) PinEnumerator());
    VCM_RETURN_HR_IF_NULL(enumerator.Get(), E_OUTOFMEMORY);

    if (count != 0) {
        enumerator->m_ppins = new (std::nothrow) IPin*[count];
        VCM_RETURN_HR_IF_NULL(enumerator->m_ppins, E_OUTOFMEMORY);
        for (ULONG i = 0; i < count; ++i) {
            enumerator->m_ppins[i] = ppins[i];
            if (enumerator->m_ppins[i] != nullptr) {
                enumerator->m_ppins[i]->AddRef();
            }
        }
        enumerator->m_count = count;
    }

    *ppEnum = enumerator.Detach();
    return S_OK;
}

PinEnumerator::~PinEnumerator() {
    if (m_ppins != nullptr) {
        for (ULONG i = 0; i < m_count; ++i) {
            if (m_ppins[i] != nullptr) {
                m_ppins[i]->Release();
            }
        }
        delete[] m_ppins;
    }
    InterlockedDecrement(&g_cDllRefs);
}

STDMETHODIMP PinEnumerator::QueryInterface(REFIID riid, void** ppv) {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(IEnumPins)) {
        *ppv = static_cast<IEnumPins*>(this);
    } else {
        return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
}

STDMETHODIMP_(ULONG) PinEnumerator::AddRef() {
    return static_cast<ULONG>(InterlockedIncrement(&m_refCount));
}

STDMETHODIMP_(ULONG) PinEnumerator::Release() {
    const ULONG count = static_cast<ULONG>(InterlockedDecrement(&m_refCount));
    if (count == 0) delete this;
    return count;
}

ULONG PinEnumerator::Next(ULONG cPins, IPin** ppPins) {
    ULONG fetched = 0;
    while (fetched < cPins && m_index < m_count) {
        IPin* pin = m_ppins[m_index];
        ppPins[fetched] = pin;   // 交给调用方的那份引用就是快照里那一份
        if (pin != nullptr) {
            pin->AddRef();
        }
        ++fetched;
        ++m_index;
    }
    return fetched;
}

STDMETHODIMP PinEnumerator::Next(ULONG cPins, IPin** ppPins, ULONG* pcFetched) {
    if (ppPins == nullptr) return E_POINTER;
    // 约定：只要这次可能取多于一个，`pcFetched` 就必须非空 ——
    // 否则调用方没法知道拿到几个（返回值的 S_FALSE 只说「不够」，不说「几个」）。
    if (cPins != 1 && pcFetched == nullptr) return E_INVALIDARG;

    const ULONG fetched = Next(cPins, ppPins);
    if (pcFetched != nullptr) {
        *pcFetched = fetched;
    }
    return (fetched == cPins) ? S_OK : S_FALSE;
}

STDMETHODIMP PinEnumerator::Skip(ULONG cPins) {
    ULONG skipped = 0;
    while (skipped < cPins && m_index < m_count) {
        ++m_index;
        ++skipped;
    }
    return (skipped == cPins) ? S_OK : S_FALSE;
}

STDMETHODIMP PinEnumerator::Reset() {
    m_index = 0;
    return S_OK;
}

STDMETHODIMP PinEnumerator::Clone(IEnumPins** ppEnum) {
    VCM_RETURN_HR_IF_NULL(ppEnum, E_POINTER);
    *ppEnum = nullptr;

    ComPtr<PinEnumerator> clone;
    // 同一份快照 —— 数组里每个 pin 会被 Create 再 AddRef 一次，两份枚举器各自
    // 持一份引用，所以先 Release 掉哪一份都不会让 pin 消失。
    VCM_RETURN_IF_FAILED(PinEnumerator::Create(m_ppins, m_count, &clone));
    // 位置也要一样。MSDN：Clone 返回的是「同一个位置」的副本，
    // 而不是重置过的——有应用靠这个「克隆一份、从当前位置继续枚举」。
    clone->m_index = m_index;
    *ppEnum = clone.Detach();
    return S_OK;
}

// ===========================================================================
// MediaTypeEnumerator
// ===========================================================================

MediaTypeEnumerator::MediaTypeEnumerator() {
    InterlockedIncrement(&g_cDllRefs);
}

HRESULT MediaTypeEnumerator::Create(const AM_MEDIA_TYPE* const* ppTypes, ULONG count,
                                    MediaTypeEnumerator** ppEnum) {
    VCM_RETURN_HR_IF_NULL(ppEnum, E_POINTER);
    *ppEnum = nullptr;
    if (ppTypes == nullptr && count != 0) return E_POINTER;

    // ★ 两步写法（`Attach`）—— 见 DshowCommon.h 顶上那段。
    ComPtr<MediaTypeEnumerator> enumerator;
    enumerator.Attach(new (std::nothrow) MediaTypeEnumerator());
    VCM_RETURN_HR_IF_NULL(enumerator.Get(), E_OUTOFMEMORY);

    if (count != 0) {
        enumerator->m_ptypes = new (std::nothrow) AM_MEDIA_TYPE*[count]();
        VCM_RETURN_HR_IF_NULL(enumerator->m_ptypes, E_OUTOFMEMORY);
        for (ULONG i = 0; i < count; ++i) {
            auto* copy = static_cast<AM_MEDIA_TYPE*>(CoTaskMemAlloc(sizeof(AM_MEDIA_TYPE)));
            VCM_RETURN_HR_IF_NULL(copy, E_OUTOFMEMORY);
            *copy = AM_MEDIA_TYPE{};
            const HRESULT hr = CopyMediaType(copy, ppTypes[i]);
            if (FAILED(hr)) {
                CoTaskMemFree(copy);
                return hr;
            }
            enumerator->m_ptypes[i] = copy;
            // m_count 边填边涨：失败提前返回时，析构函数才知道该释放前几个。
            ++enumerator->m_count;
        }
    }

    *ppEnum = enumerator.Detach();
    return S_OK;
}

MediaTypeEnumerator::~MediaTypeEnumerator() {
    if (m_ptypes != nullptr) {
        for (ULONG i = 0; i < m_count; ++i) {
            DeleteMediaType(m_ptypes[i]);
        }
        delete[] m_ptypes;
    }
    InterlockedDecrement(&g_cDllRefs);
}

STDMETHODIMP MediaTypeEnumerator::QueryInterface(REFIID riid, void** ppv) {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(IEnumMediaTypes)) {
        *ppv = static_cast<IEnumMediaTypes*>(this);
    } else {
        return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
}

STDMETHODIMP_(ULONG) MediaTypeEnumerator::AddRef() {
    return static_cast<ULONG>(InterlockedIncrement(&m_refCount));
}

STDMETHODIMP_(ULONG) MediaTypeEnumerator::Release() {
    const ULONG count = static_cast<ULONG>(InterlockedDecrement(&m_refCount));
    if (count == 0) delete this;
    return count;
}

HRESULT MediaTypeEnumerator::NextItems(ULONG cMediaTypes, AM_MEDIA_TYPE** ppMediaTypes,
                                       ULONG* pcFetched) {
    ULONG fetched = 0;
    while (fetched < cMediaTypes && m_index < m_count) {
        auto* handed = static_cast<AM_MEDIA_TYPE*>(CoTaskMemAlloc(sizeof(AM_MEDIA_TYPE)));
        if (handed == nullptr) {
            *pcFetched = 0;
            return E_OUTOFMEMORY;
        }
        *handed = AM_MEDIA_TYPE{};
        const HRESULT hr = CopyMediaType(handed, m_ptypes[m_index]);
        if (FAILED(hr)) {
            CoTaskMemFree(handed);
            *pcFetched = 0;
            return hr;
        }
        ppMediaTypes[fetched] = handed;
        ++fetched;
        ++m_index;
    }
    *pcFetched = fetched;
    return S_OK;
}

STDMETHODIMP MediaTypeEnumerator::Next(ULONG cMediaTypes, AM_MEDIA_TYPE** ppMediaTypes,
                                       ULONG* pcFetched) {
    if (ppMediaTypes == nullptr) return E_POINTER;
    if (cMediaTypes != 1 && pcFetched == nullptr) return E_INVALIDARG;
    if (pcFetched != nullptr) {
        *pcFetched = 0;
    }

    // ★ 数组先清零。这一步是给**失败路径**用的：`NextItems` 交到一半失败时
    //   直接返回、不回收，因为按接口约定，调用方看到失败的 HRESULT 之后
    //   **不清理由它接手的份数**（`*pcFetched` 是 0），它没法回收已经交出去的那几个。
    //   所以在返回前我们自己收 —— 见下面。清过零之后，下面那段回收不会误删垃圾值。
    for (ULONG i = 0; i < cMediaTypes; ++i) {
        ppMediaTypes[i] = nullptr;
    }

    ULONG fetched = 0;
    const HRESULT hr = NextItems(cMediaTypes, ppMediaTypes, &fetched);
    if (FAILED(hr)) {
        for (ULONG i = 0; i < cMediaTypes; ++i) {
            if (ppMediaTypes[i] != nullptr) {
                DeleteMediaType(ppMediaTypes[i]);
                ppMediaTypes[i] = nullptr;
            }
        }
        return hr;
    }

    if (pcFetched != nullptr) {
        *pcFetched = fetched;
    }
    // 不够就是 S_FALSE（「没有了」），不是失败 —— 应用靠这个正常结束枚举。
    return (fetched == cMediaTypes) ? S_OK : S_FALSE;
}

STDMETHODIMP MediaTypeEnumerator::Skip(ULONG cMediaTypes) {
    ULONG skipped = 0;
    while (skipped < cMediaTypes && m_index < m_count) {
        ++m_index;
        ++skipped;
    }
    return (skipped == cMediaTypes) ? S_OK : S_FALSE;
}

STDMETHODIMP MediaTypeEnumerator::Reset() {
    m_index = 0;
    return S_OK;
}

STDMETHODIMP MediaTypeEnumerator::Clone(IEnumMediaTypes** ppEnum) {
    VCM_RETURN_HR_IF_NULL(ppEnum, E_POINTER);
    *ppEnum = nullptr;

    ComPtr<MediaTypeEnumerator> clone;
    VCM_RETURN_IF_FAILED(
        MediaTypeEnumerator::Create(m_ptypes, m_count, &clone));
    clone->m_index = m_index;
    *ppEnum = clone.Detach();
    return S_OK;
}

}  // namespace vcam
