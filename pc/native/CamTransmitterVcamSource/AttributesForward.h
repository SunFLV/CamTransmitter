// ★ 这不是一个能单独 include 的头文件 —— 它是被**塞进类体里**的代码片段。
//
// `IMFActivate` 继承了 `IMFAttributes`，而 `IMFAttributes` 有 31 个纯虚函数。
// 任何想实现 `IMFActivate` 的类（或者只是想包一层带日志的属性仓库）都必须把这
// 31 个槽填满。这个 DLL 里有**两个**这样的类（`VcamActivate` 和 `LoggingAttributes`），
// 所以这张表只写一遍，两处 `#include` 本文件。
//
// 用法 —— 在类体里：
//
//     #define VCM_ATTR_FWD(sig, keyExpr, call) ...
//     #include "AttributesForward.h"
//     #undef VCM_ATTR_FWD
//
// 宏要满足的约定：
//   m_attrs          —— 内层那个真正的 `ComPtr<IMFAttributes>`
//   AttrOnFailure()  —— 失败时的出口，两个类各自定义：
//                       LoggingAttributes 转给 LogAttributeFailure（带 owner 打日志），
//                       VcamActivate 是**空实现**（它转发的对象本身就是 LoggingAttributes，
//                       再打一次每行都会重复）。
//
// 还有**第二个**宏 `VCM_ATTR_FWD_UNKNOWN`，只有 `GetUnknown` 那一行用。
// 单独拎出来是因为它多一个参数 `riid`，而那个 riid 恰好是最该记下来的东西：
// 实测里 `MF_DEVICEMFT_SENSORPROFILE_COLLECTION` 读取失败返回的是 **E_NOINTERFACE**
// 而不是 ATTRIBUTENOTFOUND —— 意思是对象找到了、QI 它要的接口时失败。
// 「它要的是哪个接口」决定了该换成什么对象，而那条信息一度只能靠翻官方示例猜。
// 现在它进日志。
//
// **故意没有 include guard**：同一个 TU 里两个类各 include 一次是正常的，
// 加了 guard 第二次就静默变成空的（然后那 31 个纯虚函数没人实现，报一堆
// 「无法实例化抽象类」，离真正原因很远）。
//
// 顺序和 `um/mfobjects.h` 里 IMFAttributes 的声明**严格一致**，就是为了能对着
// 头文件一行一行核回：漏一行的症状是编译期「类还是抽象的」，参数抄错则是运行时崩。

// ---- 读 ----
VCM_ATTR_FWD(GetItem(REFGUID k, PROPVARIANT* v), &k, GetItem(k, v))
VCM_ATTR_FWD(GetItemType(REFGUID k, MF_ATTRIBUTE_TYPE* t), &k, GetItemType(k, t))
VCM_ATTR_FWD(CompareItem(REFGUID k, REFPROPVARIANT v, BOOL* r), &k, CompareItem(k, v, r))
VCM_ATTR_FWD(Compare(IMFAttributes* o, MF_ATTRIBUTES_MATCH_TYPE m, BOOL* r), nullptr,
             Compare(o, m, r))
VCM_ATTR_FWD(GetUINT32(REFGUID k, UINT32* v), &k, GetUINT32(k, v))
VCM_ATTR_FWD(GetUINT64(REFGUID k, UINT64* v), &k, GetUINT64(k, v))
VCM_ATTR_FWD(GetDouble(REFGUID k, double* v), &k, GetDouble(k, v))
VCM_ATTR_FWD(GetGUID(REFGUID k, GUID* v), &k, GetGUID(k, v))
VCM_ATTR_FWD(GetStringLength(REFGUID k, UINT32* n), &k, GetStringLength(k, n))
VCM_ATTR_FWD(GetString(REFGUID k, LPWSTR b, UINT32 c, UINT32* n), &k, GetString(k, b, c, n))
VCM_ATTR_FWD(GetAllocatedString(REFGUID k, LPWSTR* b, UINT32* n), &k, GetAllocatedString(k, b, n))
VCM_ATTR_FWD(GetBlobSize(REFGUID k, UINT32* n), &k, GetBlobSize(k, n))
VCM_ATTR_FWD(GetBlob(REFGUID k, UINT8* b, UINT32 c, UINT32* n), &k, GetBlob(k, b, c, n))
VCM_ATTR_FWD(GetAllocatedBlob(REFGUID k, UINT8** b, UINT32* n), &k, GetAllocatedBlob(k, b, n))
VCM_ATTR_FWD_UNKNOWN(GetUnknown(REFGUID k, REFIID i, LPVOID* p), &k, i, GetUnknown(k, i, p))

// ---- 写 ----
VCM_ATTR_FWD(SetItem(REFGUID k, REFPROPVARIANT v), &k, SetItem(k, v))
VCM_ATTR_FWD(DeleteItem(REFGUID k), &k, DeleteItem(k))
VCM_ATTR_FWD(DeleteAllItems(), nullptr, DeleteAllItems())
VCM_ATTR_FWD(SetUINT32(REFGUID k, UINT32 v), &k, SetUINT32(k, v))
VCM_ATTR_FWD(SetUINT64(REFGUID k, UINT64 v), &k, SetUINT64(k, v))
VCM_ATTR_FWD(SetDouble(REFGUID k, double v), &k, SetDouble(k, v))
VCM_ATTR_FWD(SetGUID(REFGUID k, REFGUID v), &k, SetGUID(k, v))
VCM_ATTR_FWD(SetString(REFGUID k, LPCWSTR v), &k, SetString(k, v))
VCM_ATTR_FWD(SetBlob(REFGUID k, const UINT8* b, UINT32 n), &k, SetBlob(k, b, n))
VCM_ATTR_FWD(SetUnknown(REFGUID k, IUnknown* u), &k, SetUnknown(k, u))

// ---- 锁与枚举 ----
VCM_ATTR_FWD(LockStore(), nullptr, LockStore())
VCM_ATTR_FWD(UnlockStore(), nullptr, UnlockStore())
VCM_ATTR_FWD(GetCount(UINT32* n), nullptr, GetCount(n))
VCM_ATTR_FWD(GetItemByIndex(UINT32 i, GUID* k, PROPVARIANT* v), nullptr, GetItemByIndex(i, k, v))
VCM_ATTR_FWD(CopyAllItems(IMFAttributes* d), nullptr, CopyAllItems(d))
