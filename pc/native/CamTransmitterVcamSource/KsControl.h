#pragma once

#include "Common.h"

namespace vcam {

// ---------------------------------------------------------------------------
// `IKsControl` —— 自声明的最小版本，**不 include <ks.h>**。
//
// 为什么需要它：Frame Server 对 Custom Media Source 的**必需接口清单**里就有它。
// 出处是官方文档《Frame Server Custom Media Source》里那句
//     「The Custom Media Source is a standard inproc COM server which must implement
//       the following interfaces: IMFMediaEventGenerator / IMFMediaSource /
//       IMFMediaSourceEx / IKsControl / IMFGetService」
// 实测也印证了：日志里 `{28F54685-...}` 被 QI 了 **18 次**，而我们都答 E_NOINTERFACE。
//
// 为什么自己写而不用 SDK 那个：
//   * `ks.h` 在 `shared/`（不是 `um/`），是 WDK 的头，会把一大片 KS 结构体、
//     `PKSxxx` 类型和 `KSDDKAPI` 的函数声明全带进来，而我们要的只是
//     「按 IID 认领这个接口、给出三个方法」这一件事。
//   * 参数在实现里**永远不解引用**（一律回 `ERROR_SET_NOT_FOUND`），
//     所以 `KSPROPERTY`/`KSMETHOD`/`KSEVENT` 只用前置声明就够了，连结构体定义都不用抄。
//
// 为什么名字不同也没关系：COM 的 QI 只比 IID，不比名字。下面那个 uuid 和
// `ks.h:4015` 的 `struct __declspec(uuid("28F54685-06FD-11D2-B27A-00A0C9223196")) IKsControl`
// 逐字节一致，vtable 布局（IUnknown 三个之后跟 KsProperty/KsMethod/KsEvent）也一致，
// 所以 `__uuidof(IKsControlCompat)` 认领下来的就是真正的 IKsControl。
//
// 注意返回值在 SDK 里写的是 `NTSTATUS`、文档示例里写的是 HRESULT —— 两者都是 LONG，
// 在 vtable 上完全等价。
// ---------------------------------------------------------------------------

struct KSPROPERTY;
struct KSMETHOD;
struct KSEVENT;

MIDL_INTERFACE("28f54685-06fd-11d2-b27a-00a0c9223196")
IKsControlCompat : public IUnknown {
public:
    virtual HRESULT STDMETHODCALLTYPE KsProperty(KSPROPERTY* pProperty, ULONG propertyLength,
                                                 void* propertyData, ULONG dataLength,
                                                 ULONG* bytesReturned) = 0;
    virtual HRESULT STDMETHODCALLTYPE KsMethod(KSMETHOD* pMethod, ULONG methodLength,
                                               void* methodData, ULONG dataLength,
                                               ULONG* bytesReturned) = 0;
    virtual HRESULT STDMETHODCALLTYPE KsEvent(KSEVENT* pEvent, ULONG eventLength, void* eventData,
                                              ULONG dataLength, ULONG* bytesReturned) = 0;
};

}  // namespace vcam
