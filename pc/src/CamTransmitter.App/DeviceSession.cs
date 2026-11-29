using CamTransmitter.Adb;
using CamTransmitter.Core;

namespace CamTransmitter.App;

/// <summary>整条链路的当前阶段。比 <see cref="TunnelStatus"/> 多出「隧道好了但手机还没开始推流」这一级。</summary>
public enum SessionState
{
    Idle,
    NoAdb,
    NoDevice,
    DeviceNotReady,
    Ambiguous,

    /// <summary>用户刚换了设备，隧道还没换过去。正常是一瞬间的事。</summary>
    Switching,

    /// <summary>隧道已就位，但连上去没人应答 —— 手机上多半还没点「开始」。</summary>
    WaitingForPhone,

    /// <summary>握手完成，正在收流。</summary>
    Connected,

    Error,
}

public sealed record SessionStatus(SessionState State, string Message)
{
    public bool IsConnected => State == SessionState.Connected;
}

/// <summary>
/// 把 <see cref="AdbTunnel"/> 和 <see cref="TcpReceiver"/> 串成一条自愈的链路。
///
/// **为什么需要一个监督循环，而不是「隧道好了就连」：**
/// 隧道的状态和「能不能收到流」是两件事。`adb forward` 在手机上没人监听时
/// **照样本地接受连接**（adb.exe 自己 accept 了），然后立刻关掉 —— 于是现象是
/// 「握手中途断了」而不是「connection refused」。而手机 App 没点「开始」是这个项目里
/// 最常见的一种状态（先开 PC 端、再去手机上点，或者手机重启过）。
/// 所以：隧道 Ready 只是「可以试着连了」，连不上就退到 <see cref="SessionState.WaitingForPhone"/>
/// 并**持续重试**。没有这个循环，用户会看到「已连接」但其实什么都不会发生。
///
/// 同理，隧道掉了要主动把 receiver 拆掉 —— 否则会抱着一条已经死掉的 socket 等下去。
/// </summary>
public sealed class DeviceSession : IAsyncDisposable
{
    private readonly object _gate = new();
    private readonly CancellationTokenSource _cts = new();

    /// <summary>用户选的设备。null = 自动。见 <see cref="SelectDevice"/>。</summary>
    private string? _preferredSerial;

    private AdbClient? _adb;
    private AdbTunnel? _tunnel;
    private TcpReceiver? _receiver;
    private Task? _loop;
    private SessionStatus _last = new(SessionState.Idle, "未启动");

    public DeviceSession(string? preferredSerial = null) =>
        Volatile.Write(ref _preferredSerial, preferredSerial);

    /// <summary>状态变化时触发。**在后台线程上抛**。</summary>
    public event Action<SessionStatus>? StatusChanged;

    /// <summary>adb 看到的设备列表变化时触发。**在后台线程上抛。**</summary>
    public event Action<IReadOnlyList<AdbDevice>>? DevicesChanged;

    /// <summary>最近一次 <c>adb devices</c> 的结果；隧道还没开始跑时是空的。</summary>
    public IReadOnlyList<AdbDevice> Devices => _tunnel?.Devices ?? [];

    /// <summary>
    /// 换一台设备。<paramref name="serial"/> 为 null 表示回到「自动」（唯一一台可用设备）。
    ///
    /// 两件事必须一起做，缺哪个都会表现为「切换没生效」：
    ///
    /// 1. **立刻把 receiver 拆掉。** 已经建好的那条 socket 是通向**旧**手机的一条活连接，
    ///    换掉 <c>adb forward</c> 规则并不会把它弄断 —— 不拆的话画面会继续来自上一台。
    /// 2. 告诉隧道。隧道会把旧的转发规则也换掉（见 <c>AdbTunnel.EnsureForwardAsync</c>）。
    /// </summary>
    public void SelectDevice(string? serial)
    {
        Volatile.Write(ref _preferredSerial, serial);

        lock (_gate) DropReceiver();

        _tunnel?.Prefer(serial);
    }

    /// <summary>
    /// <c>adb connect &lt;主机&gt;:&lt;端口&gt;</c>：把一台无线调试的手机拉进设备列表。
    ///
    /// 这是界面上那个「连接」按钮的后端，也是**唯一**能连上手机的路 —— 这台机器上
    /// <c>adb mdns services</c> 永远是空的（手机的 mDNS 公告过不来），所以只能手填地址。
    ///
    /// ⚠️ <b><see cref="_adb"/> 是 <see cref="Start"/> 里的循环线程才赋值的</b>，
    /// 而那个输入框从窗口一出现就能点 —— 所以这里必须自己 <c>Locate()</c> 一次，
    /// 否则最早期的一次点击就是个 NullReferenceException。
    ///
    /// ⚠️ 返回值的 <see cref="AdbResult.Ok"/> <b>不能用来判成功</b>（连不上时 adb 也返回 0），
    /// 见 <c>AdbClient.ConnectAsync</c>。
    /// </summary>
    public async Task<AdbResult> ConnectAsync(string target, CancellationToken ct = default)
    {
        // 不往 _adb 字段里写：那是循环线程的地盘，而且 Locate() 是确定性的，
        // 两边各拿一个等价的对象没有任何问题。找不到就如实说找不到。
        var adb = _adb ?? AdbClient.Locate();
        if (adb is null)
        {
            return new AdbResult(1, "", "找不到 adb.exe —— 这台机器上没法连接。");
        }

        var result = await adb.ConnectAsync(target, ct).ConfigureAwait(false);

        // 立刻重拍一次设备列表，别让用户等满那一拍 2 秒 —— 他刚点了按钮，
        // 界面没反应就会被当成没连上。
        _tunnel?.Nudge();

        return result;
    }

    /// <summary>连上并握手完成。一条连接一次。</summary>
    public event Action<HandshakeInfo>? Handshake;

    /// <summary><c>evt:state</c> —— 唯一的状态来源。**在接收线程上抛**。</summary>
    public event Action<StateEvent>? StateChanged;

    /// <summary><c>evt:caps</c> —— 换镜头后能力表变了。</summary>
    public event Action<CameraCapabilities>? CapsChanged;

    /// <summary>手机报的错（<c>evt:error</c>）。</summary>
    public event Action<ControlEvent.Error>? ErrorReported;

    /// <summary>原始帧包。**在接收线程上抛，且不切线程** —— 解码器该在自己的线程上消费。</summary>
    public event Action<FramePacket>? FrameReceived;

    public SessionStatus Status => Volatile.Read(ref _last);

    /// <summary>当前选中的设备 serial。null = 自动（唯一一台可用设备）。</summary>
    public string? SelectedSerial => Volatile.Read(ref _preferredSerial);

    public void Start()
    {
        if (_loop is not null) return;
        _loop = Task.Run(() => LoopAsync(_cts.Token));
    }

    private async Task LoopAsync(CancellationToken ct)
    {
        _adb = AdbClient.Locate();
        if (_adb is null)
        {
            // 说清楚我们**找过哪儿**。只写「找不到 adb」的话，用户会以为是自己没装，
            // 而实际上更常见的是装了但没设 ANDROID_HOME —— 两者的下一步动作完全不同。
            Publish(new SessionStatus(SessionState.NoAdb,
                "找不到 adb.exe。找过：PATH、ANDROID_HOME / ANDROID_SDK_ROOT" +
                "（含注册表里那份）、%LOCALAPPDATA%\\Android\\Sdk。" +
                "装 platform-tools 后把它的目录加进 PATH，或设好 ANDROID_HOME。"));
            return;
        }

        _tunnel = new AdbTunnel(
            _adb, Volatile.Read(ref _preferredSerial), 27183, 27183, TimeSpan.FromSeconds(2));

        // 界面上的设备列表完全由隧道这次轮询喂 —— 不为它单开一条 adb 轮询。
        _tunnel.DevicesChanged += devices => DevicesChanged?.Invoke(devices);
        _tunnel.Start();

        while (!ct.IsCancellationRequested)
        {
            try
            {
                await TickAsync(ct).ConfigureAwait(false);
            }
            catch (OperationCanceledException)
            {
                break;
            }
            catch (Exception e)
            {
                Publish(new SessionStatus(SessionState.Error, e.Message));
            }

            try
            {
                await Task.Delay(TimeSpan.FromMilliseconds(500), ct).ConfigureAwait(false);
            }
            catch (OperationCanceledException)
            {
                break;
            }
        }

        Publish(new SessionStatus(SessionState.Idle, "已停止"));
    }

    private async Task TickAsync(CancellationToken ct)
    {
        var tunnel = _tunnel!;
        var status = tunnel.Status;

        lock (_gate)
        {
            if (!status.IsReady)
            {
                // 隧道没了，抱着的 socket 一定也没意义了。先拆干净再报状态。
                DropReceiver();
                Publish(MapTunnel(tunnel, status));
                return;
            }
        }

        // 用户刚选了另一台、而隧道的下一拍还没跑完时，隧道报的 Ready 仍然是**旧设备**的。
        // 这道闸就是为那一小段窗口存在的：不加的话监督循环（500ms 一圈）会有一拍踩进去，
        // 连上刚被换掉的那台，画面看起来像「切换没生效」甚至「切一半」。
        var preferred = Volatile.Read(ref _preferredSerial);
        if (preferred is not null && status.Device?.Serial != preferred)
        {
            lock (_gate) DropReceiver();
            Publish(new SessionStatus(SessionState.Switching, $"正在切换到 {preferred}…"));
            return;
        }

        TcpReceiver? current;
        lock (_gate) current = _receiver;

        if (current is { IsConnected: true })
        {
            Publish(new SessionStatus(SessionState.Connected, status.Message));
            return;
        }

        // 隧道 Ready 但还没连上（或者连上过又断了）—— 试一次。
        await TryConnectAsync(status, ct).ConfigureAwait(false);
    }

    private async Task TryConnectAsync(TunnelStatus tunnelStatus, CancellationToken ct)
    {
        var receiver = new TcpReceiver();
        receiver.HandshakeReceived += info =>
        {
            Handshake?.Invoke(info);
            Publish(new SessionStatus(SessionState.Connected, tunnelStatus.Message));
        };
        receiver.FrameReceived += pkt => FrameReceived?.Invoke(pkt);
        receiver.ControlReceived += evt =>
        {
            switch (evt)
            {
                case ControlEvent.State s: StateChanged?.Invoke(s.Value); break;
                case ControlEvent.Caps c: CapsChanged?.Invoke(c.Value); break;
                case ControlEvent.Error e: ErrorReported?.Invoke(e); break;
                case ControlEvent.Unknown u:
                    Console.Error.WriteLine($"[ct] 手机发来认不出的控制事件：{u.Name}");
                    break;
            }
        };
        receiver.Disconnected += reason =>
        {
            // 在读线程上抛。这里只负责把引用清掉，重连交给监督循环 ——
            // 在这儿直接重连会在旧线程里套出新线程，越叠越深。
            lock (_gate)
            {
                if (ReferenceEquals(_receiver, receiver)) _receiver = null;
            }

            Console.Error.WriteLine($"[ct] 断开：{reason}");
        };

        try
        {
            // Connect 是同步阻塞的（最长 5 秒）。跑在监督循环自己的任务上，不占用界面线程。
            await Task.Run(() =>
            {
                if (!ct.IsCancellationRequested) receiver.Connect("127.0.0.1", 27183, TimeSpan.FromSeconds(5));
            }, ct).ConfigureAwait(false);
        }
        catch (OperationCanceledException)
        {
            receiver.Dispose();
            throw;
        }
        catch (Exception e)
        {
            receiver.Dispose();

            // 「连不上」在用户先把 PC 端打开、再去手机上点开始时是**正常**状态，不是错误。
            // 文案上要说清下一步做什么，否则用户会以为软件坏了。
            Publish(new SessionStatus(SessionState.WaitingForPhone,
                $"隧道已就位，等手机开始推流 —— {e.Message}"));
            await Task.Delay(TimeSpan.FromSeconds(1), CancellationToken.None).ConfigureAwait(false);
            return;
        }

        lock (_gate)
        {
            if (ct.IsCancellationRequested)
            {
                receiver.Dispose();
                return;
            }

            DropReceiver();
            _receiver = receiver;
        }
    }

    private static SessionStatus MapTunnel(AdbTunnel tunnel, TunnelStatus s) => s.State switch
    {
        TunnelState.NoDevice => new SessionStatus(SessionState.NoDevice, s.Message),
        TunnelState.DeviceNotReady => new SessionStatus(SessionState.DeviceNotReady, s.Message),
        TunnelState.Ambiguous => new SessionStatus(SessionState.Ambiguous, s.Message),
        TunnelState.Error => new SessionStatus(SessionState.Error, s.Message),
        TunnelState.Stopped => new SessionStatus(SessionState.Idle, s.Message),
        _ => new SessionStatus(SessionState.WaitingForPhone, s.Message),
    };

    // ---- 发命令 ----

    private TcpReceiver? Connected
    {
        get
        {
            lock (_gate) return _receiver is { IsConnected: true } r ? r : null;
        }
    }

    /// <summary>发一条 <c>set</c>。没连上时返回 null（静默丢弃 —— 界面本来就该是禁用的）。</summary>
    public long? Send(SettingsPatch patch) => Connected?.SendSet(patch);

    public long? RequestKeyFrame() => Connected?.RequestKeyFrame();

    private void DropReceiver()
    {
        // 调用方已经持有 _gate
        _receiver?.Dispose();
        _receiver = null;
    }

    private void Publish(SessionStatus status)
    {
        var previous = Interlocked.Exchange(ref _last, status);
        if (previous != status) StatusChanged?.Invoke(status);
    }

    public async ValueTask DisposeAsync()
    {
        await _cts.CancelAsync().ConfigureAwait(false);

        lock (_gate) DropReceiver();

        if (_tunnel is not null) await _tunnel.DisposeAsync().ConfigureAwait(false);

        if (_loop is not null)
        {
            try
            {
                await _loop.ConfigureAwait(false);
            }
            catch (OperationCanceledException)
            {
                // 正常退出路径
            }
        }

        _cts.Dispose();
    }
}
