#pragma once

// 放在 windows.h 之前。
//
// 用 #ifndef 护着，因为 vcxproj 里也定义了同样两个宏（那样保证在任何 TU 里
// 都先于 windows.h 生效，哪怕有人忘了先 include 这个头）。
// 两处同时定义本来是无害的 —— 但 MSVC 会为「宏重定义」报 C4005，
// 而一个每次编译都出现的警告会训练人无视警告列表。
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mferror.h>

#include <wrl/client.h>

#include <cstdint>
#include <string>

using Microsoft::WRL::ComPtr;

// ---------------------------------------------------------------------------
// 错误传播
//
// SDK 里**没有 WIL**（`Include\10.0.26100.0\um\wil\` 不存在），所以 RETURN_IF_FAILED 这类
// 宏得自己写。名字带 VCM_ 前缀是为了万一哪天 WIL 进来了不撞名。
//
// 为什么不用 C++ 异常：这个 DLL 跑在 Frame Server 里，异常穿过 COM 边界是未定义行为，
// 而且 MF 的调用点大多不包 try。所有失败一律走 HRESULT。
// ---------------------------------------------------------------------------
#define VCM_RETURN_IF_FAILED(hr)          \
    do {                                  \
        const HRESULT _vcm_hr = (hr);     \
        if (FAILED(_vcm_hr)) return _vcm_hr; \
    } while (0)

#define VCM_RETURN_HR_IF_NULL(ptr, hr) \
    do {                               \
        if ((ptr) == nullptr) return (hr); \
    } while (0)

// ---------------------------------------------------------------------------
// 共享核心报「这一侧已经关掉了」用的 HRESULT。
//
// ★ **值故意等于 `MF_E_SHUTDOWN`（0xC00D3E85）**，不是为了省事：
//   共享核心（`ShmemFrameSource::GetFrame` / `SyntheticFrameSource::GetFrame`）返回的
//   就是它，而 MF 那侧的调用方可能拿它和 `MF_E_SHUTDOWN` 比。换一个值等于顺手改了
//   MF 那侧的行为，而这一轮的前提是「共享核心的改造不许改变 MF 的表现」。
//   下面那条 static_assert 就是这句话的机器可验证版本。
//
// 那为什么还要另起个名字：DirectShow 那份源码编译**同一组文件**，它不该为了拿这个
// 名字去 include `mferror.h`。名字换掉之后，「哪些地方已经和 MF 解耦」在源码里
// 一眼可见，而不是靠记性。
// ---------------------------------------------------------------------------
constexpr HRESULT VCM_E_SHUTDOWN = static_cast<HRESULT>(0xC00D3E85L);
static_assert(VCM_E_SHUTDOWN == MF_E_SHUTDOWN,
              "共享核心的 VCM_E_SHUTDOWN 必须和 MF_E_SHUTDOWN 同值 —— 见上面那段注释");

// 一个四字节的 FOURCC，用来拼 NV12 这类格式标识。
#define VCM_FOURCC(a, b, c, d) \
    ((DWORD)(BYTE)(a) | ((DWORD)(BYTE)(b) << 8) | ((DWORD)(BYTE)(c) << 16) | ((DWORD)(BYTE)(d) << 24))

namespace vcam {

/// 默认分辨率。配置读不到（或非法）时用这一组。
constexpr UINT32 kDefaultWidth = 1280;
constexpr UINT32 kDefaultHeight = 720;
constexpr UINT32 kDefaultFps = 30;

/// 几何尺寸的上限，**也是共享内存段的大小来源**。
///
/// 段是这一侧建的，而 `CreateFileMapping` 的大小**建完就改不了**，所以段一律按上限开，
/// 实际生效的尺寸写在契约头里（见 `ShmemFrameSource::WriteHeader` 和
/// `docs/shmem-contract.md` 第 2 节）。这样带来一条很重要的性质：
/// **任何配置都装得下，接管一个已经存在的段永远是安全的**，不管它是哪个配置开的。
///
/// 代价是段的大小固定下来：`64 + 3*(32 + 4096*4096*3/2)` ≈ 75.5 MB。
/// 这是 pagefile 支撑的映射，用不到的页不会被实际占用，桌面机上可以忽略。
///
/// ⚠️ **这一组值改过之后，旧的段是接不了的**：段大小在创建那一刻定死，而旧段
/// 还活着往往只是因为 PC 端应用还开着（它持有 mapping 视图）。新 DLL 接管到旧段会
/// 判「装不下」然后**静默缩水**。换上限之后要**停掉摄像头 + 完全退出 PC 端应用**
/// 再重开一次。详见 `docs/shmem-contract.md` 第 2 节末尾。
///
/// 为什么是 4096 而不是「够 4K 就行」：PC 端的画面旋转发生在**发帧之前**，
/// 所以手机竖着推 3072×4096（12MP 传感器的 4:3 竖屏）时，这里要装的是旋转后的
/// **4096×3072** —— 两个方向都得能装下 4K，才是「跟着旋转后的尺寸走」。
constexpr UINT32 kMaxWidth = 4096;
constexpr UINT32 kMaxHeight = 4096;

/// 帧率上限。
///
/// ⚠️ 它和 `VcamSource.cpp` 里那条 profile 过滤串**必须一致** —— 过滤串现在是
/// 由这个常量在运行期拼出来的（`BuildProfileFilter`），启动时会把实际用的那串打进日志。
/// 以前是两处各写一个 30 的字面量：改一处忘一处，表现是「相机 App 里能看到这个档，
/// 选中了却拿不到帧」。
///
/// 60 是**放宽**（要 `<=30` 的消费端依旧满足），所以 30 → 60 不会把现有的消费端挤掉。
/// 反过来声明一个自己满足不了的档才危险，所以这里跟着手机流的实际上限走，不往上虚报。
constexpr UINT32 kMaxFps = 60;

/// NV12 一帧的字节数。Y 平面 stride*height，UV 平面 stride*height/2（交错 U0V0U1V1…）。
/// height 必须是偶数 —— 4:2:0 的色度是 2x2 下采样的。
inline UINT32 Nv12FrameBytes(UINT32 stride, UINT32 height) {
    return stride * height * 3 / 2;
}

}  // namespace vcam
