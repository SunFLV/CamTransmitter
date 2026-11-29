#include "MediaTypeUtils.h"

#include <cstring>

namespace vcam {

void FreeMediaType(AM_MEDIA_TYPE& mt) {
    if (mt.pbFormat != nullptr) {
        CoTaskMemFree(mt.pbFormat);
    }
    if (mt.pUnk != nullptr) {
        // 正规约定里 pUnk 恒为 nullptr（接口的 `*ppmt` 参数已经带走了引用）。
        // 但真有人往里塞东西的话，这里不 Release 就是稳定泄漏 —— 一次释放比
        // 照着「约定」赌一把便宜。
        mt.pUnk->Release();
    }
    // 整块清零而不是只清那两个指针：清干净之后同一个结构体可以被安全地
    // 二次 Free、或者被 [CopyMediaType] 当作目标复用。这两种用法在
    // 「客户端先给的 `*ppmt`、我们再往里填」的接口形状里都会出现。
    mt = AM_MEDIA_TYPE{};
}

void DeleteMediaType(AM_MEDIA_TYPE* pmt) {
    if (pmt == nullptr) {
        return;
    }
    FreeMediaType(*pmt);
    CoTaskMemFree(pmt);
}

HRESULT CopyMediaType(AM_MEDIA_TYPE* pmtTarget, const AM_MEDIA_TYPE* pmtSource) {
    VCM_RETURN_HR_IF_NULL(pmtTarget, E_POINTER);
    VCM_RETURN_HR_IF_NULL(pmtSource, E_POINTER);
    if (pmtSource->pbFormat == nullptr && pmtSource->cbFormat != 0) {
        // 有长度没指针 —— 上游被人写坏了。照抄下去就是「复制了一份长度、
        // 指针是空」的媒体类型，后面按 cbFormat 去读会直接崩。
        return E_INVALIDARG;
    }

    *pmtTarget = *pmtSource;

    if (pmtSource->pbFormat != nullptr && pmtSource->cbFormat != 0) {
        pmtTarget->pbFormat = static_cast<BYTE*>(CoTaskMemAlloc(pmtSource->cbFormat));
        if (pmtTarget->pbFormat == nullptr) {
            // ★ 这里必须把目标整个清掉：上面刚把 *pmtSource 浅拷贝进来，
            //   那个 pbFormat 指针是**别人的**。留着它，调用方按惯例
            //   DeleteMediaType 就会把源那块内存释放掉 —— 双释放。
            *pmtTarget = AM_MEDIA_TYPE{};
            return E_OUTOFMEMORY;
        }
        std::memcpy(pmtTarget->pbFormat, pmtSource->pbFormat, pmtSource->cbFormat);
    } else {
        // 长度和指针一起归零。留一个 cbFormat>0 / pbFormat=nullptr 的组合
        // 比两个都归零危险得多。
        pmtTarget->cbFormat = 0;
        pmtTarget->pbFormat = nullptr;
    }

    // pUnk 是浅拷贝过来的，得补一次 AddRef（两份媒体类型各持一份引用）。
    // 放在最后：前面任何一步失败都还没 AddRef，所以失败路径不用配对 Release。
    if (pmtTarget->pUnk != nullptr) {
        pmtTarget->pUnk->AddRef();
    }

    return S_OK;
}

ULONG FormatBlockSize(REFGUID formatType) {
    // ★ 只认视频的两种格式头，**故意不认 FORMAT_WaveFormatEx 之类**。
    //   这个函数唯一的用途是「在我们去解引用 VIDEOINFOHEADER* 之前，先确认
    //   对方给的 cbFormat 装得下」。把音频头也认进来只会让「这个函数返回非零」
    //   不再等价于「这是一块能当视频头用的内存」，那是把判据变弱。
    //   `WAVEFORMATEX` 本身在 `mmreg.h` 里，为了它多拉一个头也不划算。
    if (formatType == FORMAT_VideoInfo) {
        return sizeof(VIDEOINFOHEADER);
    }
    if (formatType == FORMAT_VideoInfo2) {
        return sizeof(VIDEOINFOHEADER2);
    }
    return 0;
}

HRESULT CreateNv12MediaTypeDshow(UINT32 width, UINT32 height, UINT32 fps,
                                 AM_MEDIA_TYPE** ppmt) {
    VCM_RETURN_HR_IF_NULL(ppmt, E_POINTER);
    *ppmt = nullptr;
    if (width == 0 || height == 0 || fps == 0) {
        return E_INVALIDARG;
    }

    auto* pmt = static_cast<AM_MEDIA_TYPE*>(CoTaskMemAlloc(sizeof(AM_MEDIA_TYPE)));
    VCM_RETURN_HR_IF_NULL(pmt, E_OUTOFMEMORY);
    *pmt = AM_MEDIA_TYPE{};

    auto* pvi = static_cast<VIDEOINFOHEADER2*>(CoTaskMemAlloc(sizeof(VIDEOINFOHEADER2)));
    if (pvi == nullptr) {
        CoTaskMemFree(pmt);
        return E_OUTOFMEMORY;
    }
    *pvi = VIDEOINFOHEADER2{};

    const UINT32 frameBytes = Nv12FrameBytes(width, height);

    pmt->majortype = MEDIATYPE_Video;
    pmt->subtype = MEDIASUBTYPE_NV12;
    pmt->bFixedSizeSamples = TRUE;   // NV12 每帧字节数恒定，这是实话
    pmt->bTemporalCompression = FALSE;
    pmt->lSampleSize = frameBytes;
    pmt->formattype = FORMAT_VideoInfo2;
    pmt->pUnk = nullptr;
    pmt->cbFormat = sizeof(VIDEOINFOHEADER2);
    pmt->pbFormat = reinterpret_cast<BYTE*>(pvi);

    pvi->AvgTimePerFrame = 10000000LL / fps;   // REFERENCE_TIME 是 100ns 单位
    pvi->dwBitRate = 0;                        // 未压缩，这个字段没有意义
    // PNG 那种「像素不是方的」的来源才需要这里不等于宽高；我们的画面就是
    // 采集宽高本身，写 0:0 会让部分消费端按 1:1 去算显示尺寸。
    pvi->dwPictAspectRatioX = width;
    pvi->dwPictAspectRatioY = height;

    pvi->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    pvi->bmiHeader.biWidth = static_cast<LONG>(width);
    // ★ 正数 = **顶朝下**（第一行像素在内存里就是画面最上面一行），这和共享内存
    //   契约里「按 stride 从上往下逐行」是同一个约定、和 MF 那侧也一致。
    //   写成负数会让画面上下颠倒 —— 而那是能一路跑到屏幕上才被发现的错。
    pvi->bmiHeader.biHeight = static_cast<LONG>(height);
    pvi->bmiHeader.biPlanes = 1;
    pvi->bmiHeader.biBitCount = 12;   // NV12 是 12 bit/pixel（Y 8 位 + 平均 4 位色度）
    pvi->bmiHeader.biCompression = VCM_FOURCC('N', 'V', '1', '2');
    pvi->bmiHeader.biSizeImage = frameBytes;
    pvi->bmiHeader.biXPelsPerMeter = 0;
    pvi->bmiHeader.biYPelsPerMeter = 0;
    pvi->bmiHeader.biClrUsed = 0;
    pvi->bmiHeader.biClrImportant = 0;

    // rcSource / rcTarget 显式写成整帧。这两个全零时按约定也代表「整帧」，
    // 但显式写出来可以排掉一种误读：某个消费端把「rcTarget 和位图尺寸不等」
    // 当成「需要缩放」。
    pvi->rcSource = RECT{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    pvi->rcTarget = RECT{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};

    *ppmt = pmt;
    return S_OK;
}

bool ReadVideoGeometry(const AM_MEDIA_TYPE* pmt, UINT32* width, UINT32* height,
                       UINT32* fps) {
    if (pmt == nullptr || pmt->pbFormat == nullptr || pmt->majortype != MEDIATYPE_Video) {
        return false;
    }
    const ULONG need = FormatBlockSize(pmt->formattype);
    if (need == 0 || pmt->cbFormat < need) {
        return false;
    }

    LONG w = 0;
    LONG h = 0;
    REFERENCE_TIME avgTimePerFrame = 0;

    if (pmt->formattype == FORMAT_VideoInfo) {
        const auto* pvi = reinterpret_cast<const VIDEOINFOHEADER*>(pmt->pbFormat);
        w = pvi->bmiHeader.biWidth;
        h = pvi->bmiHeader.biHeight;
        avgTimePerFrame = pvi->AvgTimePerFrame;
    } else {
        const auto* pvi = reinterpret_cast<const VIDEOINFOHEADER2*>(pmt->pbFormat);
        w = pvi->bmiHeader.biWidth;
        h = pvi->bmiHeader.biHeight;
        avgTimePerFrame = pvi->AvgTimePerFrame;
    }

    // biHeight 的符号是「行序」不是「高度」：负数 = 底朝下。
    // 我们对外只声明正数，但读回来的可能是消费端改写过的，这里取绝对值。
    if (w <= 0 || h == 0) {
        return false;
    }
    if (h < 0) {
        h = -h;
    }

    if (width != nullptr) {
        *width = static_cast<UINT32>(w);
    }
    if (height != nullptr) {
        *height = static_cast<UINT32>(h);
    }
    if (fps != nullptr) {
        // 帧率读不出来时报**默认值**而不是失败：帧率只影响我们推帧的节奏，
        // 而宽高读不出来会直接毁掉缓冲长度 —— 两者不是一个量级的错。
        *fps = (avgTimePerFrame > 0) ? static_cast<UINT32>(10000000LL / avgTimePerFrame)
                                     : kDefaultFps;
        if (*fps == 0) {
            *fps = kDefaultFps;
        }
    }
    return true;
}

bool IsNv12Type(const AM_MEDIA_TYPE* pmt) {
    return pmt != nullptr && pmt->majortype == MEDIATYPE_Video &&
           pmt->subtype == MEDIASUBTYPE_NV12;
}

}  // namespace vcam
