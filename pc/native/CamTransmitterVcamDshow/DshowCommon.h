#pragma once

// ---------------------------------------------------------------------------
// DirectShow 那一侧的公共头。
//
// ★ 顺序：**先 Common.h，再 dshow.h**，不能反。
//   Common.h 把 WIN32_LEAN_AND_MEAN / NOMINMAX 定在 windows.h 之前（那份头自己
//   也写了同样的 #ifndef 保护）。dshow.h 只 include windows.h 不 include 那两个宏，
//   所以反过来的话 `winuser.h` 会把 `min`/`max` 两个宏放进来，而 MSVC 的
//   `<algorithm>` / `<limits>` 会立刻在它们上面报一堆看不懂的错。
//
// ★ 共享核心（`ShmemFrameSource` / `SyntheticFrameSource` / `Nv12` / `VcamConfig` /
//   `Log`）**不 include 这个头**，它们只认 Common.h。这是刻意的：「共享」的边界
//   要在编译期看得见 —— 哪天有人往那几份共享源码里塞了一个 `AM_MEDIA_TYPE`，
//   它就会编译不过，而不是悄悄把两个后端的宿主缠在一起。
// ---------------------------------------------------------------------------
#include "Common.h"
// `kDshowFilterName`（设备类别下的实例名）和 `kDshowFilterFriendlyName` 定义在这里。
// ★ **它们不在这个头里定义**，理由见 Guids.h 顶上那段：`vcamctl unregister`
//   要在 DLL 已经不见了的时候按同一个名字去摘设备 —— 那是第二个读者。
#include "Guids.h"

#include <dshow.h>

// VIDEOINFOHEADER2 / FORMAT_VideoInfo2 在 dvdmedia.h 里，**不在** dshow.h 里。
// 这两个是「采集源怎么描述视频格式」的正规写法（vih1 是它的老祖宗）。
#include <dvdmedia.h>

// `std::nothrow`。这个工程里每个 `new` 都用它（分配失败要回 E_OUTOFMEMORY
// 而不是抛异常 —— 见 Common.h 里那段为什么不用异常的说明）。
#include <new>

namespace vcam {

// ---------------------------------------------------------------------------
// ★★ 造 COM 对象的写法：先声明 `ComPtr`，再 `Attach` —— **不能写成
//    `ComPtr<X> p(new X())`**。★★
//
// ```cpp
//     ComPtr<VcamFilter> filter;                        // 空
//     filter.Attach(new (std::nothrow) VcamFilter());   // 接管，不加计数
//     VCM_RETURN_HR_IF_NULL(filter.Get(), E_OUTOFMEMORY);
// ```
//
// 理由：本 DLL 里的每个 COM 类（`VcamFilter` / `VcamOutPin` / `PinEnumerator` /
// `MediaTypeEnumerator` / `ClassFactory`）都在成员初始化里把引用计数**置成 1**，
// 而 `ComPtr` 那个「看起来更顺」的构造函数**会再 AddRef 一次** ——
// `wrl/client.h` 里它长这样：
//
//     template<class U> ComPtr(_In_opt_ U* other) : ptr_(other) { InternalAddRef(); }
//
// 于是对象一出厂就是 2，而 `Detach()` 是**只交还不释放**，多出来的那一份就永远
// 留在对象身上了。（WRL 自己的 `Make<T>()` 用的正是 `Attach`，不是构造函数。）
//
// ★ 这类漏一份引用在功能上极难被发现：对象照常工作、帧照常出、数据全对，
//   只是**永远不析构**。后果不是画面出错，而是对象构造时记的那一笔
//   `g_cDllRefs` 永远不还 —— `DllCanUnloadNow` 永远回 `S_FALSE`，
//   模块在消费进程里卸不掉（每次开关摄像头多留一份 DLL 映像）。
//   自检里 `DllCanUnloadNow == S_OK` 那一条就是专门照它的。
//
// 构造函数是私有的（每个类只有静态 `Create`），所以这件事没法用一个辅助函数
// 收掉 —— 只能每个创建点都照上面那个两步写法来。
// ---------------------------------------------------------------------------

/// 这个 DLL 的过滤器在设备列表里显示的**实例名**。
///
/// 用户在各种应用的下拉框里看到的就是它（OBS 里那一栏叫「设备」，
/// Chrome 里是设备标签）。
///
/// ★ 定义在 **`Guids.h`** 里（`namespace vcam`），不是这个头 —— 因为
///   `vcamctl unregister` 也要按同一个名字去摘设备类别，而它走那条路的时候
///   DLL 往往已经不在了。两处各写一份字面量就是给「重装变成两个设备 /
///   卸载卸不干净」留口子。上面那句 `#include "Guids.h"` 就是为它。
///
/// 它和 `kDshowFilterFriendlyName` 都来自 `Guids.h`，这里不再定义。

}  // namespace vcam
