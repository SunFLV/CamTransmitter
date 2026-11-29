#pragma once

#include "DshowCommon.h"

#include <string>

namespace vcam {

class VcamOutPin;

/// 采集源滤镜。手写 `IBaseFilter`（它自己就继承了 `IMediaFilter` 和 `IPersist`）
/// 加 `IAMFilterMiscFlags`。
///
/// ---------------------------------------------------------------------------
/// 它只有一个输出脚，脚在构造时就建好、之后不再变 —— 于是所有和「脚集合会变」
/// 有关的复杂度（版本号、枚举器失效、脚在跑的时候被删）全都不存在。
///
/// ★ **推流线程绝不回调这个对象。** 这一条是上面那把锁能包住 `Active()`/`Inactive()`
///   的前提（那两个调用会等线程退出，最多几秒）。推流线程要碰的东西全部在
///   `VcamOutPin::StreamContext` 里，它连 `m_pFilter` 都不看一眼。
///   哪天有人想在推流循环里读一下滤镜状态，就必须同时重新设计这把锁 ——
///   那时候的改动不是「加一行」，所以这里把话说在前面。
///
/// 状态机的实现只看「目标状态」和「当前状态」两个值，中间态不做异步：
/// 转换是同步做完的，所以 `GetState` 不需要真的等（除了会返回一次
/// `VFW_S_STATE_INTERMEDIATE`，那是给「转换过程中被别的线程问到」用的）。
/// ---------------------------------------------------------------------------
class VcamFilter final : public IBaseFilter, public IAMFilterMiscFlags {
public:
    /// `ppFilter` 初始引用计数为 1。
    static HRESULT Create(VcamFilter** ppFilter);

    /// 当前状态。给脚用（`SetFormat` 只在 Stopped 下允许）。
    FILTER_STATE State() const;

    /// 脚的名字，`FindPin` 和 `QueryPinInfo` 都用它。
    const wchar_t* PinName() const;

    // ---- IBaseFilter（含 IMediaFilter / IPersist）----
    STDMETHOD(GetClassID)(CLSID* pClassID) override;
    STDMETHOD(Stop)() override;
    STDMETHOD(Pause)() override;
    STDMETHOD(Run)(REFERENCE_TIME tStart) override;
    STDMETHOD(GetState)(DWORD dwMilliSecsTimeout, FILTER_STATE* pState) override;
    STDMETHOD(SetSyncSource)(IReferenceClock* pClock) override;
    STDMETHOD(GetSyncSource)(IReferenceClock** ppClock) override;
    STDMETHOD(EnumPins)(IEnumPins** ppEnum) override;
    STDMETHOD(FindPin)(LPCWSTR Id, IPin** ppPin) override;
    STDMETHOD(QueryFilterInfo)(FILTER_INFO* pInfo) override;
    STDMETHOD(JoinFilterGraph)(IFilterGraph* pGraph, LPCWSTR pName) override;
    STDMETHOD(QueryVendorInfo)(LPWSTR* pVendorInfo) override;

    // ---- IAMFilterMiscFlags ----
    STDMETHOD_(ULONG, GetMiscFlags)() override;

    // ---- IUnknown ----
    STDMETHOD(QueryInterface)(REFIID riid, void** ppv) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;

private:
    VcamFilter();
    ~VcamFilter();
    VcamFilter(const VcamFilter&) = delete;
    VcamFilter& operator=(const VcamFilter&) = delete;

    /// 转到某个状态。三个公开的状态转换方法最后都走这里。
    /// 调用方必须已经持有 `m_lock`。
    HRESULT ChangeState(FILTER_STATE target);

    long m_refCount = 1;

    /// 保护状态机和下面那几个指针。
    CRITICAL_SECTION m_lock{};

    FILTER_STATE m_state = State_Stopped;

    ComPtr<VcamOutPin> m_pin;

    /// `JoinFilterGraph` 传进来的图。**必须 AddRef**：`QueryFilterInfo` 的约定是
    /// 「把 pGraph 连引用一起交给调用方」，我们不 AddRef 的话调用方 Release 的就是
    /// 别人的引用 —— 典型症状是拆图时在 Filter Graph Manager 里崩。
    ComPtr<IFilterGraph> m_graph;
    /// `JoinFilterGraph` 给的名字（`FILTER_INFO::achName` 的来源）。
    std::wstring m_name;

    /// `SetSyncSource` 存的参考时钟。
    ///
    /// ★ 存下来只是为了让 `GetSyncSource` 能老实回话，**我们的推流节奏不看它**。
    ///   理由：我们这一侧的帧是「共享内存里有什么就给什么」，用时钟去卡只会
    ///   让画面停顿；节奏按 QPC 走（见 `VcamOutPin.cpp`），而时间戳本身是
    ///   0 基流时间 —— 渲染器按自己的时钟去对齐它，那是渲染器的事。
    ///   换句话说：声明了 `IAMFilterMiscFlags::AM_FILTER_MISC_FLAGS_IS_SOURCE`
    ///   之后，我们就是一个活源，活源不按别人的时钟产帧。
    ComPtr<IReferenceClock> m_clock;
};

}  // namespace vcam
