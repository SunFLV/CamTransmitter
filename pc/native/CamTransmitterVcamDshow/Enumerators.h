#pragma once

#include "DshowCommon.h"

namespace vcam {

// ---------------------------------------------------------------------------
// `IEnumPins` / `IEnumMediaTypes` 手写实现。
//
// 为什么是「快照式」而不是「每次按索引去问滤镜」：这两个接口都会被跨线程调用
// （应用在自己的线程上枚举，我们的推流线程同时在跑）。快照一遍之后，枚举器
// 手里的数组和滤镜的状态机彻底脱钩 —— 不需要为了枚举去锁任何东西，
// 也不存在「枚举到一半 pin 被拆了」这种需要加引用计数之外的同步才能挡住的窗口。
//
// 代价是 `Clone()` 也基于同一份快照（而不是未来可能的滤镜状态）。对这两个
// 接口这是**正确**的语义：MSDN 对 `IEnumPins::Clone` 的要求就是「同一份集合、
// 同一个位置」。滤镜的 pin 集合在它整个生命周期里是固定的（我们只有一个输出脚），
// 所以快照永远等于当前状态。
// ---------------------------------------------------------------------------

/// 一组 `IPin*` 的枚举器。
///
/// 快照里每个 pin 都 **AddRef 过**，析构时逐个 Release —— 所以枚举器比滤镜活得久
/// 也不会让 pin 悬空（这正是 `Clone()` 出来之后原枚举器被立刻释放那条路径）。
class PinEnumerator final : public IEnumPins {
public:
    /// `ppins[0..count)` 会被逐个 AddRef。`ppEnum` 由调用方 Release。
    static HRESULT Create(IPin* const* ppins, ULONG count, PinEnumerator** ppEnum);

    // ---- IUnknown ----
    STDMETHOD(QueryInterface)(REFIID riid, void** ppv) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;

    // ---- IEnumPins ----
    STDMETHOD(Next)(ULONG cPins, IPin** ppPins, ULONG* pcFetched) override;
    STDMETHOD(Skip)(ULONG cPins) override;
    STDMETHOD(Reset)() override;
    STDMETHOD(Clone)(IEnumPins** ppEnum) override;

private:
    PinEnumerator();
    ~PinEnumerator();
    PinEnumerator(const PinEnumerator&) = delete;
    PinEnumerator& operator=(const PinEnumerator&) = delete;

    ULONG Next(ULONG cPins, IPin** ppPins);

    long m_refCount = 1;
    ULONG m_index = 0;
    ULONG m_count = 0;
    IPin** m_ppins = nullptr;
};

/// 一组 `AM_MEDIA_TYPE` 的枚举器。
///
/// 快照里每个媒体类型都是**深拷贝**（自己那份 `pbFormat`）。
///
/// ★ `Next` 交出去的也必须是**新的深拷贝**，不能是手里这份的指针：
///   接口约定是「调用方拿到的东西由调用方用 `DeleteMediaType` 释放」。
///   交共享指针的话，第一个释放它的调用方就把我们手里那份 pbFormat 一起放掉了，
///   第二个调用方拿到的是野指针 —— 而且崩在离这里很远的地方。
class MediaTypeEnumerator final : public IEnumMediaTypes {
public:
    /// `ppTypes[0..count)` 会被逐个深拷贝。`ppEnum` 由调用方 Release。
    static HRESULT Create(const AM_MEDIA_TYPE* const* ppTypes, ULONG count,
                          MediaTypeEnumerator** ppEnum);

    // ---- IUnknown ----
    STDMETHOD(QueryInterface)(REFIID riid, void** ppv) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;

    // ---- IEnumMediaTypes ----
    STDMETHOD(Next)(ULONG cMediaTypes, AM_MEDIA_TYPE** ppMediaTypes,
                    ULONG* pcFetched) override;
    STDMETHOD(Skip)(ULONG cMediaTypes) override;
    STDMETHOD(Reset)() override;
    STDMETHOD(Clone)(IEnumMediaTypes** ppEnum) override;

private:
    MediaTypeEnumerator();
    ~MediaTypeEnumerator();
    MediaTypeEnumerator(const MediaTypeEnumerator&) = delete;
    MediaTypeEnumerator& operator=(const MediaTypeEnumerator&) = delete;

    /// 真正干活的那个。**返回 HRESULT 而不是「取到几个」**，因为这条路上有
    /// 失败（CoTaskMemAlloc 拿不到内存），而「取到几个」这个返回值里没有位置
    /// 表达失败 —— 混在一个数里，调用方就只能靠猜。
    HRESULT NextItems(ULONG cMediaTypes, AM_MEDIA_TYPE** ppMediaTypes, ULONG* pcFetched);

    long m_refCount = 1;
    ULONG m_index = 0;
    ULONG m_count = 0;
    AM_MEDIA_TYPE** m_ptypes = nullptr;
};

}  // namespace vcam
