#pragma once

#include "Common.h"

#include <string>

namespace vcamctl {

/// 离线把 `CamTransmitterVcamDshow.dll` 当采集源驱动一遍。
///
/// **不注册、不提权、不需要手机、不需要任何消费应用在跑。**
/// 它自己造一个真的 `CLSID_FilterGraph`（Filter Graph Manager），把 DLL 里的
/// 采集滤镜和一个**自写的 sink 滤镜**都加进去，`ConnectDirect` 连起来再 `Run`，
/// 然后逐字节断言。
///
/// ## 为什么非要自己建图
///
/// 真消费者（OBS / Chrome / ffmpeg）能回答的只有「有没有画面」。而这一层里最容易
/// 悄悄坏掉的那些东西，它们一个都回答不了：
///
///   * 时间戳是不是 0 基、步长是不是 `10000000/fps`（渲染器拿它对齐，
///     错了就是「画面一顿一顿」或者干脆不显示，而日志里一个错都没有）
///   * `NewSegment` 是不是**每次 `Run` 恰好一次**（多了下游会重排时间轴，
///     少了某些下游永远不开始）
///   * 没有写方时是彩条还是黑屏（契约 4.1 —— 黑屏就是 Zoom 里一秒一闪）
///   * 写方中途消失之后，画面是**重复上一帧**还是退回彩条
///   * `Stop()` 会不会卡死（拆图卡死的表现是「退出应用要按任务管理器」）
///   * 拆完之后 `DllCanUnloadNow()` 回不回 `S_OK`（回不掉 = filter↔pin 有引用环，
///     而那个症状是**在别人的进程里**偶发崩溃）
///
/// 这些全是「不注册、不提权、不需要手机」就能验的，所以没有理由等一次 UAC
/// 再去真机上碰运气。
///
/// ## 和 `vcamctl selftest`（MF 那个）的关系
///
/// 同形不同物：那个驱动的是 `IMFMediaSource`，这个驱动的是 `IBaseFilter`。
/// 输出都带 `MARKER …` 行，画法一样（见 `SelfTest.cpp` 里那段说明）——
/// 但 MARKER 抓到的字节含义不同：MF 那边是共享内存里写方的帧，
/// 这里是 sink 拿到的**第一行头 8 个字节**。
///
/// @param dllPathIn 空 = 用 vcamctl 旁边那个 `CamTransmitterVcamDshow.dll`。
/// @param slow      连「真卡死」那一轮也跑。见 `DshowSelfTest.cpp` 顶部那段说明：
///                  那一轮**结束之后模块就不能再卸了**（推流线程故意被放弃），
///                  所以默认不跑，只在怀疑「拆图会不会卡死」时才加。
HRESULT RunDshowSelfTest(const std::wstring& dllPathIn, bool slow);

/// 枚举 `CLSID_VideoInputDeviceCategory` 里的所有设备 —— 也就是 OBS / Chrome /
/// ffmpeg 看到的那份名单。`vcamctl list` 的第二段用它。
///
/// 用的是 `ICreateDevEnum` + `IEnumMoniker`，和真消费者**同一条路**；
/// 读 `FriendlyName` 和 `CLSID`（后者能看出这个设备是哪一个后端注册的）。
HRESULT ListDshowCameras();

}  // namespace vcamctl
