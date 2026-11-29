using FFmpeg.AutoGen;

namespace CamTransmitter.Decode;

/// <summary>
/// 把解码出来的原生格式转成下游要的格式（WPF 预览要 BGRA，虚拟摄像头要 NV12）。
///
/// **单独一个类，不塞进解码器**：按架构主约束，解码之后才是「可选色调映射 → 分叉」。
/// 预览要 BGRA、虚拟摄像头要 NV12、将来的 RTMP 要别的 —— 那是三个消费者的口味差异，
/// 不该由解码器替它们决定。swscale 的上下文缓存也正好收在这里。
///
/// ⚠️ **一个实例只缓存一个 <c>SwsContext</c>**（<c>sws_getCachedContext</c> 是「参数变了
/// 就重建」）。所以同一帧上既有 BGRA 又有 NV12 两个消费者时，**必须各用一个实例** ——
/// 共用一个的话每帧都会在两种目标格式之间来回重建上下文，切过去那几秒明显卡。
/// </summary>
public sealed unsafe class PixelConverter : IDisposable
{
    private SwsContext* _sws;
    private bool _disposed;

    // FFmpeg.AutoGen 把 sws_scale 的 `const uint8_t *const srcSlice[]` 映射成
    // `byte*[]`（托管数组），不是裸指针。**当成字段缓存住** ——
    // 每帧 new 四个数组，在 4K60 上就是每秒 240 次分配，白送给 GC。
    private readonly byte*[] _srcData = new byte*[4];
    private readonly int[] _srcStride = new int[4];
    private readonly byte*[] _dstData = new byte*[4];
    private readonly int[] _dstStride = new int[4];

    /// <summary>
    /// 转一帧到 <paramref name="dst"/>，行跨距 <paramref name="dstStride"/> 字节。
    ///
    /// 目标写成裸指针而不是 <c>byte[]</c>，是因为最常用的那个消费者是
    /// <c>WriteableBitmap</c> —— 它的 <c>BackBuffer</c> 就是一块指针，
    /// 多绕一次托管数组等于每帧多拷一份 4K 的 BGRA（约 33 MB）。
    ///
    /// ⚠️ **10-bit 源转 BGRA 走的是 swscale 的默认路径，那是直接截位，不是色调映射。**
    /// HLG 的画面会显得发灰、对比度低 —— 这是**预期内的**，不是 bug。
    /// 按架构主约束，色调映射是解码之后一个独立的可选步骤，
    /// 等真正做 HDR 那一步时再在 <c>Yuv420P10</c> 和这条转换之间插进去。
    /// </summary>
    public void Convert(
        DecodedFrame src,
        PixelFormat dstFormat,
        nint dst,
        int dstStride,
        int dstWidth = 0,
        int dstHeight = 0)
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
        if (src.Planes.Count == 0) return;

        // 0 = 不缩放。预览那条路会传一个缩小的目标尺寸 —— 4096 宽的源按原样转 BGRA
        // 再交给 WPF 缩，等于每秒白搬 2 GB。
        if (dstWidth <= 0) dstWidth = src.Width;
        if (dstHeight <= 0) dstHeight = src.Height;

        var srcFmt = ToAv(src.Format);
        var dstFmt = ToAv(dstFormat);

        // getCachedContext：参数没变就复用，变了才重建。重建 swscale 上下文要重算滤波系数，
        // 而分辨率切换之后每帧都重建的话，切过去那几秒会明显卡。
        _sws = ffmpeg.sws_getCachedContext(
            _sws,
            src.Width, src.Height, srcFmt,
            dstWidth, dstHeight, dstFmt,
            (int)SwsFlags.SWS_BILINEAR, null, null, null);

        if (_sws is null) throw new InvalidOperationException("sws_getCachedContext 失败");

        // 每次进来先清空：上一帧是 3 个平面、这一帧是 2 个的话，
        // 残留的第 3 个指针会让 swscale 去读一块已经还给解码器的内存。
        Array.Clear(_srcData);
        Array.Clear(_srcStride);
        Array.Clear(_dstData);
        Array.Clear(_dstStride);

        for (var i = 0; i < src.Planes.Count && i < 4; i++)
        {
            _srcData[i] = (byte*)src.Planes[i].Data;
            _srcStride[i] = src.Planes[i].Stride;
        }

        // 目标平面指针。
        //
        // ★ 这里以前**只设了 [0]**，于是任何双平面目标（NV12 / P010）的色度平面都是空指针，
        //   swscale 根本不往里写 —— 表现是「有亮度、没色彩」。单平面的 BGRA 预览看不出来，
        //   所以一直没暴露；C 阶段接共享内存（发 NV12）时它才会显形。
        //
        // 布局按 FFmpeg 的单缓冲约定：第 i+1 个平面紧跟在第 i 个之后，第 i 个占
        // `stride * (height >> vsub_i)` 字节。两个调用方给的都是「所有平面同一个 stride」
        // 的紧密排列，所以色度平面的 stride 也填 dstStride（行数是 height/2）。
        _dstData[0] = (byte*)dst;
        _dstStride[0] = dstStride;
        switch (dstFormat)
        {
            case PixelFormat.Nv12:
            case PixelFormat.P010:
                // 半平面：UV 交错，每行和 Y 一样长，紧跟 Y 之后。总长正好
                // `stride*height*3/2` —— 和 SharedMemoryWriter 里算槽长的是同一个式子。
                _dstData[1] = (byte*)dst + (long)dstStride * dstHeight;
                _dstStride[1] = dstStride;
                break;
            case PixelFormat.Yuv420P:
            case PixelFormat.Yuv420P10:
                // 三平面：U 之后是 V，各自占 `stride*height/2` 字节。
                _dstData[1] = (byte*)dst + (long)dstStride * dstHeight;
                _dstStride[1] = dstStride;
                _dstData[2] = _dstData[1] + (long)dstStride * (dstHeight / 2);
                _dstStride[2] = dstStride;
                break;
            // Bgra 是单平面，上面两行就够了。
        }

        ffmpeg.sws_scale(_sws, _srcData, _srcStride, 0, src.Height, _dstData, _dstStride);
    }

    private static AVPixelFormat ToAv(PixelFormat f) => f switch
    {
        PixelFormat.Nv12 => AVPixelFormat.AV_PIX_FMT_NV12,
        PixelFormat.P010 => AVPixelFormat.AV_PIX_FMT_P010LE,
        PixelFormat.Yuv420P => AVPixelFormat.AV_PIX_FMT_YUV420P,
        PixelFormat.Yuv420P10 => AVPixelFormat.AV_PIX_FMT_YUV420P10LE,
        PixelFormat.Bgra => AVPixelFormat.AV_PIX_FMT_BGRA,
        _ => throw new ArgumentOutOfRangeException(nameof(f), f, "没映射到 AVPixelFormat"),
    };

    public void Dispose()
    {
        if (_disposed) return;
        _disposed = true;

        if (_sws is not null)
        {
            var s = _sws;
            ffmpeg.sws_freeContext(s);
            _sws = null;
        }
    }
}
