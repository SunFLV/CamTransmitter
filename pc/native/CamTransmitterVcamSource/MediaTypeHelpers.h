#pragma once

#include "Common.h"

namespace vcam {

/// 造一个 NV12 的 `IMFMediaType`，描述 `width × height @ fpsNum/fpsDen`。
///
/// `stride` 传 0 表示按 `width` 紧密排列。真帧那条路会传解码器报上来的实际 stride
/// （可能被硬件对齐到 16/32/64）。
///
/// 里面那组 BT.709 属性不是可有可无的：不写的话消费端只能猜，猜错就是整片偏色，
/// 而且会因为「合成源看着还行」而查错方向（合成源和真帧走的是同一个媒体类型，
/// 所以两边错得一样，反而暴露不出来）。
HRESULT CreateNv12MediaType(UINT32 width, UINT32 height, UINT32 fpsNum, UINT32 fpsDen,
                            LONG stride, IMFMediaType** ppMediaType);

/// 「这一路流是谁」的那组键，一次性写进**任意**一个属性仓库。
///
/// ★ 抽成一个函数的理由是一次实测事故，而且是个很典型的形态：
///
///   流描述符上挂了 **4** 个键，而 `GetStreamAttributes` 还回去的那份独立仓库
///   只挂了 **3** 个 —— 少的是 `MF_DEVICESTREAM_STREAM_CATEGORY`。
///   这组键 Frame Server 从两条路都能读到（描述符带上来的，和
///   `IMFMediaSourceEx::GetStreamAttributes` 还的），走哪条不由我们决定。
///   它读到少键的那份就返回 `MF_E_ATTRIBUTENOTFOUND`，
///   而**那份仓库不在日志的覆盖范围里** —— 它是 `MFCreateAttributes` 造的裸对象，
///   外面没包 LoggingAttributes。于是 `IMFVirtualCamera::Start` 失败在
///   一个「日志里一行都看不到」的地方，看起来像「属性都补齐了但还是失败」。
///
///   两处各写一遍的代价就是这种「改了一边忘了另一边」。所以只写一遍，
///   两个调用点都调它 —— 上面的注释当时就写着「和流描述符上挂的是同一组键值」，
///   那句话是**意图**，而这个函数是让它变成**事实**。
HRESULT ApplyStreamIdentityAttributes(IMFAttributes* attributes, UINT32 streamId);

/// 流属性。`IMFMediaSourceEx::GetStreamAttributes` 要还一份这个。
///
/// 和流描述符上挂的是同一组键值（由 ApplyStreamIdentityAttributes 保证），
/// 但**必须是另一个对象** —— 描述符是给管线的，
/// 交出去之后管线想怎么改就怎么改，我们不能让那影响到自己的状态。
HRESULT CreateStreamAttributes(UINT32 streamId, IMFAttributes** ppAttributes);

}  // namespace vcam
