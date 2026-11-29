using System.Runtime.InteropServices;
using CamTransmitter.Core;
using FFmpeg.AutoGen;

namespace CamTransmitter.Decode;

/// <summary>
/// libavcodec 软解。H.264 和 HEVC Main10 各走各的解码器，由配置包声明的那一位决定。
///
/// **硬件解码（D3D11VA / MF）留给后面。** 先把正确性做对：软解能同时覆盖
/// 8-bit 和 10-bit、不挑显卡驱动，而且出问题的时候「是不是解码器的锅」很容易判断。
/// 等 CPU 占用真的成为瓶颈（4K60 10-bit 软解大约是几个核）再换，那时接口已经在这儿了。
///
/// 所有指针的生命周期都在这个类里，外面只看得见 <see cref="DecodedFrame"/> 的只读视图。
/// </summary>
public sealed unsafe class FFmpegDecoder : IVideoDecoder
{
    /// <summary>
    /// avcodec 要求 extradata 后面有 <c>AV_INPUT_BUFFER_PADDING_SIZE</c>（64）字节的零填充，
    /// 因为它的比特流读取器会按 4/8 字节一次地「超前读」。少这块内存在优化过的
    /// SIMD 路径上会读越界 —— 而且多数时候不崩，只是偶尔解出花屏。
    /// FFmpeg.AutoGen 不导出这个宏，所以在这里自己写死。
    /// </summary>
    private const int InputBufferPadding = 64;

    private static int _initialized;

    private AVCodecContext* _ctx;
    private AVFrame* _frame;
    private AVPacket* _packet;
    private VideoCodec? _configured;
    private bool _disposed;

    /// <summary>
    /// 让 FFmpeg.AutoGen 找得到原生 DLL（它们和 exe 放在同一目录）。
    /// **别写进 PATH** —— 那会让别的进程也用到我们这份 FFmpeg，包括版本对不上的那些。
    /// </summary>
    public static void Init()
    {
        if (Interlocked.Exchange(ref _initialized, 1) != 0) return;

        ffmpeg.RootPath = AppContext.BaseDirectory;

        // 默认是 INFO，每解一帧都可能吐一行。WARNING 才有诊断价值。
        ffmpeg.av_log_set_level(ffmpeg.AV_LOG_WARNING);
    }

    public void Configure(VideoCodec codec, byte[] extradata)
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
        Init();

        // 同一路流反复重配（比如手机每秒重发一次配置包）时不要白重建 ——
        // 重建要重新 avcodec_open2，在 4K 上是几十毫秒的事。
        if (_configured == codec && _ctx is not null && extradata.Length == 0) return;

        Close();

        var codecId = codec == VideoCodec.Hevc
            ? AVCodecID.AV_CODEC_ID_HEVC
            : AVCodecID.AV_CODEC_ID_H264;

        var decoder = ffmpeg.avcodec_find_decoder(codecId);
        if (decoder is null)
        {
            throw new InvalidOperationException(
                $"这份 libavcodec 里没有 {codec} 解码器 —— 检查 third_party/ffmpeg-lgpl-shared/bin 是不是完整的共享构建");
        }

        _ctx = ffmpeg.avcodec_alloc_context3(decoder);
        if (_ctx is null) throw new OutOfMemoryException("avcodec_alloc_context3 失败");

        if (extradata.Length > 0)
        {
            // avcodec **不接管** extradata 的所有权，得自己留着、自己释放。
            var buf = (byte*)ffmpeg.av_mallocz((ulong)(extradata.Length + InputBufferPadding));
            if (buf is null) throw new OutOfMemoryException("av_mallocz(extradata) 失败");

            Marshal.Copy(extradata, 0, (nint)buf, extradata.Length);
            _ctx->extradata = buf;
            _ctx->extradata_size = extradata.Length;
        }

        // PTS 直接按微秒走，省掉一层换算。协议帧头里的就是微秒。
        _ctx->time_base = new AVRational { num = 1, den = 1_000_000 };
        _ctx->pkt_timebase = _ctx->time_base;

        // 低延迟：别为了「攒够一队再吐」而缓冲。直播要的是最快出画，不是最高吞吐。
        _ctx->flags |= ffmpeg.AV_CODEC_FLAG_LOW_DELAY;

        // **不用帧级多线程。** 帧级并行天然会引入最多 thread_count 帧的输出延迟
        // （线程各自持有一帧在解）。切片级并行没有这个问题，代价是加速比低一些 ——
        // 但这是预览，延迟比吞吐重要。
        _ctx->thread_type = ffmpeg.FF_THREAD_SLICE;

        var ret = ffmpeg.avcodec_open2(_ctx, decoder, null);
        if (ret < 0) throw new InvalidOperationException($"avcodec_open2 失败：{AvError(ret)}");

        _frame = ffmpeg.av_frame_alloc();
        _packet = ffmpeg.av_packet_alloc();
        if (_frame is null || _packet is null) throw new OutOfMemoryException("av_frame_alloc/av_packet_alloc 失败");

        _configured = codec;
    }

    public void Decode(ReadOnlySpan<byte> annexB, long ptsUs, Action<DecodedFrame> onFrame)
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
        if (_ctx is null || _packet is null || _frame is null || annexB.Length == 0) return;

        fixed (byte* src = annexB)
        {
            if (ffmpeg.av_new_packet(_packet, annexB.Length) < 0) return;
            Buffer.MemoryCopy(src, _packet->data, _packet->size, annexB.Length);
            _packet->pts = ptsUs;
            _packet->dts = ffmpeg.AV_NOPTS_VALUE;

            var send = ffmpeg.avcodec_send_packet(_ctx, _packet);
            ffmpeg.av_packet_unref(_packet);

            // 坏包不该让整条流断掉 —— 下一个关键帧会自愈。手机走无线、
            // 又是 adb 隧道，偶尔丢一个包是完全正常的。
            if (send < 0 && send != ffmpeg.AVERROR(ffmpeg.EAGAIN)) return;
        }

        while (true)
        {
            var ret = ffmpeg.avcodec_receive_frame(_ctx, _frame);
            if (ret < 0) break;   // EAGAIN / EOF / 别的错，都到此为止

            try
            {
                onFrame(BuildFrame(_frame, ptsUs));
            }
            finally
            {
                // 必须 unref：下一轮 receive 会复用这个 AVFrame
                ffmpeg.av_frame_unref(_frame);
            }
        }
    }

    public void Flush()
    {
        if (_ctx is not null) ffmpeg.avcodec_flush_buffers(_ctx);
    }

    private static DecodedFrame BuildFrame(AVFrame* f, long fallbackPtsUs)
    {
        var format = (AVPixelFormat)f->format;
        var mine = format switch
        {
            AVPixelFormat.AV_PIX_FMT_NV12 => PixelFormat.Nv12,
            AVPixelFormat.AV_PIX_FMT_P010LE => PixelFormat.P010,
            AVPixelFormat.AV_PIX_FMT_YUV420P => PixelFormat.Yuv420P,
            // 软解 HEVC Main10 走的是这条，不是 P010LE —— 见 PixelFormat.Yuv420P10 的注释
            AVPixelFormat.AV_PIX_FMT_YUV420P10LE => PixelFormat.Yuv420P10,
            _ => throw new InvalidOperationException(
                $"解码器吐出了没预料到的像素格式 {format} —— 预览那条路还没覆盖它"),
        };

        // 4:2:0 的三种排布只差「第二片是什么」：
        //   半平面 2 片：Y(h) + UV 交错(h/2)           —— NV12 / P010
        //   平面   3 片：Y(h) + U(h/2) + V(h/2)        —— YUV420P / YUV420P10
        // 按这个规律生成，而不是给每种格式写一遍。
        var chromaRows = (f->height + 1) / 2;
        var planes = new List<Plane>(3)
        {
            new((nint)f->data[0], f->linesize[0], f->height),
        };

        if (mine is PixelFormat.Nv12 or PixelFormat.P010)
        {
            planes.Add(new Plane((nint)f->data[1], f->linesize[1], chromaRows));
        }
        else
        {
            planes.Add(new Plane((nint)f->data[1], f->linesize[1], chromaRows));
            planes.Add(new Plane((nint)f->data[2], f->linesize[2], chromaRows));
        }

        return new DecodedFrame
        {
            Width = f->width,
            Height = f->height,
            Format = mine,
            PtsUs = f->pts == ffmpeg.AV_NOPTS_VALUE ? fallbackPtsUs : f->pts,
            Planes = planes,
        };
    }

    private void Close()
    {
        if (_packet is not null)
        {
            var p = _packet;
            ffmpeg.av_packet_free(&p);
            _packet = null;
        }

        if (_frame is not null)
        {
            var f = _frame;
            ffmpeg.av_frame_free(&f);
            _frame = null;
        }

        if (_ctx is not null)
        {
            // extradata 是我们 av_mallocz 出来的，avcodec_free_context 不会替我们释放
            if (_ctx->extradata is not null)
            {
                ffmpeg.av_free(_ctx->extradata);
                _ctx->extradata = null;
                _ctx->extradata_size = 0;
            }

            var c = _ctx;
            ffmpeg.avcodec_free_context(&c);
            _ctx = null;
        }

        _configured = null;
    }

    /// <summary>把 libavcodec 的负返回码翻成人看得懂的东西。</summary>
    internal static string AvError(int code)
    {
        var buf = stackalloc byte[256];
        ffmpeg.av_strerror(code, buf, 256);
        return Marshal.PtrToStringAnsi((nint)buf) ?? $"错误码 {code}";
    }

    public void Dispose()
    {
        if (_disposed) return;
        _disposed = true;
        Close();
    }
}
