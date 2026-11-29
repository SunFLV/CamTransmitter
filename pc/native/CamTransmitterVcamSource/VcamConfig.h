#pragma once

#include "Common.h"

#include <string>

namespace vcam {

// ---------------------------------------------------------------------------
// 机器级配置：虚拟摄像头对外声明的几何尺寸。
//
// 路径 `%ProgramData%\CamTransmitter\vcamrc`。选那里而不是 %ProgramFiles% 或者注册表，
// 是因为 `vcamctl register` **已经**把这个目录建好并立好了 DACL
// （`D:P(A;OICI;GA;;;SY)(A;OICI;GA;;;BA)(A;OICI;GRGWGX;;;BU)`，见 Registration.cpp）：
// 交互用户写得进去，LocalService 读得出来。所以这个配置文件**不需要任何新的权限代码**。
//
// 格式是 `key=value` 的纯文本，不是 JSON：
//   * 原生这一侧没有、也不打算引入 JSON 库
//   * 为三个整数手写 JSON 解析器要处理转义、数字边界、嵌套 —— 全是白搭的风险，
//     而 `key=value` 十几行就完事
//   * 这个文件主要由原生侧读写（`vcamctl geometry`），所以按原生侧的约束选格式
//
// （`AppSettings` 那个 JSON 先例在 `%LOCALAPPDATA%`，是**每用户**设置，和这个机器级
//   设置不是一类东西，不构成「项目里已经有 JSON 了所以这里也该用」的理由。）
//
// ★ 读写这个文件的整个过程**不经过 CRT locale 的任何转换** —— 见 Log.h 顶部那两条
//   禁令的来由（UCRT 在 "C" locale 下往返转换会 _invalid_parameter 直接杀进程）。
//   这里按字节读写，源文件里的 UTF-8 原样进出。
// ---------------------------------------------------------------------------

/// 配置文件的完整路径。`%ProgramData%` 取不到时回落到 `C:\ProgramData`（和 Log.cpp 一致）。
std::wstring VcamConfigPath();

/// 几何尺寸的合法下限。比这更小的值没有意义，而且很可能是打错了（少写一位）。
///
/// 上限就是 `kMaxWidth` / `kMaxHeight`（段的大小来源，硬边界），帧率上限是 `kMaxFps`。
/// 这三个常量放在这里（而不是 .cpp 的匿名 namespace 里）是因为 `vcamctl geometry`
/// 要把合法范围**告诉用户** —— 校验规则和「说出来给用户听的范围」必须是同一个来源，
/// 否则文档写的和实际接受的迟早对不上。
constexpr UINT32 kMinDimension = 16;

/// 生效的几何尺寸。
struct VcamGeometry {
    UINT32 width = kDefaultWidth;
    UINT32 height = kDefaultHeight;
    UINT32 fps = kDefaultFps;

    /// 配置文件**确实被读到并解析了**。false = 文件不存在 / 读不了，
    /// 上面三个值全是缺省值。调用方据此决定日志要不要提一句。
    bool fromFile = false;

    /// 有值被规整过（超出范围被 clamp、奇数被抹平、或者写错了回落到缺省）。
    bool adjusted = false;
};

/// 读配置。
///
/// **任何失败（文件不存在、读不进去、某个值写错了）都回落到缺省值，绝不报错。**
/// 这和这个 DLL 其它地方的静默降级是同一个取舍：配置是给人调着玩的，
/// 而摄像头必须有画面 —— 一个打错的字不该让整个设备消失。
///
/// 合法范围外的值会被 clamp（见 .cpp 里的 `NormalizeGeometry`），
/// 并通过 [VcamGeometry::adjusted] 告诉调用方该不该提一句。
///
/// **这个文件不写日志、不依赖 `Log.cpp`** —— 因为 `vcamctl` 也要编译它，
/// 而 `Log.cpp` 不在 vcamctl 的源文件列表里。要记什么由调用方记。
VcamGeometry ReadVcamConfig();

/// 写配置。**只有 `vcamctl geometry` 用**（DLL 那一侧是只读的）。
/// 值先按和 [ReadVcamConfig] 一样的规则规整再落盘。父目录不存在会被建出来。
HRESULT WriteVcamConfig(UINT32 width, UINT32 height, UINT32 fps);

}  // namespace vcam
