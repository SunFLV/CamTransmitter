#pragma once

#include <guiddef.h>

// ---------------------------------------------------------------------------
// **注册契约**里那些「名字」的唯一出处：GUID，以及几个写进注册表的字符串。
//
// 后一半（DShow 那两个 wchar_t 常量）放这里而不是放在 DShow 工程的
// `DshowCommon.h` 里，理由是**它们不止一个读者**：
//   * `CamTransmitterVcamDshow.dll` 的 `DllRegisterServer` 写它们；
//   * `vcamctl unregister --backend dshow` 要**按同一个名字**去摘 ——
//     而且它偏偏是在 DLL 已经不在了（删了、坏了、加载不起来）的时候才走那条路，
//     那时候没有任何办法从 DLL 里问出名字来。
// 抄一份字面量到 vcamctl 里的话，「重装变成两个设备」和「卸载卸不干净」
// 这两个症状就会在某次改名之后同时出现。
// ---------------------------------------------------------------------------
// 下面这段是原本的说明，仍然成立：
// 本 DLL 里所有 GUID 的唯一出处。
//
// 为什么全是 `extern const GUID` 而不是 `DEFINE_GUID`：
// `DEFINE_GUID` 要不要真的分配存储，取决于 `INITGUID` 有没有在**包含它的那个 TU** 里先定义过。
// 这个规则很容易被后来的 `#include` 顺序改动打破，症状是链接期的 LNK2001 或者更糟 ——
// 两个 TU 各拿到一份不同地址的同名 GUID。
// `extern const` + 单个 .cpp 里的定义没有这个歧义，也不需要 initguid.h 排在最前面。
// ---------------------------------------------------------------------------

/// 媒体源的 CLSID。Frame Server 拿**它的字符串形式**去 CoCreateInstance。
///
/// ⚠️ 改了这个值，注册表里那条 `HKLM\SOFTWARE\Classes\CLSID\{...}\InprocServer32` 就失效了，
///    必须重跑 `vcamctl register`。而 `vcamctl start` 传进去的 sourceId 字符串也是它 ——
///    两处对不上时的症状是「摄像头就是不出现」，没有任何别的提示。
///
/// ★ 这个 CLSID 属于 **MF 那条路**（`CamTransmitterVcamSource.dll`）。
///   Windows 10 上另有 DirectShow 那条路，用的是下面那个**不同的** CLSID ——
///   两个后端在系统里分得清清楚楚，别把它们合并。
///
/// {A3F1C8E2-7B4D-4E91-8C36-2D5A9F0B7E14}
extern const GUID CLSID_CamTransmitterVcamSource;

/// DirectShow 采集源滤镜的 CLSID（`CamTransmitterVcamDshow.dll`，**Windows 10 唯一能走的路**）。
///
/// 注册进 `CLSID_VideoInputDeviceCategory` 之后，OBS / Zoom / Chrome / 微信 / 旧版 Teams
/// 这类按 DirectShow 枚举摄像头的应用就能看到名为 `CamTransmitter` 的设备。
///
/// ★ 和上面那个**必须是两个值**，理由不是洁癖：两者是两种完全不同的 COM 对象
///   （一个是 `IMFActivate`，一个是 `IBaseFilter`），宿主也完全相反
///   （session 0 的 Frame Server vs 消费进程）。共用一个 CLSID 的话，
///   `CoCreateInstance` 到底该造出哪一个只能靠猜。
///
/// ⚠️ 改了这个值要重跑 `vcamctl register --backend dshow`。
///
/// {8A5C3D71-2E64-4B9F-9C58-7F1D0A3E6B24}
extern const GUID CLSID_CamTransmitterVcamDshow;

// 下面两个是**字符串**，和上面那些 GUID 不同，它们放在 `namespace vcam` 里 ——
// 跟着它们原有的那些使用点的叫法走（`vcam::kDshowFilterName`），
// 而 GUID 放在全局是跟着 SDK 的惯例（`CLSID_XXX` 无前缀）。
// 两种名字在整个仓库里就这两处出处，改哪个都只有一行。
namespace vcam {

/// DShow 滤镜在 `CLSID_VideoInputDeviceCategory` 下的**实例名**。
///
/// 它同时是 `IFilterMapper2::RegisterFilter` 的 `szInstance` 和
/// `UnregisterFilter` 的匹配依据 —— 固定成一个常量，才有「重装 = 覆盖」而不是
/// **每装一次多出一个同名设备**（那正是这个常量存在的全部理由）。
/// 注册表里它落在 `…\CLSID\{860BB310-…}\Instance\CamTransmitter\`。
///
/// **故意全 ASCII**：字符串字面量的编码取决于编译器怎么读源文件（见 vcxproj 的
/// `/utf-8`），注册表里那串字不值当冒一次编码事故。
constexpr wchar_t kDshowFilterName[] = L"CamTransmitter";

/// 上面那个实例在**注册表里**的显示名（只有 regedit 里看得见）。
/// 用户在应用下拉框里看到的是 `FriendlyName` 那一栏，由 `RegisterFilter` 从
/// 同一个值写进去 —— 所以这里一处改名，设备列表里和 regedit 里同时变。
constexpr wchar_t kDshowFilterFriendlyName[] = L"CamTransmitter Virtual Camera (DirectShow)";

}  // namespace vcam

/// 虚拟摄像头要落的设备类别。
///
/// 值就是 `ks.h` 里的 `KSCATEGORY_VIDEO_CAMERA`，但**故意不 include 那个头**：
/// `ks.h` 用的是 `DEFINE_GUIDNAMED`，那条宏在链接期要 `ksguid.lib` 之类的东西，
/// 而我们的链接行里没有它，会变成一个和摄像头毫无关系的 LNK2001。抄常量最省事。
///
/// {E5323777-F976-4F5B-9B55-B94699C46E44}
extern const GUID CATEGORY_VideoCamera;

/// `MF_DEVICESTREAM_STREAM_CATEGORY` 的值，对应 `ksmedia.h` 里的
/// `PINNAME_VIDEO_CAPTURE` —— 「这是一路视频采集流」。
///
/// 和上面同一个理由（`DEFINE_GUIDNAMED` → 要 ksguid.lib），所以也是抄常量：
/// {FB6C4281-0353-11D1-905F-0000C0CC16BA}
///
/// 计划里风险 5 原本主张「先不设，看情况」。现在有实测依据了：不设它的结果是
/// `IMFVirtualCamera::Start` 直接失败在 `MF_E_ATTRIBUTENOTFOUND`
/// （0xC00D36E6）—— 「设备能被创建、但一激活就找不到必需的属性」。
extern const GUID PINNAME_VideoCapture;

/// 「传统档」的相机 profile 类型，对应 `ksmedia.h` 里的 `KSCAMERAPROFILE_Legacy`
/// （ksmedia.h:6825）。同样是抄常量，理由同上：
/// {B4894D81-62B7-4EEC-8740-80658C4A9D3E}
///
/// ★ 这一档**不是可选的**。官方的《Frame Server Custom Media Source》里那句原话是
///   「Legacy profile is mandatory. This is to ensure non-profile aware applications
///   can still function」—— 也就是说：**老应用（不认 profile 的那些）能不能用，取决于
///   这一档在不在**。我们的 profile 集合原先是**空的**，而空集合和「读不到」是两种
///   不同的答案（前者是「这个源声明了 profile，但一个都没有」）。
extern const GUID KSCAMERAPROFILE_Legacy;
