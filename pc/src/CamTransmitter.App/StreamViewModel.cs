using System.Collections.ObjectModel;
using System.ComponentModel;
using System.Runtime.CompilerServices;
using System.Windows.Threading;
using CamTransmitter.Core;

namespace CamTransmitter.App;

public sealed record SizeOption(int W, int H)
{
    public string Label => $"{W}×{H} · {AspectLabel(W, H)}";

    /// <summary>
    /// 化简后的宽高比。和手机端 <c>SettingsDialogController.sizeLabel</c> 用同一套规则 ——
    /// 两边对同一份 caps 的解释必须一致，否则用户会在两个界面上看到同一个尺寸有两种写法。
    /// </summary>
    private static string AspectLabel(int w, int h)
    {
        if (w <= 0 || h <= 0) return "?";
        var g = Gcd(w, h);
        var sw = w / g;
        var sh = h / g;
        // 16:9 / 4:3 这种小整数比一眼认得出；化简完还是大数的（如 20:11）改用小数更好读
        return sw <= 32 && sh <= 32 ? $"{sw}:{sh}" : $"{(double)w / h:0.00}:1";
    }

    private static int Gcd(int a, int b)
    {
        while (b != 0) (a, b) = (b, a % b);
        return a;
    }
}

public sealed record FpsOption(int Value)
{
    public string Label => $"{Value} fps";
}

/// <summary>镜头下拉项。<see cref="PhysicalId"/> 为 null 表示逻辑摄像头（多摄自动切换）。</summary>
public sealed record LensOption(string? PhysicalId, string Label);

public sealed record StabOption(int Value, string Label);

public sealed record AfOption(int Value, string Label);

/// <summary>
/// 设置面板的全部状态。
///
/// **铁律：界面上的值只来自 <c>evt:state</c>，从不乐观更新。**
/// 用户动一下控件 → 只发一条 <c>set</c> → 等手机把**真实生效值**广播回来 → 才改显示。
/// 被钳制的情况（要 24fps 而设备只有 25）因此会自己变回 25，用户立刻看得见，
/// 而不是界面显示 24、实际在跑 25 这种没人能发现的谎报。
///
/// 代价是连续控件（滑块）不能「不乐观更新」—— 拖动的过程中拇指位置必须跟手，
/// 所以滑块是唯一双向绑定的东西。它靠 <see cref="IsApplying"/> 区分
/// 「用户在拖」和「手机回灌」，并且用 150ms 防抖把一次拖动收敛成一条命令。
/// </summary>
public sealed class StreamViewModel : INotifyPropertyChanged
{
    // 和 Android 的 StreamSettings 共用同一组边界。PC 端自己放宽没用 ——
    // 手机那边会钳制，界面上表现为「拖过去自己弹回来」。
    private const int MinBitrate = 1_000_000;
    private const int MaxBitrate = 100_000_000;
    private const int BitrateStep = 500_000;

    // 滑块的边界绑到这儿，而不是写死在 XAML 里。写死过两份的话，
    // 改常量时漏掉 XAML 那一份，症状是「手机能到 100M，PC 的滑块拖到头只有 20M」。
    public double BitrateSliderMin => MinBitrate;
    public double BitrateSliderMax => MaxBitrate;
    public double BitrateSliderStep => BitrateStep;

    private readonly DispatcherTimer _debounce;
    private SettingsPatch _pending = new();

    public StreamViewModel()
    {
        _debounce = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(150) };
        _debounce.Tick += (_, _) => Flush();
    }

    /// <summary>用户改了设置。界面层负责发出去（没连上时丢掉）。</summary>
    public event Action<SettingsPatch>? PatchRequested;

    public event PropertyChangedEventHandler? PropertyChanged;

    /// <summary>界面层在控件的变更回调里先问这个 —— 为 true 说明是回灌，不要发命令。</summary>
    public bool IsApplying { get; private set; }

    // ---- 连接状态 ----

    private SessionState _sessionState = SessionState.Idle;
    public SessionState SessionState
    {
        get => _sessionState;
        private set
        {
            if (Set(ref _sessionState, value))
            {
                OnPropertyChanged(nameof(CanEdit));
            }
        }
    }

    private string _statusText = "未启动";
    public string StatusText { get => _statusText; private set => Set(ref _statusText, value); }

    private string _deviceText = "—";
    public string DeviceText { get => _deviceText; private set => Set(ref _deviceText, value); }

    /// <summary>握手拿到的编码格式。HDR 开着时这里应该是 h265。</summary>
    private string _codecText = "—";
    public string CodecText { get => _codecText; private set => Set(ref _codecText, value); }

    /// <summary>最近一次请求的回执。手机拒绝时会在这里留下原因。</summary>
    private string _lastResult = "";
    public string LastResult { get => _lastResult; private set => Set(ref _lastResult, value); }

    /// <summary>
    /// 「连上了，但一个包都没来」。
    ///
    /// 单独一个字段而不是并进 <see cref="SessionState"/>：链路状态和画面状态是两件事，
    /// 混在一起会让「TCP 好好的」和「有画面」变成同一个概念 ——
    /// 而这个开关存在的原因恰恰是这两件事会分家（手机报着推流中，外面一个字节都没有）。
    /// </summary>
    private bool _stalled;

    /// <summary>由界面那条每秒的统计定时器驱动（它手上有 <c>PreviewRenderer</c> 的收包时刻）。</summary>
    public void SetStalled(bool stalled)
    {
        if (Set(ref _stalled, stalled)) RecomputeStatusText();
    }

    /// <summary>
    /// 链路状态。**状态的文案映射放在这里而不是界面层** ——
    /// 界面层只画点、放字，不该知道「WaitingForPhone 该说成什么」。
    /// </summary>
    public void ApplySessionStatus(SessionStatus status)
    {
        SessionState = status.State;
        DeviceText = status.Message;

        // 链路断了就没什么「正在推流」可言了。IsLive 平时由 evt:state 驱动，
        // 但断线之后不会再有 evt:state 来纠正它 —— 不在这里清掉，界面会一直
        // 挂着「推流中」，而实际上早就断了。
        if (status.State != SessionState.Connected)
        {
            IsLive = false;
            _stalled = false;
        }

        RecomputeStatusText();
    }

    /// <summary>
    /// 由 <see cref="SessionState"/> 和 <see cref="_stalled"/> 一起决定。
    ///
    /// 「已连接」和「有画面」分开写出来，是因为这台设备上真出现过后者不成立而前者成立
    /// （折叠态 HAL 卡住，TCP 一切正常）。两种情况在界面上必须长得不一样，
    /// 否则用户看到一个绿点就去查网络了，而问题在相机。
    /// </summary>
    private void RecomputeStatusText()
    {
        StatusText = _stalled
            ? "已连接，但没有画面"
            : SessionState switch
            {
                SessionState.Connected => "已连接",
                SessionState.WaitingForPhone => "等手机开始推流",
                SessionState.NoAdb => "找不到 adb",
                SessionState.NoDevice => "没有设备",
                SessionState.DeviceNotReady => "设备未就绪",
                SessionState.Ambiguous => "有多台设备",
                SessionState.Switching => "正在切换设备",
                SessionState.Error => "出错",
                _ => "未启动",
            };
    }

    public void SetDeviceLabel(string text) => DeviceText = text;

    public void SetCodecLabel(string text) => CodecText = $"编码 {text}";

    public bool CanEdit => SessionState == SessionState.Connected;

    /// <summary>手机那边正在推流（<c>evt:state</c> 的 <c>running</c>）。</summary>
    private bool _isLive;
    public bool IsLive { get => _isLive; private set { if (Set(ref _isLive, value)) OnPropertyChanged(nameof(IsLiveText)); } }

    public string IsLiveText => IsLive ? "推流中" : "已停止";

    // ---- 能力（evt:caps / 握手） ----

    public ObservableCollection<SizeOption> Sizes { get; } = [];
    public ObservableCollection<FpsOption> FpsOptions { get; } = [];
    public ObservableCollection<LensOption> Lenses { get; } = [];
    public ObservableCollection<StabOption> Stabilizations { get; } = [];
    public ObservableCollection<AfOption> AfModes { get; } = [];

    private bool _hasCaps;
    public bool HasCaps
    {
        get => _hasCaps;
        private set { if (Set(ref _hasCaps, value)) OnPropertyChanged(nameof(CapsMissingText)); }
    }

    public string CapsMissingText => "还没读到设备能力，稍等一下再试";

    public double ZoomMin { get; private set; } = 1;
    public double ZoomMax { get; private set; } = 1;
    public int ExposureMin { get; private set; }
    public int ExposureMax { get; private set; }
    public double ExposureStepEv { get; private set; }

    private bool _hdrAvailable;
    public bool HdrAvailable { get => _hdrAvailable; private set => Set(ref _hdrAvailable, value); }

    // ---- 当前生效值（只由 evt:state 写） ----

    private SizeOption? _size;
    public SizeOption? Size { get => _size; private set => Set(ref _size, value); }

    private FpsOption? _fps;
    public FpsOption? Fps { get => _fps; private set => Set(ref _fps, value); }

    // 滑块是唯一双向的：拖动时拇指必须跟手。
    private int _bitrate = 6_000_000;
    public int Bitrate
    {
        get => _bitrate;
        set
        {
            if (!Set(ref _bitrate, value)) return;
            OnPropertyChanged(nameof(BitrateText));
            // 码率是 HOT 项，手机上走 PARAMETER_KEY_VIDEO_BITRATE，不断流
            Queue("bitrate", SnapBitrate(value), immediate: false);
        }
    }

    public string BitrateText => $"{Bitrate / 1000.0:0} kbps";

    private double _zoom = 1;
    public double Zoom
    {
        get => _zoom;
        set
        {
            if (!Set(ref _zoom, value)) return;
            OnPropertyChanged(nameof(ZoomText));
            Queue("zoom", (float)Math.Round(value, 2), immediate: false);
        }
    }

    public string ZoomText => $"{Zoom:0.0}×";

    private int _exposure;
    public int Exposure
    {
        get => _exposure;
        set
        {
            if (!Set(ref _exposure, value)) return;
            OnPropertyChanged(nameof(ExposureText));
            Queue("exposureCompensation", value, immediate: false);
        }
    }

    public string ExposureText => $"{Exposure * ExposureStepEv:+0.0;-0.0;0.0} EV";

    private LensOption? _lens;
    public LensOption? Lens { get => _lens; private set => Set(ref _lens, value); }

    private StabOption? _stabilization;
    public StabOption? Stabilization { get => _stabilization; private set => Set(ref _stabilization, value); }

    private AfOption? _afMode;
    public AfOption? AfMode { get => _afMode; private set => Set(ref _afMode, value); }

    private bool _hdr;
    public bool Hdr
    {
        get => _hdr;
        private set => Set(ref _hdr, value);
    }

    // ---- 用户操作（离散项：立刻发） ----

    public void UserSetSize(SizeOption size)
    {
        if (IsApplying || !HasCaps) return;
        // 分辨率的两个字段必须同一条命令里发出去。分成两条会让手机先按新宽度旧高度
        // 配一次会话再配一次 —— 白白多一次 200ms 的黑屏重建。
        _pending.Set("width", size.W).Set("height", size.H);
        Flush();
    }

    public void UserSetFps(FpsOption fps)
    {
        if (IsApplying) return;
        Queue("fps", fps.Value, immediate: true);
    }

    public void UserSetLens(LensOption lens)
    {
        if (IsApplying) return;
        _pending = lens.PhysicalId is null ? _pending.ClearPhysicalId() : _pending.Set("physicalId", lens.PhysicalId);
        Flush();
    }

    public void UserSetStabilization(StabOption mode)
    {
        if (IsApplying) return;
        Queue("stabilization", mode.Value, immediate: true);
    }

    public void UserSetAfMode(AfOption mode)
    {
        if (IsApplying) return;
        Queue("afMode", mode.Value, immediate: true);
    }

    public void UserSetHdr(bool on)
    {
        if (IsApplying) return;
        // 注意：这里发的只是「我想要」，最后算不算数看回灌的 evt:state.hdr
        // —— 编码器编不出 10-bit 时手机会钳回 false。
        Queue("hdr", on, immediate: true);
    }

    // ---- 回灌 ----

    /// <summary>握手 / <c>evt:caps</c>：重建下拉框的选项。</summary>
    public void UpdateFromCaps(CameraCapabilities caps)
    {
        IsApplying = true;
        try
        {
            Sizes.Clear();
            foreach (var s in caps.Sizes) Sizes.Add(new SizeOption(s.W, s.H));

            // 和手机端 CameraCapabilities.fpsOptions 同一套规则：只列固定区间（[30,30] 这种），
            // 动态区间（[15,30]）会让相机在暗光下自己掉帧，不适合当用户能选的档位。
            var fps = caps.FpsRanges.Where(r => r.Lower == r.Upper).Select(r => r.Upper).Distinct().Order().ToList();
            if (fps.Count == 0) fps = caps.FpsRanges.Select(r => r.Upper).Distinct().Order().ToList();
            FpsOptions.Clear();
            foreach (var f in fps) FpsOptions.Add(new FpsOption(f));

            Lenses.Clear();
            Lenses.Add(new LensOption(null, "逻辑摄像头（多摄自动）"));
            foreach (var lens in caps.Lenses)
            {
                // 名字（「超广角 0.8×」）是手机端按焦距+传感器尺寸算好报上来的。
                // PC 端手上没有 LENS_INFO_AVAILABLE_FOCAL_LENGTHS，编不出来，
                // 所以这里只负责显示，不负责猜。
                Lenses.Add(new LensOption(lens.Id, lens.Display));
            }

            Stabilizations.Clear();
            var stabs = caps.StabilizationModes.Where(m => m is 0 or 1).ToList();
            // 只声明了「仅预览时」的设备：宁可不给这个下拉框，也不给一个选了就掉画质的选项
            if (stabs.Count == 0 && caps.StabilizationModes.Count > 0) stabs = [.. caps.StabilizationModes];
            foreach (var m in stabs)
            {
                Stabilizations.Add(new StabOption(m, m switch { 0 => "关闭", 1 => "开启", _ => "仅预览时" }));
            }

            AfModes.Clear();
            foreach (var m in caps.AfModes)
            {
                AfModes.Add(new AfOption(m, m switch
                {
                    0 => "固定对焦",
                    1 => "自动",
                    2 => "微距",
                    3 => "连续视频",
                    4 => "连续图像",
                    _ => "全焦段",
                }));
            }

            ZoomMin = caps.Zoom.Min;
            ZoomMax = caps.Zoom.Max;
            ExposureMin = caps.Exposure.Min;
            ExposureMax = caps.Exposure.Max;
            ExposureStepEv = caps.Exposure.StepEv;

            // hdr=false 时不该显示这个开关：一个打开就自动弹回去的开关比没有开关更糟
            HdrAvailable = caps.Hdr;

            HasCaps = true;
        }
        finally
        {
            IsApplying = false;
        }

        OnPropertyChanged(nameof(ZoomMin));
        OnPropertyChanged(nameof(ZoomMax));
        OnPropertyChanged(nameof(ExposureMin));
        OnPropertyChanged(nameof(ExposureMax));
    }

    /// <summary><c>evt:state</c>：把真实生效值搬进界面。**这是唯一的真相来源。**</summary>
    public void UpdateFromState(StateEvent state)
    {
        var s = state.Settings;

        IsApplying = true;
        try
        {
            IsLive = state.Running;

            var size = Sizes.FirstOrDefault(o => o.W == s.Width && o.H == s.Height);
            Size = size ?? (s.Width > 0 ? new SizeOption(s.Width, s.Height) : Size);

            var fps = FpsOptions.FirstOrDefault(o => o.Value == s.Fps);
            Fps = fps ?? (s.Fps > 0 ? new FpsOption(s.Fps) : Fps);

            // 直接写字段再通知，绕开 setter 里的发送逻辑
            if (Set(ref _bitrate, s.Bitrate, nameof(Bitrate))) OnPropertyChanged(nameof(BitrateText));
            if (Set(ref _zoom, s.Zoom, nameof(Zoom))) OnPropertyChanged(nameof(ZoomText));
            if (Set(ref _exposure, s.ExposureCompensation, nameof(Exposure)))
            {
                OnPropertyChanged(nameof(ExposureText));
            }

            Stabilization = Stabilizations.FirstOrDefault(o => o.Value == s.Stabilization)
                            ?? (s.Stabilization >= 0 ? new StabOption(s.Stabilization, $"档位 {s.Stabilization}") : Stabilization);

            AfMode = AfModes.FirstOrDefault(o => o.Value == s.AfMode);

            var lens = Lenses.FirstOrDefault(o => o.PhysicalId == s.PhysicalId);
            Lens = lens ?? (s.PhysicalId is null
                ? Lenses.FirstOrDefault()
                : new LensOption(s.PhysicalId, $"物理镜头 {s.PhysicalId}"));

            Hdr = s.Hdr;
        }
        finally
        {
            IsApplying = false;
        }

        LastResult = state.Ok
            ? $"{s.Width}×{s.Height}@{s.Fps} {s.Bitrate / 1000}kbps {(s.Hdr ? "HDR" : "SDR")}"
            : $"手机拒绝了这次改动：{state.Reason ?? "未说明原因"}";
    }

    // ---- 内部 ----

    private void Queue(string key, object? value, bool immediate)
    {
        if (IsApplying) return;
        _pending.Set(key, value);

        _debounce.Stop();
        if (immediate) Flush();
        else _debounce.Start();
    }

    /// <summary>
    /// 一次拖动只发一条命令：滑块每移动一格就发一次的话，手机上会连着排一队重建请求，
    /// 看起来就是「拖动时画面一直在闪」。
    /// </summary>
    private void Flush()
    {
        _debounce.Stop();
        if (_pending.IsEmpty) return;

        var patch = _pending;
        _pending = new SettingsPatch();
        PatchRequested?.Invoke(patch);
    }

    private static int SnapBitrate(int value)
    {
        var v = Math.Clamp(value, MinBitrate, MaxBitrate);
        return MinBitrate + (int)Math.Round((v - MinBitrate) / (double)BitrateStep) * BitrateStep;
    }

    private bool Set<T>(ref T field, T value, [CallerMemberName] string? name = null)
    {
        if (EqualityComparer<T>.Default.Equals(field, value)) return false;
        field = value;
        OnPropertyChanged(name);
        return true;
    }

    private void OnPropertyChanged(string? name) =>
        PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(name));
}
