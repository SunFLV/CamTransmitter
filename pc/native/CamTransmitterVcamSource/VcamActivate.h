#pragma once

#include "AttributeLog.h"
#include "Common.h"
#include "LoggingAttributes.h"

namespace vcam {

/// Frame Server 拿 `CLSID_CamTransmitterVcamSource` `CoCreateInstance` 出来的
/// **就是它**，不是媒体源。
///
/// ---------------------------------------------------------------------------
/// 为什么门后面站的是激活器 —— 这是实测出来的，不是设计偏好
/// ---------------------------------------------------------------------------
///
/// 第一版让 CLSID 直接造 `VcamSource`（实现了 IMFMediaSource / IMFMediaSourceEx /
/// IMFMediaEventGenerator / IMFGetService / IMFAttributes）。`vcamctl start` 的实际表现：
///
///     VcamSource::QueryInterface 未知接口 {7FEE9E9A-4A89-47A6-899C-B6A53A70FB67} -> E_NOINTERFACE
///     ClassFactory::CreateInstance: QI 失败 hr=0x80004002
///     × IMFVirtualCamera::Start 失败 hr=0x80004002
///
/// 那个 GUID 是 **IMFActivate**（`um/mfobjects.h:5798`）。也就是说 Frame Server
/// 建出对象之后**并没有** QI `IMFMediaSource`，而是要一个激活器：先通过它读属性、
/// 传参，再用 `ActivateObject` 换出真正的媒体源。
///
/// 这也顺带解释了 `MFCreateVirtualCamera` 那个 `sourceId` 参数**为什么是字符串
/// CLSID 而不是一个接口指针** —— 它要的本就是一个「可以被 `CoCreateInstance` 的
/// 激活器」，而不是一个已经活着的媒体源。
///
/// 计划里风险 2（「必须实现哪些接口」）的答案就是这么找到的。那段「把每个
/// QueryInterface 都打到日志」的代码不是装饰，是这个 DLL 唯一的信息渠道 ——
/// 它跑在 session 0 的 svchost 里，附加不上调试器、看不到 OutputDebugString。
///
/// ---------------------------------------------------------------------------
/// 为什么 IMFAttributes 那 31 个函数必须亲手填满
/// ---------------------------------------------------------------------------
///
/// `IMFActivate : public IMFAttributes`，而 IMFAttributes 有 31 个**纯虚**函数。
/// 所以哪怕我们一个属性都不想存，也必须把这 31 个槽填上，否则类还是抽象类。
/// 全部转发给内部那个 `MFCreateAttributes` 建出来的真仓库（见下面那张宏表）。
class VcamActivate : public IMFActivate {
public:
    static HRESULT Create(VcamActivate** ppActivate);

    // ---- IUnknown ----
    STDMETHOD(QueryInterface)(REFIID riid, void** ppv) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;

    // ---- IMFAttributes ----
    // 表在 AttributesForward.h 里，和 LoggingAttributes 共用一份。
    // 转发走 m_attrs（那层带日志的壳），所以**Frame Server 在这里读不到的键
    // 会出现在日志里** —— 这是「到底缺哪个属性」的唯一可查证据。
#define VCM_ATTR_FWD(sig, keyExpr, call)              \
    STDMETHODIMP sig override {                       \
        const HRESULT hr_ = m_attrs->call;            \
        if (FAILED(hr_)) AttrOnFailure(keyExpr, hr_); \
        return hr_;                                   \
    }
#define VCM_ATTR_FWD_UNKNOWN(sig, keyExpr, riidExpr, call)              \
    STDMETHODIMP sig override {                                        \
        const HRESULT hr_ = m_attrs->call;                             \
        if (FAILED(hr_)) AttrOnUnknownFailure(keyExpr, riidExpr, hr_); \
        return hr_;                                                    \
    }
#include "AttributesForward.h"
#undef VCM_ATTR_FWD
#undef VCM_ATTR_FWD_UNKNOWN

    // ---- IMFActivate ----
    STDMETHOD(ActivateObject)(REFIID riid, void** ppv) override;
    STDMETHOD(ShutdownObject)() override;
    STDMETHOD(DetachObject)() override;

private:
    VcamActivate() = default;
    ~VcamActivate() = default;

    /// 惰性建媒体源，建好之后留着复用 —— 一个激活器对应一个摄像头，
    /// 每次 ActivateObject 都给同一个源才对（Frame Server 那边可能
    /// 反复激活，给两个源意味着两套 RequestSample 状态）。
    HRESULT EnsureSource();
    HRESULT CheckShutdown() const;

    /// AttributesForward.h 的宏在失败时会调它。**这里故意是空的**：
    /// 我们转发进 m_attrs，而那已经是一个 LoggingAttributes —— 它自己会打日志。
    /// 在这里再打一次的话，每一次属性失败都会在日志里出现两遍，
    /// 而且两行一模一样，读的人会以为是两次不同的调用。
    void AttrOnFailure(const GUID*, HRESULT) const {}

    /// 同上，**也是空的**，理由完全一样。
    void AttrOnUnknownFailure(const GUID*, REFIID, HRESULT) const {}

    long m_refCount = 1;

    /// 真正的属性仓库。`Create` 里就把设备身份那几个键写进去 ——
    /// Frame Server 是**先在激活器上认设备、再决定要不要激活**的，
    /// 而 `MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE` 就是「这是不是一个采集设备」那一问。
    ComPtr<IMFAttributes> m_store;

    /// `m_store` 外面那层带日志的壳。转发和交出去的都是这一层 ——
    /// 见 LoggingAttributes 的类注释：交出去的必须是壳，否则日志里什么都看不到。
    ComPtr<LoggingAttributes> m_attrs;

    /// 刻意用 `IMFMediaSource`（而不是 `ComPtr<VcamSource>`）：这样这个头文件
    /// 不需要 include VcamSource.h，也就不会把整条媒体源的依赖链拉进每个
    /// 用到激活器的地方。代价是这里拿不到 VcamSource 的非 COM 成员 ——
    /// 而激活器本来也不该碰那些。
    ComPtr<IMFMediaSource> m_source;

    bool m_shutdown = false;
    bool m_detached = false;
};

}  // namespace vcam
