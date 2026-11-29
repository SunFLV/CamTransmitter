#pragma once

#include "Backend.h"
#include "Common.h"

#include <string>

namespace vcamctl {

/// 当前进程有没有提权。`register` / `unregister` 必须提权，因为要写 HKLM。
///
/// **检查这件事本身就是设计的一部分**：不提权的话 `RegCreateKeyExW(HKLM, ...)` 会返回
/// `ERROR_ACCESS_DENIED`，而如果那一步被忽略或者只打了一行警告，最后的症状是
/// 「摄像头就是不出现」—— 和「注册表写了但 DLL 路径不对」「DLL 在 %ProgramFiles% 之外」
/// 「session 0 读不了用户目录」完全一样（计划里风险 3）。所以宁可在这里明确地停下。
bool IsProcessElevated();

/// `%ProgramFiles%\CamTransmitter`。x64 进程里取到的就是 64 位那个，
/// 而 Frame Server 只可能是 64 位 —— vcamctl 也只编 x64。
std::wstring InstallDir();

/// 某个后端的 DLL 装好之后应该在的位置
/// （`%ProgramFiles%\CamTransmitter\CamTransmitterVcam{Source,Dshow}.dll`）。
std::wstring InstalledDllPath(VcamBackend backend);

/// 日志目录 `%ProgramData%\CamTransmitter`。
std::wstring LogDir();

/// 建目录（存在就返回 S_OK）。`grantUsersWrite` 为真时把 DACL 显式设成
/// SYSTEM/Administrators 全权 + Users 读写执行（**不含 DELETE**）。
///
/// 为什么要显式设：DLL 会被加载进**两个不同的身份** —— session 0 的 LocalService
/// （Frame Server）和交互用户（相机 App、Teams）。两边都要能写日志，
/// 而 ProgramData 的继承 ACL 只保证「Users 能在子目录里建文件」这一条，
/// 具体到每个 sid 能不能覆盖写要试了才知道。与其赌，不如写死。
///
/// 为什么去掉 DELETE：ProgramData 下放一个所有人可删的目录是提权模板里的常客
/// （替换/硬链接）。日志不需要被删。
HRESULT EnsureDirectory(const std::wstring& path, bool grantUsersWrite);

/// 文件已经存在的话，把日志目录那套 DACL 也套到它身上。传日志文件和配置文件都行
/// （DACL 对两种用法的要求一样：BU 可读写、不要 DELETE）。
///
/// **不能省。** 权限是在建文件那一刻继承下来的；一个在目录 ACL 设好之前建出来的
/// 文件会永远保留旧权限（多半是 Users 只读），于是 session 0 的 LocalService
/// 打不开它，日志静默失效。而目录的 icacls 看起来完全正确，特别难查。
HRESULT EnsureFileAcl(const std::wstring& path);

/// 把 `srcDll` 复制到 `%ProgramFiles%\CamTransmitter\`。
///
/// **必须复制，不能就地注册**：Frame Server 以 `NT AUTHORITY\LocalService` 跑，
/// 它读不了 `E:\Users\xiang\...` 这种用户目录。就地注册的症状同样是「摄像头就是不出现」。
///
/// 目标文件被占用（有进程正加载着它）时会先把旧的重命名再写新的 —— LoadLibrary
/// 开的句柄带 FILE_SHARE_DELETE，所以改名是允许的，直接覆盖则不是。
/// 这样「编译 → 注册 → 试」这个循环不用先停掉所有用到摄像头的应用。
HRESULT InstallDll(const std::wstring& srcDll, VcamBackend backend,
                   std::wstring* installedPath);

/// 从 `dllPath` 加载并调它的 `DllRegisterServer`。
///
/// 注册表写成什么样**由 DLL 自己决定**（见 dllmain.cpp 里那段注释）——
/// 这里只负责把它加载起来。让 vcamctl 也拼一遍键路径意味着那份形状有两份实现，
/// 漂移了就是一次「摄像头就是不出现」。
HRESULT CallDllRegisterServer(const std::wstring& dllPath);
HRESULT CallDllUnregisterServer(const std::wstring& dllPath);

// ---------------------------------------------------------------------------
// 注册**分两半**，而且这两个后端各自多出来的一半不一样。读回校验必须两半都验，
// 因为「只做了一半」的两个症状完全不同、却一样像是「摄像头就是不出现」：
//
//   * MF    —— ① `CLSID\{...}\InprocServer32`（`CoCreateInstance` 靠它）
//              ② **没有第二半**：Frame Server 拿 `MFCreateVirtualCamera` 传进去的
//                 sourceId 字符串直接 CoCreateInstance，不查设备类别。
//   * DShow —— ① 同样的 `CLSID\{...}\InprocServer32`
//              ② `CLSID_VideoInputDeviceCategory\Instance\CamTransmitter\CLSID`
//                 —— **设备枚举（OBS / Chrome / ffmpeg）只看这一半**。
//                 少了它：列表里根本没有这个设备；只有它没有①：列表里有、一连就失败。
// ---------------------------------------------------------------------------

/// 读回 `HKLM\SOFTWARE\Classes\CLSID\{...}\InprocServer32` 的默认值。
/// 读不到返回 HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)。
HRESULT ReadRegisteredDllPath(VcamBackend backend, std::wstring* path);

/// 只有 DShow 有这一半：读回 `CLSID_VideoInputDeviceCategory` 下那个 Instance 的
/// `CLSID` 值（应当等于 [BackendClsid]`(Dshow)`）。读不到返回 ERROR_FILE_NOT_FOUND。
HRESULT ReadDshowDeviceInstance(std::wstring* clsid);

/// 直接删掉整个 CLSID 键。`unregister` 在 DLL 已经不见了（或加载不起来）时的兜底 ——
/// 卸载永远应该有办法做完，不能因为文件没了就卡住。
HRESULT DeleteClsidKey(VcamBackend backend);

/// 不加载 DLL 就摘掉 DShow 的设备类别注册（`unregister --backend dshow` 的兜底，
/// 和 [DeleteClsidKey] 配对）。幂等：本来没注册也算成功。
HRESULT DeleteDshowDeviceInstance();

/// 把 CLSID 的字符串形式写进 `out`，就是 `MFCreateVirtualCamera` 要的 `sourceId`
/// （MF 那侧用；DShow 那侧这个字符串只是给人看的）。
std::wstring ClsidString(VcamBackend backend);

}  // namespace vcamctl
