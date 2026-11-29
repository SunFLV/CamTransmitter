namespace CamTransmitter.Adb;

/// <summary>隧道的当前状况。</summary>
public enum TunnelState
{
    /// <summary>还没开始，或者已经停了。</summary>
    Stopped,

    /// <summary>一台可用设备都没有。</summary>
    NoDevice,

    /// <summary>设备在，但不是 <c>device</c> 状态（<c>offline</c> / <c>unauthorized</c>）。</summary>
    DeviceNotReady,

    /// <summary>有不止一台可用设备，而用户没指定用哪台。</summary>
    Ambiguous,

    /// <summary>转发规则已就位。</summary>
    Ready,

    /// <summary>adb 调用本身失败了。</summary>
    Error,
}

public sealed record TunnelStatus(TunnelState State, string Message, AdbDevice? Device)
{
    public bool IsReady => State == TunnelState.Ready;
}

/// <summary>
/// 守着一条 <c>adb forward</c> 隧道。
///
/// **核心约定：绝不假设隧道还在。** adb 的转发规则会在设备重插、adbd 重启、
/// 或者 PC 侧 adb server 被别的工具杀掉之后**静默失效** —— 没有任何通知，
/// 而现象是「手机还在推流，PC 就是连不上」。所以这里不是「建一次就完事」，
/// 而是周期性校验规则真的存在，不在就重发。
///
/// 用轮询而不是 <c>adb track-devices</c>：track-devices 是长连接流式协议，
/// 要在 PC 侧做增量解析和断流恢复，而这里 2 秒的延迟完全够用
/// （规则失效后最坏晚 2 秒恢复，用户感知不到）。收益不匹配那份复杂度。
///
/// 2 秒这个数字对**用户操作**不适用 —— 换设备（<see cref="Prefer"/>）要立刻生效，
/// 所以轮询的等待是可被打断的，不是死睡 2 秒。
/// </summary>
public sealed class AdbTunnel : IAsyncDisposable
{
    private readonly AdbClient _adb;
    private readonly int _localPort;
    private readonly int _remotePort;
    private readonly TimeSpan _pollInterval;
    private readonly CancellationTokenSource _cts = new();

    /// <summary>
    /// 用户指定的设备。null = 自动（唯一一台可用设备）。
    ///
    /// **不用 <c>volatile</c> 修饰**：那样就没法按 <c>ref</c> 传给 <see cref="Volatile"/>，
    /// 而这里两样都得要。可见性完全靠 <c>Volatile.Read/Write</c> 保证。
    /// </summary>
    private string? _preferredSerial;

    /// <summary>
    /// 用来把等待中的轮询立刻叫醒（见 <see cref="Prefer"/>）。
    /// 上限是 <c>int.MaxValue</c>，不会 Release 到溢出。
    /// </summary>
    private readonly SemaphoreSlim _nudge = new(0);

    private IReadOnlyList<AdbDevice> _devices = [];
    private Task? _loop;
    private TunnelStatus _last = new(TunnelState.Stopped, "未启动", null);

    public AdbTunnel(
        AdbClient adb,
        string? preferredSerial,
        int localPort,
        int remotePort,
        TimeSpan? pollInterval = null)
    {
        _adb = adb;
        Volatile.Write(ref _preferredSerial, preferredSerial);
        _localPort = localPort;
        _remotePort = remotePort;
        _pollInterval = pollInterval ?? TimeSpan.FromSeconds(2);
    }

    /// <summary>状态变化时触发。**在后台线程上抛**，界面层自己切到 UI 线程。</summary>
    public event Action<TunnelStatus>? StatusChanged;

    /// <summary>adb 看到的设备列表变化时触发。**在后台线程上抛。**</summary>
    public event Action<IReadOnlyList<AdbDevice>>? DevicesChanged;

    public TunnelStatus Status => Volatile.Read(ref _last);

    /// <summary>最近一次 <c>adb devices</c> 的结果。</summary>
    public IReadOnlyList<AdbDevice> Devices => Volatile.Read(ref _devices);

    /// <summary>
    /// 换一台设备，并且**立刻**生效。
    ///
    /// 不能只写字段等下一拍：轮询间隔是 2 秒，而 2 秒是「转发规则掉了自己恢复」
    /// 能接受的延迟，不是「用户刚点了这个下拉框」能接受的。所以顺手叫醒轮询。
    /// </summary>
    public void Prefer(string? serial)
    {
        Volatile.Write(ref _preferredSerial, serial);

        // 叫醒轮询的那套逻辑和 Nudge() 是同一件事，只在那边写一遍。
        Nudge();
    }

    /// <summary>
    /// 叫醒轮询，别的什么都不做。
    ///
    /// 给「刚刚 adb connect 上一台新设备」用：那件事发生在我们之外（adb 自己改了设备表），
    /// 隧道下一拍才会看见它 —— 而那一拍最多要等满 2 秒。用户点了「连接」却要等两秒
    /// 界面才动，看起来就像没连上。
    ///
    /// 和设备策略无关，所以**不如** <see cref="Prefer"/>：不换设备、不改偏好，
    /// 只是把「看一眼现在有什么」提前。
    /// </summary>
    public void Nudge()
    {
        try
        {
            _nudge.Release();
        }
        catch (ObjectDisposedException)
        {
            // 已经 Dispose 了（窗口正在关）。没人在等这一拍，叫醒失败无所谓。
        }
    }

    /// <summary>已就位时，PC 侧该连的地址。</summary>
    public string Endpoint => $"127.0.0.1:{_localPort}";

    public void Start()
    {
        if (_loop is not null) return;
        _loop = Task.Run(() => LoopAsync(_cts.Token));
    }

    private async Task LoopAsync(CancellationToken ct)
    {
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
                Publish(new TunnelStatus(TunnelState.Error, e.Message, null));
            }

            try
            {
                // 用信号量而不是 Task.Delay：Prefer() 里 Release() 一次就能提前醒。
                // 超时到了返回 false，和睡满是一样的效果，不用分开处理。
                await _nudge.WaitAsync(_pollInterval, ct).ConfigureAwait(false);
            }
            catch (OperationCanceledException)
            {
                break;
            }
        }

        Publish(new TunnelStatus(TunnelState.Stopped, "已停止", null));
    }

    private async Task TickAsync(CancellationToken ct)
    {
        var devices = await _adb.DevicesAsync(ct).ConfigureAwait(false);
        UpdateDevices(devices);

        var preferred = Volatile.Read(ref _preferredSerial);
        var device = AdbClient.Pick(devices, preferred);

        if (device is null)
        {
            // 「没设备」有三种，用户动作完全不同，不能混成一句话：
            //   指定了但不在列表里 → 去看看那台怎么了（和「去插线」不是一回事）
            //   一台都没有            → 去插线
            //   有多台但没指定        → 去界面上选一台
            if (preferred is not null)
            {
                Publish(new TunnelStatus(
                    TunnelState.NoDevice,
                    $"选定的设备 {preferred} 不在 adb 列表里 —— 掉线了？还是换个 adb 端口连上了（序列号会变）？",
                    null));
                return;
            }

            var usable = devices.Count(d => d.IsUsable);
            Publish(usable > 1
                ? new TunnelStatus(TunnelState.Ambiguous,
                    $"有 {usable} 台设备可用，请用「设备」下拉框指定用哪一台", null)
                : new TunnelStatus(TunnelState.NoDevice, "没有检测到设备", null));
            return;
        }

        if (!device.IsUsable)
        {
            Publish(new TunnelStatus(
                TunnelState.DeviceNotReady,
                device.State switch
                {
                    "unauthorized" => $"{device.Serial} 还没授权 —— 在手机上点「允许 USB 调试」",
                    "offline" => $"{device.Serial} 处于 offline —— 试试重新插拔数据线",
                    _ => $"{device.Serial} 状态是 {device.State}",
                },
                device));
            return;
        }

        // 设备可用 ≠ 隧道还在。这一步才是「绝不假设」的落点。
        if (!await EnsureForwardAsync(device, ct).ConfigureAwait(false))
        {
            return;
        }

        Publish(new TunnelStatus(
            TunnelState.Ready,
            $"{device} ⇄ {Endpoint}",
            device));
    }

    /// <summary>
    /// 保证「PC 的 <c>_localPort</c> ⇄ <paramref name="device"/> 的 <c>_remotePort</c>」这条规则在。
    /// 不在就建，建失败时把原因报出去并返回 false。
    ///
    /// **建之前要先清掉别的设备占着同一个本地端口的那条规则。** <c>adb forward</c> 的
    /// 本地监听在 PC 侧是唯一的：从 A 换到 B 时不删 A 那条，B 的规则会因为端口被占直接失败，
    /// 而 adb 给的报错是那句没头没脑的 `cannot bind to 127.0.0.1:27183: No error` ——
    /// 看到它基本猜不到是「另一台手机的旧规则还挂着」。
    /// </summary>
    private async Task<bool> EnsureForwardAsync(AdbDevice device, CancellationToken ct)
    {
        var forwards = await _adb.ForwardsAsync(ct).ConfigureAwait(false);

        var mine = forwards.Any(f => f.Serial == device.Serial && f.LocalPort == _localPort);
        if (mine) return true;

        foreach (var stale in forwards.Where(f => f.LocalPort == _localPort && f.Serial != device.Serial))
        {
            // 失败不拦：那条规则对应的设备可能已经不在了，adb 会顺手把它清掉。
            // 真清不掉的话下面建规则时会失败，报错信息里会有真原因。
            await _adb.RemoveForwardAsync(stale.Serial, _localPort, ct).ConfigureAwait(false);
        }

        var result = await _adb
            .ForwardAsync(device.Serial, _localPort, _remotePort, ct)
            .ConfigureAwait(false);

        if (result.Ok) return true;

        Publish(new TunnelStatus(
            TunnelState.Error,
            $"建立转发失败：{result.Error}",
            device));
        return false;
    }

    /// <summary>
    /// 只在列表**内容**真的变了的时候抛事件。
    ///
    /// 必须按内容比，不能按引用：每 2 秒轮询一次，每次都新建一个 List，
    /// 引用比较的话就是「每 2 秒状态变一次」，一路传到界面层的断线处理，
    /// 症状是画面每 2 秒闪一下。
    /// </summary>
    private void UpdateDevices(IReadOnlyList<AdbDevice> devices)
    {
        var previous = Volatile.Read(ref _devices);
        if (previous.Count == devices.Count && previous.SequenceEqual(devices)) return;

        Volatile.Write(ref _devices, devices);
        DevicesChanged?.Invoke(devices);
    }

    /// <summary>
    /// 只在状态真的变了的时候抛事件。轮询每 2 秒一次，无脑抛会把界面刷爆
    /// （而且会让「状态稳定」和「在反复抖动」看起来一模一样）。
    /// </summary>
    private void Publish(TunnelStatus status)
    {
        var previous = Interlocked.Exchange(ref _last, status);
        if (previous != status)
        {
            StatusChanged?.Invoke(status);
        }
    }

    public async ValueTask DisposeAsync()
    {
        await _cts.CancelAsync().ConfigureAwait(false);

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

        // 循环真的退干净了才拆信号量。早一步会撞上「循环正卡在 WaitAsync 里」，
        // 那是个 ObjectDisposedException，而且没人接。
        _nudge.Dispose();
        _cts.Dispose();
    }
}
