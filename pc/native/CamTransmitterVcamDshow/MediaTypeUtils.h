#pragma once

#include "DshowCommon.h"

namespace vcam {

// ---------------------------------------------------------------------------
// AM_MEDIA_TYPE 的深拷贝 / 释放。
//
// 这四个函数在 baseclasses 里叫 `CopyMediaType` / `FreeMediaType` /
// `DeleteMediaType`，而**这台机器上没有 baseclasses**（`streams.h` 不在整个
// Kits 树里，只有 `strmbase.lib` —— 没有头就没有 ABI，那个 lib 单独用不了）。
// 它们本身一共就二十来行，照抄语义自己写比想办法把 baseclasses 弄进来便宜得多。
//
// 为什么必须深拷贝：`AM_MEDIA_TYPE` 里的 `pbFormat` 是一块**独立分配**的内存，
// 而且它的长度由 `cbFormat + FORMAT_*` 一起决定（VIDEOINFOHEADER2 比
// VIDEOINFOHEADER 长，但 cbFormat 可能是其中之一）。浅拷贝的结果是两块
// `AM_MEDIA_TYPE` 指着同一块 pbFormat，两边各自 CoTaskMemFree —— 双释放，
// 而且崩在离原因很远的地方。
// ---------------------------------------------------------------------------

/// 释放 `mt.pbFormat` 并把结构体清零（`mt` 本身不释放，它可能是栈上的）。
void FreeMediaType(AM_MEDIA_TYPE& mt);

/// 释放整个 `AM_MEDIA_TYPE`（先 FreeMediaType 再 CoTaskMemFree 结构体本身）。
/// 允许传 nullptr，什么也不做。
void DeleteMediaType(AM_MEDIA_TYPE* pmt);

/// `*pmtTarget` 必须是零初始化的空结构（函数内部会先清理再填）。
/// 失败时目标保持干净，调用方仍可安全地 DeleteMediaType。
HRESULT CopyMediaType(AM_MEDIA_TYPE* pmtTarget, const AM_MEDIA_TYPE* pmtSource);

/// `*ppmt` 里的 pbFormat 有多长 —— 按 `formattype` 判断，不是按 cbFormat 猜。
/// （VIDEOINFOHEADER2 通常带一段额外的 `dwControlAspectRatio*` 尾巴，
///  但消费端给回来的 cbFormat 未必是完整长度。）
ULONG FormatBlockSize(REFGUID formatType);

// ---------------------------------------------------------------------------
// 我们对外声明的那一种格式：NV12。
// ---------------------------------------------------------------------------

/// 造一个 NV12 的 `AM_MEDIA_TYPE`（`FORMAT_VideoInfo2` + `VIDEOINFOHEADER2`）。
///
/// **这是历史选择，不是「还没改」**：OBS 的 dshow 后端
/// libdshowcapture 挑媒体类型时只认 `FORMAT_VideoInfo`，所以它连不上这个
/// 虚拟摄像头（日志里只有一句 `Could not get closest video media type`）。
/// 2026-10 试过把声明改成 `FORMAT_VideoInfo` + `VIDEOINFOHEADER`，其它软件
/// 正常、OBS 仍然不行；用户决定不修，于是改动整个撤回 —— 别看到 OBS 连不上
/// 又把它当成待修的 bug。差异记在 `docs/dshow-backend.md`。
///
/// `*ppmt` 由 CoTaskMemAlloc 分配，调用方用 [DeleteMediaType] 释放。
///
/// 行跨距 = 宽度（紧密排列），和共享内存契约里那个 stride 是同一个值 ——
/// 两边不一致的话，同一帧在两个后端里会被解释成两种排布，那正是最容易出的错。
HRESULT CreateNv12MediaTypeDshow(UINT32 width, UINT32 height, UINT32 fps, AM_MEDIA_TYPE** ppmt);

/// 从任意一个 `AM_MEDIA_TYPE` 里把视频几何读出来（宽/高/帧率）。
///
/// 两种格式头都认（`FORMAT_VideoInfo` 和 `FORMAT_VideoInfo2`）——
/// 消费端给回来的未必是我们声明的那种。
///
/// 返回 false = 不是我们能处理的视频类型（major type 不对、格式头不认、
/// 或者宽高读出来是 0）。**宽高是 0 就当失败**：0 会让后面按它算出来的缓冲
/// 长度变成 0，症状是「连上了、一帧都没有」。
bool ReadVideoGeometry(const AM_MEDIA_TYPE* pmt, UINT32* width, UINT32* height, UINT32* fps);

/// 这个媒体类型是不是 NV12（major type = MEDIATYPE_Video，subtype = MEDIASUBTYPE_NV12）。
///
/// sub-format 那一栏**不看**：`MEDIASUBTYPE_NV12` 已经把像素排布定死了，
/// 而有些应用会把 sub-format 留成 GUID_NULL。按它去卡会把正常的连接挡掉。
bool IsNv12Type(const AM_MEDIA_TYPE* pmt);

}  // namespace vcam
