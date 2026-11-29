#pragma once

#include "Common.h"

namespace vcam {

/// 把一帧 NV12 填成视频范围的纯黑：Y = 16，UV = 128。
///
/// 只在「读方还没有过第一帧」时用（契约 4.1）。注意不是 0 —— Y=0 在视频范围里是
/// 超黑（比黑还黑），有些消费端会把它钳到 16，有些会显示成一片诡异的深灰。
/// 16 才是「合法的黑」。
void FillBlackNv12(BYTE* dst, UINT32 stride, UINT32 height);

/// RGB（全范围 0-255）→ BT.709 的 Y / U / V（视频范围，Y∈[16,235]，UV∈[16,240]）。
///
/// 为什么是 BT.709 而不是 601：手机端推出来的就是 bt709（`protocol.md` 的 M1 日志里
/// `yuv420p(tv, bt709)` 写得清清楚楚）。两边用不同矩阵的话，合成源看起来是对的、
/// 真帧看起来偏色，而且会因为「合成源没问题」而查错方向。
void RgbToBt709Yuv(int r, int g, int b, BYTE* y, BYTE* u, BYTE* v);

}  // namespace vcam
