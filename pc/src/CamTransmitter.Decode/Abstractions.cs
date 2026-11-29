using CamTransmitter.Core;

namespace CamTransmitter.Decode;

/// <summary>解码输出的像素格式。</summary>
public enum PixelFormat
{
    /// <summary>8-bit 4:2:0，**半平面**（Y 一片，UV 交错一片）。H.264 软解的原生输出，也是虚拟摄像头要的格式。</summary>
    Nv12,

    /// <summary>10-bit 4:2:0，**半平面**。硬解 HEVC Main10 的输出（每个 16-bit 字里高 10 位有效）。</summary>
    P010,

    /// <summary>8-bit 4:2:0，**平面**（Y / U / V 各一片）。软解偶尔走这条。</summary>
    Yuv420P,

    /// <summary>
    /// 10-bit 4:2:0，**平面**。
    ///
    /// **这是 HEVC Main10 软解的实际输出**，不是 <see cref="P010"/>。
    /// 一开始只写了 P010 是错的 —— P010 的半平面打包是给硬件解码器省带宽用的，
    /// libavcodec 的原生 HEVC 解码器不这么干，它按 16-bit 字直出三个平面。
    /// 真机上一开 HDR 就撞出来了：`AV_PIX_FMT_YUV420P10LE`。
    /// </summary>
    Yuv420P10,

    /// <summary>WPF 预览要的。**不参与色彩分析**，只为了让 WriteableBitmap 直接吃。</summary>
    Bgra,
}

/// <summary>一个平面的视图。行跨距可能大于 <c>Width</c> 对应的字节数，按 <see cref="Stride"/> 走。</summary>
public readonly record struct Plane(nint Data, int Stride, int Rows);

/// <summary>
/// 解码出来的一帧。
///
/// ⚠️ **只在回调返回前有效。** 底下是 libavcodec 复用的 <c>AVFrame</c>，
/// 回调一返回，下一帧解码就会把这块内存覆盖掉。要留下就必须自己拷走 ——
/// 这也是为什么不把它做成「返回值」而是走回调：省得有人不小心把它存进队列。
/// </summary>
public sealed class DecodedFrame
{
    public required int Width { get; init; }
    public required int Height { get; init; }
    public required PixelFormat Format { get; init; }

    /// <summary>来自协议帧头的 PTS（微秒）。</summary>
    public required long PtsUs { get; init; }

    public required IReadOnlyList<Plane> Planes { get; init; }

    /// <summary>是不是 10-bit。色调映射那一层要靠它决定走哪条路。</summary>
    public bool IsTenBit => Format is PixelFormat.P010 or PixelFormat.Yuv420P10;

    /// <summary>半平面（UV 交错）还是三平面分开。手写下游（比如虚拟摄像头）要按这个分支。</summary>
    public bool IsSemiPlanar => Format is PixelFormat.Nv12 or PixelFormat.P010;
}

/// <summary>
/// 一路视频流的解码器。
///
/// **刻意不规定输出格式是 BGRA。** 按架构主约束，解码只是链条的第一段：
/// <c>解码 → (可选色调映射) → 分叉</c>，预览 / 虚拟摄像头 / 未来的 RTMP 都是下游消费者。
/// 解码器把 libavcodec 的原生格式交出来（NV12 / P010），谁来显示、要不要转、转成什么，
/// 由消费者自己找 <see cref="PixelConverter"/> 决定。写死 BGRA 的话，
/// 将来虚拟摄像头那条路就得反过来再转一次。
/// </summary>
public interface IVideoDecoder : IDisposable
{
    /// <summary>
    /// 用配置包里的 CSD 初始化/重建。**每次收到 <c>type=1</c> 包都要调。**
    ///
    /// 改分辨率、改帧率、开关 HDR 之后手机会重发配置包，
    /// 而 HDR 那次会**换编码格式**（H.264 ↔ HEVC）—— 不重建就会拿旧解码器啃新码流，
    /// 症状是「PC 黑屏但手机日志一切正常」。
    /// </summary>
    void Configure(VideoCodec codec, byte[] extradata);

    /// <summary>
    /// 喂一个 Annex-B 访问单元，解出来的帧通过 <paramref name="onFrame"/> 交出去。
    /// 一次调用可能吐出 0 帧（B 帧重排/参考帧还没到）或好几帧。
    /// </summary>
    void Decode(ReadOnlySpan<byte> annexB, long ptsUs, Action<DecodedFrame> onFrame);

    /// <summary>丢光解码器里缓存的帧。切流、请求关键帧之后用。</summary>
    void Flush();
}
