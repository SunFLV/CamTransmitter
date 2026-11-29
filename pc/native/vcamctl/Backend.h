#pragma once

#include "Common.h"

#include <string>

namespace vcamctl {

// ---------------------------------------------------------------------------
// 虚拟摄像头的「后端」——同一个共享内存契约的两个原生实现。
//
// 这件事在 README 和 `docs/shmem-contract.md` 里早就写好了形状：
// **一套契约，三个实现**（C# 写方一个，C++ 读方两个）。这里管的是读方那两个：
//
//   * `Mf`    —— `CamTransmitterVcamSource.dll`，`MFCreateVirtualCamera` 的软件
//                 摄像头源，跑在 session 0 的 Frame Server 里。**Windows 11 才有。**
//   * `Dshow` —— `CamTransmitterVcamDshow.dll`，手写的 DirectShow 采集源滤镜，
//                 跑在**消费进程**里（OBS / Chrome / ffplay）。Windows 10 也能跑。
//
// ★ 为什么是**两个 DLL** 而不是「一个 DLL 两个 CLSID」：
//   两者的宿主完全相反 —— 一个在 session 0 的服务里、一个在用户的图形进程里，
//   连「能不能建 Global\ 段」都是反的（见 [VcamBackend] 的段名说明）。
//   合一以后每一次「卸载/重装」都要动一个被两种宿主同时加载的文件，
//   而现有安装流程正是靠「加载中的文件改名再写」绕过去的 —— 那条路不该被拖进来。
//
// ★ 系统里**同时只留一个** CamTransmitter（装一个就把另一个卸掉）。理由不是整洁：
//   Win11 上两个后端能同时注册成功，于是设备列表里会出现两个同名设备，
//   而写方只会往**一个**段里发帧 —— 用户随手选的那个多半是没画面的那个，
//   而且看起来像「有时好有时坏」。
// ---------------------------------------------------------------------------

enum class VcamBackend {
    /// Media Foundation 虚拟摄像头。需要 Windows 11（build 22000+）。
    Mf,
    /// DirectShow 采集源滤镜。Windows 10 起可用；**只有按 DirectShow 枚举摄像头的
    /// 应用看得见它**（MF-only 的应用，比如新版 Teams 和 Win10 的「相机」App，
    /// 看不到它不是 bug —— 那是用户态方案的硬上限，见 `docs/dshow-backend.md`）。
    Dshow,
};

/// 遍历用的固定顺序。**故意是数组而不是 bitset**：要遍历的地方（卸载两个、
/// 报告状态）都要「一个后端一次」的语义，而枚举顺序稳定能让输出可读。
constexpr int kBackendCount = 2;
constexpr VcamBackend kBackends[kBackendCount] = {VcamBackend::Mf, VcamBackend::Dshow};

/// 命令行上那个词（`--backend mf` / `--backend dshow`）。
const wchar_t* BackendName(VcamBackend backend);

/// 给人看的名字（日志和错误信息里用）。
const wchar_t* BackendDisplayName(VcamBackend backend);

/// 这个后端的 COM 类。两个都定义在共享的 `Guids.h` 里 ——
/// **只能有一个定义**：注册表键路径、DLL 里的注册代码、这里的读回校验
/// 三处必须是同一个值，抄一份就意味着它们可以漂移。
const CLSID& BackendClsid(VcamBackend backend);

/// 装到 `%ProgramFiles%\CamTransmitter\` 下面的文件名。
const wchar_t* BackendDllFileName(VcamBackend backend);

/// 共享内存段名（契约第 1 节，含命名空间前缀）。
///
/// ★ 两个后端**故意不一样**，而且这不是可以统一的地方：
///   建 `Global\` 对象要 `SeCreateGlobalPrivilege`。MF 那个跑在 session 0 的
///   `NT AUTHORITY\LocalService` 里，有；DShow 滤镜跑在消费进程里（当前交互用户），
///   **没有** —— 实测它是 `ERROR_ACCESS_DENIED`，不是 DACL 的问题，就是命名空间。
///   所以 DShow 只能退到 `Local\`（同会话可见）。
///
/// `v1` 后缀两边是**同一个** —— 契约的布局本来就是同一份，变的只有名字。
const wchar_t* BackendSectionName(VcamBackend backend);

/// 解析命令行上那个词。**只认 `mf` 和 `dshow`**。
///
/// `auto` 故意**不在这里**：它不是一个后端，是「按系统挑一个」这个**动作**。
/// 混进来的话，一处 `if (backend == Auto)` 漏掉就会让「当前后端是谁」
/// 这个问题在代码里有第三个答案。
bool ParseBackend(const std::wstring& s, VcamBackend* out);

/// 这台机器是不是 Windows 11（build ≥ 22000）。
///
/// ★ 用 `RtlGetVersion` 而不是 `GetVersionEx` / `VersionHelpers.h`：
///   后者在不带 manifest 的 exe 里会**主动撒谎**（一律报 6.2），
///   而 vcamctl 没有 manifest —— 拿它判 Windows 11 会永远返回 false，
///   症状是「在 Win11 上默认选成了 DirectShow」。`RtlGetVersion` 不参与那套兼容性说谎。
bool IsWindows11OrGreater();

/// 系统主版本号（诊断输出用；拿不到返回 0）。
DWORD SystemBuildNumber();

/// 这台机器上**默认**该用哪个后端。
///
/// Windows 11 起 MF 才是原生那条路（设备列表、系统设置、相机 App 全都能看见它），
/// 所以 Win11 → `Mf`，Win10 → `Dshow`（那边 MF 根本没有软件摄像头源）。
///
/// ★ 这只是**默认值**，用户可以覆盖（`--backend` / 界面上的下拉框）。
///   在 Win11 上选 DShow 是合法的 —— 有些老应用只按 DirectShow 枚举。
VcamBackend DefaultBackendForThisSystem();

}  // namespace vcamctl
