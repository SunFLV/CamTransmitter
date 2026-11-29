#include "MediaTypeHelpers.h"

#include "Guids.h"

namespace vcam {

HRESULT CreateNv12MediaType(UINT32 width, UINT32 height, UINT32 fpsNum, UINT32 fpsDen,
                            LONG stride, IMFMediaType** ppMediaType) {
    if (ppMediaType == nullptr) return E_POINTER;
    *ppMediaType = nullptr;
    if (width == 0 || height == 0) return E_INVALIDARG;

    ComPtr<IMFMediaType> mt;
    VCM_RETURN_IF_FAILED(MFCreateMediaType(&mt));

    VCM_RETURN_IF_FAILED(mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
    VCM_RETURN_IF_FAILED(mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12));

    VCM_RETURN_IF_FAILED(MFSetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, width, height));
    VCM_RETURN_IF_FAILED(MFSetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, fpsNum, fpsDen));
    VCM_RETURN_IF_FAILED(MFSetAttributeRatio(mt.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));

    VCM_RETURN_IF_FAILED(mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));

    // 每一帧都能独立解码。摄像头就是这个性质，写 false 会让某些消费端去找
    // 根本不存在的帧间依赖。
    VCM_RETURN_IF_FAILED(mt->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE));
    VCM_RETURN_IF_FAILED(mt->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE));

    const LONG s = stride != 0 ? stride : static_cast<LONG>(width);
    VCM_RETURN_IF_FAILED(mt->SetUINT32(MF_MT_SAMPLE_SIZE, static_cast<UINT32>(s * static_cast<LONG>(height) * 3 / 2)));

    // 正数 = 从上往下。我们的缓冲确实是 top-down 写的（见 SyntheticFrameSource 和
    // 契约里「先是 stride*height 字节的 Y」那段）。**写成负数画面会上下颠倒** ——
    // 这也是计划里风险 6 的第一个要试的旋钮。
    VCM_RETURN_IF_FAILED(mt->SetUINT32(MF_MT_DEFAULT_STRIDE, static_cast<UINT32>(s)));

    // 色彩属性。手机端推的是 bt709（protocol.md 的 M1 日志：`yuv420p(tv, bt709)`）。
    VCM_RETURN_IF_FAILED(mt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709));
    VCM_RETURN_IF_FAILED(mt->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709));
    VCM_RETURN_IF_FAILED(mt->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709));
    // 视频范围（Y 16-235 / UV 16-240）。我们的合成图案和契约里的 NV12 都是这个。
    VCM_RETURN_IF_FAILED(mt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235));

    *ppMediaType = mt.Detach();
    return S_OK;
}

HRESULT ApplyStreamIdentityAttributes(IMFAttributes* attributes, UINT32 streamId) {
    if (attributes == nullptr) return E_POINTER;

    VCM_RETURN_IF_FAILED(attributes->SetUINT32(MF_DEVICESTREAM_STREAM_ID, streamId));
    VCM_RETURN_IF_FAILED(attributes->SetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES,
                                               MFFrameSourceTypes_Color));
    // 告诉 Frame Server「这一路可以共享」。设备源该置这个。
    VCM_RETURN_IF_FAILED(attributes->SetUINT32(MF_DEVICESTREAM_FRAMESERVER_SHARED, 1));

    // ★ 就是这个键曾经只在描述符那边有、这边漏了，而 Frame Server 恰恰会从这边读。
    //   值来自 ksmedia.h 的 PINNAME_VIDEO_CAPTURE（常量抄在 Guids.h，理由见那里）。
    VCM_RETURN_IF_FAILED(
        attributes->SetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, PINNAME_VideoCapture));
    return S_OK;
}

HRESULT CreateStreamAttributes(UINT32 streamId, IMFAttributes** ppAttributes) {
    if (ppAttributes == nullptr) return E_POINTER;
    *ppAttributes = nullptr;

    // 容量写 4 —— 正好是 ApplyStreamIdentityAttributes 会写的键数。
    // MF 的属性仓库会自己扩容，这个数字只是初始容量；写小了不错，写大了浪费，
    // 而**写成一个和键数无关的魔数**才是将来最容易对不上的地方。
    ComPtr<IMFAttributes> attrs;
    VCM_RETURN_IF_FAILED(MFCreateAttributes(&attrs, 4));
    VCM_RETURN_IF_FAILED(ApplyStreamIdentityAttributes(attrs.Get(), streamId));

    *ppAttributes = attrs.Detach();
    return S_OK;
}

}  // namespace vcam
