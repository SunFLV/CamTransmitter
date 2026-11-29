#pragma once

#include "Common.h"

#include <string>

namespace vcamctl {

enum class Lifetime {
    Session,
    System,
};

enum class Access {
    CurrentUser,
    AllUsers,
};

/// `start` 上挂的几个**实验开关**，默认值是「和已经验过的那次完全一致」。
///
/// 它们不是「更正确的实现」—— 每一个都多带一个还没被证实的假设，是用来做 A/B 的。
/// 放在命令行上而不是直接改代码，是因为**改 vcamctl 不要提权**（装进
/// `%ProgramFiles%` 的只有那个 DLL），这一侧可以随便试；而每改一次 DLL
/// 就要多花一次 UAC。见 memory: elevated-ops-need-uac。
struct StartProbe {
    /// 给 `Start` 传一个 IMFAsyncCallback，把 Frame Server 发过来的
    /// `MF_FRAMESERVER_VCAMEVENT_EXTENDED_*` 事件打出来。
    ///
    /// 这是**唯一**能证明「Frame Server 想过要初始化我们的源」的信号：
    /// 「它从来没试过」和「它试了但失败了」在相机 App 里是同一个错误号，
    /// 只能从这里分开。
    bool listenEvents = true;

    /// `Start` 之前给设备接口补 `DEVPKEY_DeviceInterface_IsVirtualCamera = TRUE`。
    bool markIsVirtualCamera = false;

    /// `Start` 之前调 `AddDeviceSourceInfo(L"CamTransmitter")`。
    bool addDeviceSourceInfo = false;

    /// `Start` 成功之后调 `GetMediaSource`，并且**一直握着**不撒手。
    bool holdMediaSource = false;

    /// 把「这次注册出来的设备接口」和别的摄像头接口的属性都读一遍打出来。
    bool dumpInterfaceProperties = true;
};

/// `MFCreateVirtualCamera` + `Start`，然后**阻塞**等停止信号。
///
/// 为什么必须阻塞：`MFVirtualCameraLifetime_Session` 的语义就是「创建它的进程活着，
/// 摄像头就在」。进程一退摄像头就没了 —— 这正是我们要的（不留残留、不用管理员常驻），
/// 但也意味着 `start` 是个前台命令，不是一发就走的。
///
/// 停止方式：Ctrl+C，或者另一个窗口里 `vcamctl stop`（走一个 Local 命名事件）。
/// 返回前会 Stop + Shutdown + 释放。
HRESULT RunSession(const std::wstring& friendlyName, Lifetime lifetime, Access access,
                   const StartProbe& probe);

/// 给正在跑的 `RunSession` 发停止信号。
///
/// 返回 `S_FALSE` 表示信号发出去了但**没人在等**（可能是别的会话里跑的，
/// 也可能是根本没有 start 在跑）—— 调用方要把这个区别说清楚，别让人以为停成功了。
HRESULT RequestStop();

/// 列出系统当前认到的所有摄像头。
///
/// 走的是 `MFEnumDeviceSources`，**不是** MF 虚拟摄像头自己的 API ——
/// `mfvirtualcamera.h` 里只有 `MFCreateVirtualCamera` 和
/// `MFIsVirtualCameraTypeSupported` 两个自由函数，**压根没有枚举函数**。
/// 而「系统到底认不认这个摄像头」恰恰是验证时唯一要问的问题，所以直接问系统。
HRESULT ListCameras();

}  // namespace vcamctl
