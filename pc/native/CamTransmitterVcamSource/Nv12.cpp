#include "Nv12.h"

#include <algorithm>

namespace vcam {

namespace {

BYTE ClampYuv(double v) {
    return static_cast<BYTE>(std::clamp(v, 0.0, 255.0) + 0.5);
}

}  // namespace

void FillBlackNv12(BYTE* dst, UINT32 stride, UINT32 height) {
    if (dst == nullptr) return;

    BYTE* y = dst;
    BYTE* uv = dst + static_cast<size_t>(stride) * height;

    memset(y, 16, static_cast<size_t>(stride) * height);
    memset(uv, 128, static_cast<size_t>(stride) * (height / 2));
}

void RgbToBt709Yuv(int r, int g, int b, BYTE* y, BYTE* u, BYTE* v) {
    // 先算全范围的 Y'CbCr（BT.709 的矩阵系数），再压到视频范围。
    const double rf = r / 255.0;
    const double gf = g / 255.0;
    const double bf = b / 255.0;

    const double luma = 0.2126 * rf + 0.7152 * gf + 0.0722 * bf;

    // 除数是 BT.709 的色度压缩系数：Cb 的 1.8556、Cr 的 1.5748。
    // 用 601 的 1.772 / 1.402 会让红色和蓝色明显偏。
    const double cb = (bf - luma) / 1.8556;
    const double cr = (rf - luma) / 1.5748;

    *y = static_cast<BYTE>(ClampYuv(16.0 + 219.0 * luma));
    *u = static_cast<BYTE>(ClampYuv(128.0 + 224.0 * cb));
    *v = static_cast<BYTE>(ClampYuv(128.0 + 224.0 * cr));
}

}  // namespace vcam
