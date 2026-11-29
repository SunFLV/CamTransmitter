#pragma once

#include "DshowCommon.h"

namespace vcam {

/// DLL 里活着的 COM 对象数。`DllCanUnloadNow` 靠它决定能不能卸。
/// 定义在 dllmain.cpp 里。
///
/// ★★ **DirectShow 这一侧是「每一个交出去的对象都算」，MF 那一侧只算了工厂。** ★★
///
/// 这不是抄漏了，是两边宿主的生命周期规则不同：
///   * MF 那侧跑在 Frame Server 里，那个进程从头到尾握着它创建的对象，
///     工厂在、模块就在；少算几个也没有能观察到的影响。
///   * 这一侧跑在**消费进程**里（Chrome、OBS……），那些进程随时可能把
///     手里的东西全放掉，而放掉的顺序不由我们决定。任何一个还能被调用的对象
///     都必须自己把模块钉住 —— 否则「应用拿了 IEnumPins、把滤镜放了，然后调 Next」
///     就是在已经卸掉的映像上跳虚表，崩的是别人的进程。
///
/// 所以这里的规矩是：**凡是本 DLL 用 `new` 造出来交给 COM 的对象，
/// 构造/析构时都必须动一次 `g_cDllRefs`。** 新加一个 COM 类时漏掉这一条，
/// 症状是偶发崩溃而不是立刻报错，所以这条规矩写在最显眼的地方。
///
/// ★ 同一条规矩还有**一个不交给 COM 的读者**：`VcamOutPin::StreamContext`。
///   它一辈子没跟 COM 打过交道，但推流线程在它上面执行本 DLL 的代码 ——
///   「谁的代码还在跑」和「谁还拿着对象」问的是同一个问题。
///   新加这类「自己起线程、线程跑本模块代码」的对象时，照它办。
extern LONG g_cDllRefs;

/// `IClassFactory`。应用拿 `CLSID_CamTransmitterVcamDshow` 去
/// `CoCreateInstance` 时走的就是这里，然后立刻 QI 成 `IBaseFilter`
/// （或 `IPersist` / `IMediaFilter`）。
///
/// 这个类**无状态**，不需要单例缓存：同一个进程里可能同时开好几个图
/// （Chrome 一边预览一边录制），每个图各拿各的滤镜实例。
class ClassFactory final : public IClassFactory {
public:
    static HRESULT Create(REFCLSID clsid, REFIID riid, void** ppv);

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
