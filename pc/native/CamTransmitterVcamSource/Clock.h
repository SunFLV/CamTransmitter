#pragma once

#include "Common.h"

namespace vcam {

/// 系统启动以来的时间，单位 100 纳秒 —— 和 `MFGetSystemTime()` 同一个量纲。
///
/// ## 为什么不直接用 `MFGetSystemTime()`
///
/// 共享核心（`SyntheticFrameSource` / `ShmemFrameSource`）要被**两个宿主**编译：
/// MF 那个 DLL 跑在 session 0 的 Frame Server 里，DirectShow 那个滤镜跑在**消费进程**里
/// （OBS / Chrome / ffplay…）。后者取一个时间戳不该为此链上 `mfplat.lib` ——
/// 那份源码要能被一个**完全不碰 MF** 的工程编译出来，这条本身就是「共享核心
/// 到底共了多少」的判据。剩下唯一一个 MF 调用点就是这里。
///
/// ## 它和 `MFGetSystemTime()` 的差别
///
/// 两者都是 QPC 的 100ns 换算，差的是一个**固定偏移**（QPC 原点和「系统启动时刻」
/// 不是同一个零点）。共享核心里这个值**只拿来相减**（`elapsed = now - m_startHns`），
/// 固定偏移直接抵消，所以换成这个不影响任何行为。
///
/// ★ 但也正因为如此：**别拿它的绝对值去和别处的时间戳比大小或相减**。
///   要那么用的话得先把这个偏移量出来（`NowHns()` 和 `MFGetSystemTime()` 各取一次
///   相减即得），而不是假定它们相等。
///
/// ## DShow 那侧注意
///
/// DirectShow 的 sample time 是**流时间**（0 基，由 `IMediaFilter::Run(tStart)` 起算），
/// 和这里的绝对时间不是一回事 —— 那边只在内部判「帧号该不该推进」时用它。
inline LONGLONG NowHns() {
    // QPC 频率在整个进程生命周期内是常量，取一次就够。函数内静态的初始化在 C++11
    // 起是线程安全的（MSVC 用 magic static 的 guard 变量实现），所以这里尽管被
    // 推流线程和框架线程同时调也没问题。
    static const LONGLONG kFreq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart > 0 ? f.QuadPart : 1;
    }();

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);

    // 先拆成「整秒 + 余数」再乘 1e7，别直接 `QuadPart * 10000000`：
    // 10 MHz 的机器开机一天 QuadPart ≈ 8.6e11，乘 1e7 是 8.6e18，
    // 离 LONG64 的 9.22e18 只差一点点 —— 开机两个多月就翻成负数。
    // 拆开之后第一项是「秒 × 1e7」、第二项 < 1e7，几百年都装得下。
    return (now.QuadPart / kFreq) * 10000000LL + (now.QuadPart % kFreq) * 10000000LL / kFreq;
}

}  // namespace vcam
