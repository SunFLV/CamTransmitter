#pragma once

#include "Common.h"

namespace vcam {

/// DLL 里活着的 COM 对象数。`DllCanUnloadNow` 靠它决定能不能卸。
///
/// 定义在 dllmain.cpp 里，这里是外部声明 —— 放进头文件是为了让 ClassFactory
/// 和 VcamSource 都能加，而不必各自去 extern 一遍。
extern LONG g_cDllRefs;

/// `IClassFactory`。Frame Server 拿 `CLSID_CamTransmitterVcamSource` 来
/// `CoCreateInstance`，走的就是这里，然后立刻 QI 成 `IMFMediaSource`。
///
/// 这个类是**无状态**的 —— 不用单例缓存，因为 Frame Server 会同时开好几个
/// 进程（计划里说了至少 4 个），每个进程各拿各的。
class ClassFactory : public IClassFactory {
public:
    static HRESULT CreateInstance(REFCLSID clsid, REFIID riid, void** ppv);

    ClassFactory();

    // ---- IUnknown ----
    STDMETHOD(QueryInterface)(REFIID riid, void** ppv) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;

    // ---- IClassFactory ----
    STDMETHOD(CreateInstance)(IUnknown* pUnkOuter, REFIID riid, void** ppv) override;
    STDMETHOD(LockServer)(BOOL bLock) override;

private:
    ~ClassFactory();

    long m_refCount = 1;
};

}  // namespace vcam
