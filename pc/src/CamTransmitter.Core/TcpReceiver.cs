using System.Net.Sockets;
using System.Text;

namespace CamTransmitter.Core;

/// <summary>一个收到的帧包。<paramref name="Payload"/> 就是 MediaCodec 原样输出的 Annex-B。</summary>
public sealed record FramePacket(PacketType Type, PacketFlags Flags, long PtsUs, byte[] Payload)
{
    public bool IsKeyFrame => (Flags & PacketFlags.KeyFrame) != 0;

    /// <summary>仅对配置包有意义（见 <see cref="PacketFlags.CodecHevc"/>）。视频包上恒为 false。</summary>
    public bool IsHevc => (Flags & PacketFlags.CodecHevc) != 0;
}

/// <summary>
/// 一条连接的接收侧：握手 → 帧包读循环 → 把控制事件分派出去。
///
/// **只在一条后台线程上跑**，事件都是在那条线程上抛的。
/// 高频的 <see cref="FrameReceived"/> 刻意不做线程切换（每帧 post 一次 Dispatcher 会把 UI 线程压死），
/// 消费方（解码器）本来就该在自己的线程上干活；低频的 <see cref="ControlReceived"/>
/// 由界面层自己切到 UI 线程 —— 那只有每条命令一次，代价可以忽略。
///
/// **重连不在这里。** 断线只抛 <see cref="Disconnected"/> 并清干净自己；
/// 重连属于上层（`CamTransmitter.Adb` 的隧道监听 + App 的会话管理），
/// 因为「为什么断的」上层才知道（隧道没了？手机停了？）。
/// </summary>
public sealed class TcpReceiver : IDisposable
{
    private readonly object _writeLock = new();
    private TcpClient? _client;
    private NetworkStream? _stream;
    private Thread? _thread;
    private volatile bool _running;
    private long _seq;

    /// <summary>每条连接一次性事件：连上并握手完成。</summary>
    public event Action<HandshakeInfo>? HandshakeReceived;

    /// <summary>视频帧 / 配置包。**在后台线程上抛**，见类注释。</summary>
    public event Action<FramePacket>? FrameReceived;

    /// <summary>控制事件（<c>evt:state</c> / <c>evt:caps</c> / <c>evt:error</c>）。</summary>
    public event Action<ControlEvent>? ControlReceived;

    /// <summary>连接结束（正常关闭或出错）。<paramref name="reason"/> 是给人看的原因。</summary>
    public event Action<string>? Disconnected;

    /// <summary>最近一个配置包声明的编码格式。**解码器的初始化依据**，见 <see cref="PacketFlags.CodecHevc"/>。</summary>
    public VideoCodec? LastConfigCodec { get; private set; }

    public bool IsConnected => _running && _client?.Connected == true;

    /// <summary>
    /// 连上并握手。**同步返回**，但读循环已经起在后台线程上了。
    /// 失败时抛异常，调用方（App）负责显示和重试。
    /// </summary>
    public void Connect(string host, int port, TimeSpan timeout)
    {
        Dispose();

        var client = new TcpClient { NoDelay = true };
        try
        {
            // 超时用 Task.Wait：TcpClient 自己没有连接超时，不设的话连一个黑洞地址会挂很久
            if (!client.ConnectAsync(host, port).Wait(timeout))
            {
                throw new TimeoutException($"连接 {host}:{port} 超时（{timeout.TotalSeconds:0.#} 秒）");
            }
        }
        catch (AggregateException e) when (e.InnerException is not null)
        {
            client.Dispose();
            throw e.InnerException;
        }
        catch
        {
            client.Dispose();
            throw;
        }

        var stream = client.GetStream();
        var info = DoHandshake(stream);

        _client = client;
        _stream = stream;
        _running = true;
        LastConfigCodec = null;

        HandshakeReceived?.Invoke(info);

        _thread = new Thread(() => ReadLoop(stream)) { IsBackground = true, Name = "ct-recv" };
        _thread.Start();
    }

    private static HandshakeInfo DoHandshake(NetworkStream stream)
    {
        stream.Write(FrameCodec.BuildHandshakeRequest());

        var head = new byte[FrameCodec.HandshakeHeadSize];
        stream.ReadExactly(head);

        var parsed = FrameCodec.ReadHandshakeHead(head);
        if (parsed.Version != FrameCodec.Version)
        {
            // 不猜、不降级：版本不一致时两边的帧头布局可能不同，硬撑下去只会更难查
            throw new InvalidDataException(
                $"协议版本不一致：手机 {parsed.Version}，PC {FrameCodec.Version}");
        }

        if (parsed.JsonLength < 0 || parsed.JsonLength > FrameCodec.MaxPayload)
        {
            throw new InvalidDataException($"握手 JSON 长度非法：{parsed.JsonLength}");
        }

        var payload = new byte[parsed.JsonLength];
        stream.ReadExactly(payload);

        var info = HandshakeInfo.TryParse(Encoding.UTF8.GetString(payload))
                   ?? throw new InvalidDataException("握手 JSON 解析失败");

        return info with { CodecLabel = info.CodecLabel ?? parsed.Codec.ToString().ToLowerInvariant() };
    }

    private void ReadLoop(NetworkStream stream)
    {
        var reason = "连接已关闭";
        try
        {
            var headerBuf = new byte[FrameCodec.HeaderSize];

            while (_running)
            {
                stream.ReadExactly(headerBuf);
                var header = FrameCodec.ReadHeader(headerBuf);

                if (header.Size < 0 || header.Size > FrameCodec.MaxPayload)
                {
                    // 长度不合法就没法继续同步了：帧头后面跟多少字节已无从得知。
                    // 断开比「猜」安全 —— 猜错会一路错到底。
                    reason = $"对端报了非法的 payload 长度 {header.Size}，断开";
                    break;
                }

                var payload = new byte[header.Size];
                if (header.Size > 0)
                {
                    stream.ReadExactly(payload);
                }

                Dispatch(header, payload);
            }
        }
        catch (EndOfStreamException)
        {
            reason = "对端关闭了连接";
        }
        catch (IOException e)
        {
            reason = _running ? $"连接出错：{e.Message}" : "连接已关闭";
        }
        catch (ObjectDisposedException)
        {
            reason = "连接已关闭";
        }
        catch (Exception e)
        {
            reason = $"接收循环异常：{e.Message}";
        }

        var wasRunning = _running;
        _running = false;
        if (wasRunning)
        {
            Disconnected?.Invoke(reason);
        }
    }

    private void Dispatch(PacketHeader header, byte[] payload)
    {
        switch (header.Type)
        {
            case PacketType.Video:
                FrameReceived?.Invoke(new FramePacket(header.Type, header.Flags, header.PtsUs, payload));
                break;

            case PacketType.Config:
                // 编码格式跟着配置包走，不跟着状态 JSON 走 —— 见 PacketFlags.CodecHevc。
                LastConfigCodec = header.IsHevc ? VideoCodec.Hevc : VideoCodec.H264;
                FrameReceived?.Invoke(new FramePacket(header.Type, header.Flags, header.PtsUs, payload));
                break;

            case PacketType.Control:
                var evt = ControlEvent.TryParse(Encoding.UTF8.GetString(payload));
                if (evt is not null)
                {
                    ControlReceived?.Invoke(evt);
                }

                break;

            case PacketType.Ping:
                // 心跳是 PC 发、手机应。反过来的包说明对面把协议理解错了。不静默。
                Console.Error.WriteLine("[ct] 收到手机发来的 ping —— 方向应该是反的，已忽略");
                break;

            case PacketType.Pong:
                PongReceived?.Invoke();
                break;

            default:
                Console.Error.WriteLine($"[ct] 未知包类型 {header.Type}，已忽略");
                break;
        }
    }

    /// <summary>收到手机回的 pong。心跳往返时延靠它算。</summary>
    public event Action? PongReceived;

    // ---- 发送 ----

    /// <summary>发一条 <c>set</c>。返回这条意图的 <c>seq</c>（会原样出现在随后的 <c>evt:state</c> 里）。</summary>
    public long SendSet(SettingsPatch patch)
    {
        var seq = Interlocked.Increment(ref _seq);
        var json = $"{{\"cmd\":\"set\",\"seq\":{seq},\"settings\":{patch.ToJson()}}}";
        SendControl(json);
        return seq;
    }

    public long RequestKeyFrame()
    {
        var seq = Interlocked.Increment(ref _seq);
        SendControl($"{{\"cmd\":\"requestKeyframe\",\"seq\":{seq}}}");
        return seq;
    }

    /// <summary>发一个心跳。<c>type=3</c>，无 payload。手机回 <c>type=4</c>。</summary>
    public void Ping() => SendPacket(FrameCodec.HeaderSize, PacketType.Ping, PacketFlags.None, 0, default);

    private void SendControl(string json)
    {
        var body = Encoding.UTF8.GetBytes(json);
        SendPacket(FrameCodec.HeaderSize + body.Length, PacketType.Control, PacketFlags.None, 0, body);
    }

    private void SendPacket(int totalSize, PacketType type, PacketFlags flags, long ptsUs, ReadOnlySpan<byte> body)
    {
        var stream = _stream;
        if (stream is null) return;

        // 写侧要串行：键盘上拖一下滑块能连着发好几条，两条命令交错进同一个 socket
        // 会让手机那边读到半条 JSON，直接回 BAD_JSON。
        var packet = new byte[totalSize];
        FrameCodec.WriteHeader(packet, type, flags, ptsUs, body.Length);
        body.CopyTo(packet.AsSpan(FrameCodec.HeaderSize));

        lock (_writeLock)
        {
            try
            {
                stream.Write(packet);
            }
            catch (Exception e) when (e is IOException or ObjectDisposedException)
            {
                // 写失败就是断了。读循环那边会先一步抛 Disconnected，这里不重复报。
                _running = false;
            }
        }
    }

    public void Dispose()
    {
        _running = false;

        try
        {
            _stream?.Dispose();
        }
        catch (Exception)
        {
            // 关流本身就可能在报错路径上被调用，吞掉
        }

        _client?.Dispose();
        _stream = null;
        _client = null;

        // 读循环靠 socket 被关掉解除阻塞。它可能正好就是当前线程，不能 join 自己。
        var t = _thread;
        if (t is not null && t != Thread.CurrentThread)
        {
            t.Join(TimeSpan.FromSeconds(1));
        }

        _thread = null;
        GC.SuppressFinalize(this);
    }
}
