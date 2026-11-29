#pragma once

#include "Common.h"

#include <mfvirtualcamera.h>

namespace vcam {

/// 标准 MF 属性键的名字，**只服务于日志**。
///
/// 和 `InterfaceName()` 是一对，理由也一样：`MF_E_ATTRIBUTENOTFOUND`
/// （0xC00D36E6）本身只说明「有个键没找到」，不说**是哪个**。
/// 而虚拟摄像头在这上面已经栽过一次 —— 只看错误码完全无法推进，
/// 必须知道 Frame Server 到底伸手要了什么。这张表就是让那一行日志可读。
///
/// 认不出来返回 nullptr，调用方退化成打 GUID 字符串。
/// 同样地：往里加东西的唯一标准是「日志里真的见过它」。
inline const char* AttributeName(REFGUID key) {
    if (key == MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE) return "MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE";
    if (key == MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_CATEGORY)
        return "MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_CATEGORY";
    if (key == MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK)
        return "MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK";
    if (key == MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_HW_SOURCE)
        return "MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_HW_SOURCE";
    if (key == MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME) return "MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME";
    if (key == MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_AUDCAP_SYMBOLIC_LINK)
        return "MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_AUDCAP_SYMBOLIC_LINK";
    if (key == MF_DEVICESTREAM_STREAM_ID) return "MF_DEVICESTREAM_STREAM_ID";
    if (key == MF_DEVICESTREAM_STREAM_CATEGORY) return "MF_DEVICESTREAM_STREAM_CATEGORY";
    if (key == MF_DEVICESTREAM_FRAMESERVER_SHARED) return "MF_DEVICESTREAM_FRAMESERVER_SHARED";
    if (key == MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES)
        return "MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES";
    if (key == MF_DEVICESTREAM_EXTENSION_PLUGIN_CLSID)
        return "MF_DEVICESTREAM_EXTENSION_PLUGIN_CLSID";
    if (key == MF_MT_MAJOR_TYPE) return "MF_MT_MAJOR_TYPE";
    if (key == MF_MT_SUBTYPE) return "MF_MT_SUBTYPE";
    if (key == MF_MT_FRAME_SIZE) return "MF_MT_FRAME_SIZE";
    if (key == MF_MT_FRAME_RATE) return "MF_MT_FRAME_RATE";
    if (key == MF_MT_PIXEL_ASPECT_RATIO) return "MF_MT_PIXEL_ASPECT_RATIO";
    if (key == MF_MT_INTERLACE_MODE) return "MF_MT_INTERLACE_MODE";
    if (key == MF_MT_DEFAULT_STRIDE) return "MF_MT_DEFAULT_STRIDE";
    if (key == MF_MT_SAMPLE_SIZE) return "MF_MT_SAMPLE_SIZE";
    if (key == MF_MT_ALL_SAMPLES_INDEPENDENT) return "MF_MT_ALL_SAMPLES_INDEPENDENT";
    if (key == MF_MT_FIXED_SIZE_SAMPLES) return "MF_MT_FIXED_SIZE_SAMPLES";
    if (key == MF_SA_D3D11_AWARE) return "MF_SA_D3D11_AWARE";
    if (key == MF_SA_D3D_AWARE) return "MF_SA_D3D_AWARE";
    if (key == MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT) return "MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT";

    // ---- 虚拟摄像头特有（`mfvirtualcamera.h` / `mfidl.h`）----
    // 这三个是实测出来的：Frame Server 建好激活器之后立刻就会伸手要它们，
    // 而三个都读不到时 `IMFVirtualCamera::Start` 就死在 MF_E_ATTRIBUTENOTFOUND 上。
    if (key == MF_VIRTUALCAMERA_PROVIDE_ASSOCIATED_CAMERA_SOURCES)
        return "MF_VIRTUALCAMERA_PROVIDE_ASSOCIATED_CAMERA_SOURCES";
    if (key == MF_VIRTUALCAMERA_CONFIGURATION_APP_PACKAGE_FAMILY_NAME)
        return "MF_VIRTUALCAMERA_CONFIGURATION_APP_PACKAGE_FAMILY_NAME";
    if (key == MF_DEVICEMFT_SENSORPROFILE_COLLECTION)
        return "MF_DEVICEMFT_SENSORPROFILE_COLLECTION";
    return nullptr;
}

/// 一次属性调用失败时的统一出口。
///
/// `owner` 是「谁被问了」—— `"activate"` 还是 `"source"`。这一栏不能省：
/// 这个 DLL 里有**两个**带日志的属性仓库（激活器的和媒体源的），
/// 而只打键名的话，「缺的这个属性该补在哪一边」就得靠猜 ——
/// 补错边一点都不报错，只是继续失败。
///
/// `key` 为 nullptr 表示这次调用没有键（`GetCount` / `LockStore` 之类）。
///
/// ★ 这个函数存在的理由是**实测教训**：`IMFVirtualCamera::Start` 只还了一个
/// `MF_E_ATTRIBUTENOTFOUND`，不说键名。第一轮排查只能靠猜要补哪个属性 ——
/// 而每验证一次猜测都要重新编译、提权安装、再启动一次。
/// 把「谁被问了、要哪个键」直接写进日志，是把「猜几次」变成「一次」的唯一办法。
void LogAttributeFailure(const char* owner, const GUID* key, HRESULT hr);

/// `GetUnknown` 专用的失败出口 —— 它比上面那个多一个 `riid`，而那个 riid 往往
/// 才是真正的答案。
///
/// 依据是一次实测：`MF_DEVICEMFT_SENSORPROFILE_COLLECTION` 那次失败返回的是
/// **E_NOINTERFACE** 而不是 ATTRIBUTENOTFOUND。同一个键、同一个对象，
/// 「属性不存在」和「对象找到了但不是这个接口」的差别，全在 riid 上 ——
/// 只打 `hr` 的话，这两行日志长得一模一样，而修法完全不同
/// （前者要补属性，后者要换对象的类型）。所以这里把 `riid` 也打出来。
void LogAttributeUnknownFailure(const char* owner, const GUID* key, REFIID riid, HRESULT hr);

}  // namespace vcam
