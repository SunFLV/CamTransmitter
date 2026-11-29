using System.Buffers.Binary;

namespace CamTransmitter.Core;

/// <summary>编码格式。编号与协议定长头第 5 字节、以及配置包的 <see cref="PacketFlags.CodecHevc"/> 一致。</summary>
public enum VideoCodec
{
    H264 = 0,
    Hevc = 1,
}

public enum PacketType : byte
{
    Video = 0,
    Config = 1,
    Control = 2,
    Ping = 3,
    Pong = 4,
}

[Flags]
public enum PacketFlags : byte
{
    None = 0,

    /// <summary>关键帧（IDR）。</summary>
    KeyFrame = 0x01,

    /// <summary>
    /// **只对 <see cref="PacketType.Config"/> 有意义**：这段配置是 HEVC 而不是 H.264。
    ///
    /// 解码器初始化**只认这个位**，不认握手里的 codec，也不认 <c>evt:state.settings.hdr</c>。
    /// 理由：用户开 HDR 时整条流会在连接中途换编码，而握手早在那之前就发完了；
    /// 状态 JSON 和配置包又是两条独立消息，配置包完全可能先到。
    /// 跟着包走就没有这个顺序问题。
    /// </summary>
    CodecHevc = 0x02,
}

/// <summary>帧头解出来的四个字段。</summary>
public readonly record struct PacketHeader(
    PacketType Type,
    PacketFlags Flags,
    long PtsUs,
    int Size)
{
    public bool IsKeyFrame => (Flags & PacketFlags.KeyFrame) != 0;

    /// <summary>仅对配置包有意义。视频包上这个位恒为 0，读它没有意义。</summary>
    public bool IsHevc => (Flags & PacketFlags.CodecHevc) != 0;
}

/// <summary>
/// 线路协议 v1 的编解码。**纯逻辑，ByteArray 进出**，不碰 socket ——
/// 收发在 <see cref="TcpReceiver"/> 里，这样这一层可以脱离网络单测。
///
/// 全小端。帧头 16 字节：type(1) + flags(1) + reserved(2) + ptsUs(8) + size(4)。
/// </summary>
public static class FrameCodec
{
    public const byte Version = 1;

    public const int HeaderSize = 16;

    /// <summary>
    /// payload 上限。**和 Android 侧一致**：超了就不该继续解析（帧头后面跟多少字节已无从得知）。
    ///
    /// 原来是 1 MiB，注释还写着「视频帧最大也就几百 KB」—— 那在 1080p30 6 Mbps 下成立，
    /// 在 4K60 50 Mbps 下就不成立了：一个 IDR 轻松超过 1 MB，表现是**链路每几秒断一次**，
    /// 而手机日志一切正常（它照发不误），断开原因看起来像「协议解析错」。
    ///
    /// 16 MiB 的依据：100 Mbps / 60fps 的平均帧是 208 KB，IDR 通常也就它的几倍；
    /// 而随机错位读进来的 4 字节长度能到 4 GB，所以这个上限该有的防护一点没少 ——
    /// 它防的是「拿一个荒唐的长度去分配缓冲」，不是「限制码率」。
    /// </summary>
    public const int MaxPayload = 16 << 20;

    /// <summary>PC → 手机：<c>CTXP</c> + version(1) + flags(1)。</summary>
    public const int HandshakeRequestSize = 6;

    /// <summary>手机 → PC：<c>CTXV</c> + version(1) + codec(1) + reserved(2) + jsonLen(4)。</summary>
    public const int HandshakeHeadSize = 12;

    public static ReadOnlySpan<byte> RequestMagic => "CTXP"u8;
    public static ReadOnlySpan<byte> ResponseMagic => "CTXV"u8;

    /// <summary>客户端能力位，握手请求第 6 字节。</summary>
    [Flags]
    public enum ClientFlags : byte
    {
        None = 0,

        /// <summary>支持控制通道。</summary>
        Control = 0x01,

        /// <summary>支持接收统计回传。</summary>
        Stats = 0x02,
    }

    public static void WriteHeader(Span<byte> dst, PacketType type, PacketFlags flags, long ptsUs, int size)
    {
        if (dst.Length < HeaderSize)
        {
            throw new ArgumentException($"帧头需要 {HeaderSize} 字节，只给了 {dst.Length}", nameof(dst));
        }

        dst[0] = (byte)type;
        dst[1] = (byte)flags;
        // dst[2..4] = reserved，恒为 0。**显式写 0** 而不是依赖调用方给的缓冲区是干净的：
        // 复用的缓冲区会把上一包的残留留在这里，将来协议启用这两个字节时就是一个诡异 bug。
        dst[2] = 0;
        dst[3] = 0;
        BinaryPrimitives.WriteInt64LittleEndian(dst[4..], ptsUs);
        BinaryPrimitives.WriteInt32LittleEndian(dst[12..], size);
    }

    public static PacketHeader ReadHeader(ReadOnlySpan<byte> src)
    {
        if (src.Length < HeaderSize)
        {
            throw new ArgumentException($"帧头需要 {HeaderSize} 字节，只给了 {src.Length}", nameof(src));
        }

        return new PacketHeader(
            (PacketType)src[0],
            (PacketFlags)src[1],
            BinaryPrimitives.ReadInt64LittleEndian(src[4..]),
            BinaryPrimitives.ReadInt32LittleEndian(src[12..]));
    }

    /// <summary>拼一条握手请求。</summary>
    public static byte[] BuildHandshakeRequest(ClientFlags flags = ClientFlags.Control | ClientFlags.Stats)
    {
        var buf = new byte[HandshakeRequestSize];
        RequestMagic.CopyTo(buf);
        buf[4] = Version;
        buf[5] = (byte)flags;
        return buf;
    }

    /// <summary>握手响应定长头。</summary>
    public readonly record struct HandshakeHead(byte Version, VideoCodec Codec, int JsonLength);

    public static HandshakeHead ReadHandshakeHead(ReadOnlySpan<byte> src)
    {
        if (src.Length < HandshakeHeadSize)
        {
            throw new ArgumentException($"握手头需要 {HandshakeHeadSize} 字节，只给了 {src.Length}", nameof(src));
        }

        if (!src[..4].SequenceEqual(ResponseMagic))
        {
            throw new InvalidDataException(
                $"握手响应魔数不对：{Convert.ToHexString(src[..4])}，期望 {Convert.ToHexString(ResponseMagic)}");
        }

        return new HandshakeHead(
            src[4],
            (VideoCodec)src[5],
            BinaryPrimitives.ReadInt32LittleEndian(src[8..]));
    }
}
