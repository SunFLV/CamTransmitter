using System.Buffers.Binary;
using System.Collections.Concurrent;
using System.Net;
using System.Net.Sockets;

namespace CamTransmitter.Core;

/// <summary>
/// PC 侧的 OBS 低延迟出口：把手机发来的 H.264 包转成裸 FLV over TCP。
///
/// 手机 → PC 这条自定义 TCP 本来就是全链路里延迟最低的一段；OBS 直接连
/// `tcp://127.0.0.1:27185`，不再绕手机的 RTMP 服务器，也不经过虚拟摄像头。
///
/// 只绑 **loopback**：OBS 和 PC 软件在同一台机器上。要跨机再加监听地址，
/// 但那就等于把未加密的码流暴露到局域网，默认不做。
///
/// 线程模型和手机端 FLV 出口一致：接收线程只入队，每个 OBS 连接一条写线程。
/// </summary>
public sealed class ObsFlvServer : IDisposable
{
    public const int DefaultPort = 27185;

    private readonly int _port;
    private readonly Action? _requestKeyFrame;
    private readonly List<ObsFlvSession> _sessions = new();
    private readonly object _lock = new();

    private TcpListener? _listener;
    private Thread? _acceptThread;
    private volatile bool _running;
    private volatile bool _hevc;
    private volatile byte[]? _configRecord;

    public ObsFlvServer(int port = DefaultPort, Action? requestKeyFrame = null)
    {
        _port = port;
        _requestKeyFrame = requestKeyFrame;
    }

    /// <summary>连接数变化。跑在 accept/会话线程上，界面自己切 UI 线程。</summary>
    public event Action<int>? ViewersChanged;

    /// <summary>启动或运行中的错误，给人看。</summary>
    public event Action<string>? Error;

    public bool IsRunning => _running;

    public int ViewerCount
    {
        get
        {
            lock (_lock) return _sessions.Count(s => s.IsConnected);
        }
    }

    public void Start()
    {
        if (_running) return;
        try
        {
            var listener = new TcpListener(IPAddress.Loopback, _port);
            listener.Start();
            _listener = listener;
            _running = true;
            _acceptThread = new Thread(() => AcceptLoop(listener))
            {
                IsBackground = true,
                Name = "obs-flv-accept",
            };
            _acceptThread.Start();
        }
        catch (Exception e)
        {
            _running = false;
            _listener = null;
            Error?.Invoke($"OBS 通道监听 127.0.0.1:{_port} 失败：{e.Message}");
        }
    }

    public void Stop()
    {
        if (!_running && _listener is null) return;
        _running = false;
        try { _listener?.Stop(); } catch { /* ignore */ }
        _listener = null;

        List<ObsFlvSession> sessions;
        lock (_lock)
        {
            sessions = _sessions.ToList();
            _sessions.Clear();
        }
        foreach (var s in sessions) s.Dispose();
        ViewersChanged?.Invoke(0);
    }

    /// <summary>
    /// 接收线程调用。只做：配置包解析一次、把视频包丢进各会话队列。
    /// </summary>
    public void Submit(FramePacket packet)
    {
        if (!_running) return;

        if (packet.Type == PacketType.Config)
        {
            if (packet.IsHevc)
            {
                _hevc = true;
                _configRecord = null;
                return;
            }

            var record = H264Util.BuildConfigRecord(packet.Payload);
            if (record is null) return;

            _hevc = false;
            _configRecord = record;
            ObsFlvSession[] sessions;
            lock (_lock) sessions = _sessions.ToArray();
            foreach (var s in sessions) s.OnConfig(record);
            return;
        }

        if (packet.Type != PacketType.Video || _hevc) return;

        ObsFlvSession[] current;
        lock (_lock) current = _sessions.ToArray();
        foreach (var s in current) s.Offer(packet);
    }

    private void AcceptLoop(TcpListener listener)
    {
        while (_running)
        {
            TcpClient client;
            try
            {
                client = listener.AcceptTcpClient();
            }
            catch (SocketException)
            {
                if (!_running) break;
                continue;
            }
            catch (ObjectDisposedException)
            {
                break;
            }
            catch (Exception e)
            {
                if (!_running) break;
                Error?.Invoke($"OBS 通道 accept 失败：{e.Message}");
                continue;
            }

            var session = new ObsFlvSession(client, _configRecord, _requestKeyFrame, Remove);
            lock (_lock) _sessions.Add(session);
            session.Start();
            ViewersChanged?.Invoke(ViewerCount);
        }
    }

    private void Remove(ObsFlvSession session)
    {
        lock (_lock) _sessions.Remove(session);
        ViewersChanged?.Invoke(ViewerCount);
    }

    public void Dispose()
    {
        Stop();
    }
}

/// <summary>一条 OBS 连接：裸 FLV 字节流，没有握手、命令和 ack。</summary>
internal sealed class ObsFlvSession : IDisposable
{
    private readonly TcpClient _client;
    private readonly NetworkStream _stream;
    private readonly BlockingCollection<FramePacket> _queue;
    private readonly Action? _requestKeyFrame;
    private readonly Action<ObsFlvSession> _onClosed;
    private readonly Thread _writer;
    private readonly object _stateLock = new();

    private volatile byte[]? _config;
    private volatile bool _waitingKey = true;
    private volatile bool _needSequenceHeader = true;
    private volatile bool _closed;
    private long _basePtsUs = long.MinValue;
    private long _lastTsMs = -1;

    public ObsFlvSession(
        TcpClient client,
        byte[]? config,
        Action? requestKeyFrame,
        Action<ObsFlvSession> onClosed)
    {
        _client = client;
        _stream = client.GetStream();
        _config = config;
        _requestKeyFrame = requestKeyFrame;
        _onClosed = onClosed;
        _queue = new BlockingCollection<FramePacket>(
            new ConcurrentQueue<FramePacket>(), 3);
        _writer = new Thread(WriterLoop) { IsBackground = true, Name = "obs-flv-writer" };
    }

    public bool IsConnected => !_closed && _client.Connected;

    public void Start()
    {
        _writer.Start();
        _requestKeyFrame?.Invoke();
    }

    public void OnConfig(byte[] record)
    {
        lock (_stateLock)
        {
            _config = record;
            _needSequenceHeader = true;
            _waitingKey = true;
            ClearQueue();
        }
    }

    public void Offer(FramePacket packet)
    {
        if (_closed) return;

        if (_waitingKey && !packet.IsKeyFrame) return;

        if (_queue.TryAdd(packet))
        {
            if (packet.IsKeyFrame) _waitingKey = false;
            return;
        }

        // 落后 3 帧以上：清积压、等 IDR，绝不把旧帧慢慢喂给 OBS。
        ClearQueue();
        _waitingKey = true;
        if (packet.IsKeyFrame && _queue.TryAdd(packet))
        {
            _waitingKey = false;
        }
        else
        {
            _requestKeyFrame?.Invoke();
        }
    }

    private void ClearQueue()
    {
        while (_queue.TryTake(out _)) { }
    }

    private void WriterLoop()
    {
        try
        {
            _client.NoDelay = true;
            _client.SendBufferSize = 64 * 1024;
            WriteFlvHeader();

            while (!_closed)
            {
                if (!_queue.TryTake(out var packet, 500)) continue;
                if (packet.Type != PacketType.Video) continue;

                if (_waitingKey)
                {
                    if (!packet.IsKeyFrame) continue;
                    _waitingKey = false;
                }

                var config = _config;
                if (config is null)
                {
                    _waitingKey = true;
                    continue;
                }

                var ts = TimestampMs(packet.PtsUs);
                if (_needSequenceHeader)
                {
                    WriteTag(9, VideoSequenceHeader(config), ts);
                    _needSequenceHeader = false;
                }

                var avcc = H264Util.AnnexBToAvcc(packet.Payload);
                if (avcc is null) continue;
                WriteTag(9, VideoFrame(avcc, packet.IsKeyFrame), ts);
                _stream.Flush();
            }
        }
        catch (Exception e) when (e is IOException or ObjectDisposedException or SocketException)
        {
            if (!_closed) Console.Error.WriteLine($"[ct] OBS 通道客户端断开：{e.Message}");
        }
        catch (Exception e)
        {
            if (!_closed) Console.Error.WriteLine($"[ct] OBS 通道写线程异常：{e.Message}");
        }
        finally
        {
            Dispose();
        }
    }

    private void WriteFlvHeader()
    {
        Span<byte> header = stackalloc byte[13];
        header[0] = (byte)'F';
        header[1] = (byte)'L';
        header[2] = (byte)'V';
        header[3] = 1;
        header[4] = 0x01;       // video only
        header[8] = 9;          // data offset
        // header[5..7] = 0；header[9..12] = PreviousTagSize0 = 0
        _stream.Write(header);
        _stream.Flush();
    }

    private void WriteTag(int type, byte[] payload, long tsMs)
    {
        Span<byte> head = stackalloc byte[11];
        head[0] = (byte)type;
        head[1] = (byte)((payload.Length >> 16) & 0xFF);
        head[2] = (byte)((payload.Length >> 8) & 0xFF);
        head[3] = (byte)(payload.Length & 0xFF);
        head[4] = (byte)((tsMs >> 16) & 0xFF);
        head[5] = (byte)((tsMs >> 8) & 0xFF);
        head[6] = (byte)(tsMs & 0xFF);
        head[7] = (byte)((tsMs >> 24) & 0xFF);
        // head[8..10] = StreamID = 0

        _stream.Write(head);
        _stream.Write(payload);

        Span<byte> prev = stackalloc byte[4];
        BinaryPrimitives.WriteInt32BigEndian(prev, 11 + payload.Length);
        _stream.Write(prev);
    }

    private static byte[] VideoSequenceHeader(byte[] record)
    {
        var output = new byte[5 + record.Length];
        output[0] = 0x17; // keyframe + AVC
        output[1] = 0;    // AVCPacketType = sequence header
        record.CopyTo(output, 5);
        return output;
    }

    private static byte[] VideoFrame(byte[] avcc, bool keyFrame)
    {
        var output = new byte[5 + avcc.Length];
        output[0] = keyFrame ? (byte)0x17 : (byte)0x27;
        output[1] = 1;    // AVCPacketType = NALU
        avcc.CopyTo(output, 5);
        return output;
    }

    private long TimestampMs(long ptsUs)
    {
        if (_basePtsUs == long.MinValue) _basePtsUs = ptsUs;
        var rel = ptsUs - _basePtsUs;
        var ms = rel <= 0 ? 0 : rel / 1000;
        var mono = ms <= _lastTsMs ? _lastTsMs + 1 : ms;
        _lastTsMs = mono;
        return mono & 0xFFFFFFFFL;
    }

    public void Dispose()
    {
        if (_closed) return;
        _closed = true;
        try { _queue.CompleteAdding(); } catch { /* ignore */ }
        try { _client.Close(); } catch { /* ignore */ }
        _onClosed(this);
    }
}
