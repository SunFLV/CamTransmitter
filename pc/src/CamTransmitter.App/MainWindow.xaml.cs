using System.IO;
using System.Text.Json;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Threading;
using CamTransmitter.Adb;
using CamTransmitter.Core;
using CamTransmitter.Decode;

namespace CamTransmitter.App;

/// <summary>
/// 「设备」下拉框里的一项。<see cref="Serial"/> 为 null 就是「自动」——
/// 不指定，让隧道去挑唯一一台可用设备（原来唯一的行为）。
///
/// public 是跟着 <see cref="SizeOption"/> 那批走的本项目惯例，<b>不是绑定要求</b> ——
/// WPF 的绑定引擎只看属性可不可见，不看类型本身是不是 public。
///
/// ⚠️ 别用 UI Automation 判断下拉框显示了什么：<c>ListItem.Name</c> 恒等于
/// <c>item.ToString()</c>（<c>ItemAutomationPeer.GetNameCore</c> 的回退），
/// 所以它报「整条 record」<b>不是</b> <c>DisplayMemberPath</c> 失效的证据。
/// 真正的证据是把 <c>DeviceBox</c> 的视觉树走一遍、读 <c>TextBlock.Text</c>；
/// 实测渲染出来的是「自动（唯一可用设备）」，也就是 <see cref="Label"/>。
/// </summary>
public sealed record DeviceOption(string? Serial, string Label)
{
    public static readonly DeviceOption Auto = new(null, "自动（唯一可用设备）");

    public static DeviceOption From(AdbDevice d) => new(
        d.Serial,
        (d.Model is null ? d.Serial : $"{d.Model} · {d.Serial}")
        + (d.IsUsable ? "" : $"　（{d.State}）"));
}

/// <summary>
/// 「旋转」下拉框里的一项。**PC 本地设置**，不进控制通道 ——
/// 和 <see cref="DeviceOption"/> 一样是纯粹的界面状态。
/// </summary>
public sealed record RotOption(int Degrees)
{
    public string Label => Degrees == 0 ? "0°（不转）" : $"{Degrees}°";
}

/// <summary>
/// 「后端」下拉框里的一项。值是 <c>mf</c> / <c>dshow</c>（就是存进
/// <see cref="AppSettings.VcamBackend"/> 的那两个词），显示名和 native 侧
/// <c>vcamctl::BackendDisplayName</c> 保持一致 —— 两边显示名不同会让「日志里说 MF、
/// 下拉框里说 Media Foundation」这种对不上看起来像 bug。
/// </summary>
/// <summary>PC 抠像背景下拉的一项。Value 就是发给合成器的字符串。</summary>
public sealed record MattingBackgroundOption(string Value, string Label);

/// <summary>PC 抠像显卡下拉的一项。DeviceId = -1 表示自动选卡。</summary>
public sealed record MattingGpuOption(int DeviceId, string Label);

public sealed record VcamBackendOption(string Value, string Label)
{
    public static readonly VcamBackendOption Mf =
        new(AppSettings.VcamBackendMf, "Media Foundation（Win11）");

    public static readonly VcamBackendOption Dshow =
        new(AppSettings.VcamBackendDshow, "DirectShow（Win10 及老应用）");
}

public partial class MainWindow : Window
{
    private const int MaxLogLines = 300;

    /// <summary>
    /// 允许的旋转档位。**0 必须是其中一档**：它是默认值，也就是这个开关出现之前的
    /// 行为 —— 默认档不可能是回归源。
    /// </summary>
    private static readonly RotOption[] RotationOptions = [new(0), new(90), new(180), new(270)];

    private static readonly VcamBackendOption[] VcamBackendOptions = [VcamBackendOption.Mf, VcamBackendOption.Dshow];

    private static readonly MattingBackgroundOption[] MattingBackgroundOptions =
    [
        new("blur", "虚化背景"),
        new("solid", "纯色"),
        new("image", "图片"),
        new("green", "绿幕"),
        new("transparent", "透明（预览棋盘 / 推流绿幕）"),
    ];

    /// <summary>
    /// 多久没收到包就算「连上了但没有画面」。
    ///
    /// 3 秒是拍的：正常推流时包是每 16–33ms 一个，3 秒相当于几百个包没来，
    /// 不可能是抖动。同时它又短到用户不用等 —— 真出这种故障时，界面绿着
    /// 每多一秒都在把人往「查网络」的错方向带。
    /// </summary>
    private static readonly TimeSpan StallTimeout = TimeSpan.FromSeconds(3);

    private readonly AppSettings _settings = AppSettings.Load();
    private readonly DeviceSession _session;
    private readonly StreamViewModel _vm = new();

    /// <summary>
    /// 往虚拟摄像头喂帧的写方。**窗口级**，比 <see cref="_preview"/> 活得久 ——
    /// 换分辨率只会重建 <c>WriteableBitmap</c>，不会重建渲染器，但渲染器理论上也可能被换掉，
    /// 而段一旦拆掉相机 App 那边就看到设备消失了。所以拥有权在这里。
    ///
    /// 构造出来**不代表段存在**：段是虚拟摄像头 DLL 在它被加载时才建的，
    /// 用户没在任何 App 里选过这个摄像头时它就还没有。<see cref="SharedMemoryWriter.TryOpen"/>
    /// 会按秒级节流去试，失败是常态、不是错误。
    /// </summary>
    private readonly SharedMemoryWriter _vcam;
    private readonly PreviewRenderer _preview;

    /// <summary>PC 本机的 OBS 低延迟出口：手机包 → 裸 FLV over TCP。</summary>
    private readonly ObsFlvServer _obsFlv;

    /// <summary>零重编码的 OBS 窗口采集目标；显示的是抠像后的 Bitmap。</summary>
    private Window? _obsCaptureWindow;
    private Image? _obsCaptureImage;

    /// <summary>OBS 插件读取的共享内存；只有用户启用时才写。</summary>
    private readonly ObsSharedMemoryWriter _obsShared = new();
    private bool _obsSharedEnabled;

    private readonly bool _headless = Environment.GetCommandLineArgs().Contains("--headless");
    private HeadlessControlServer? _controlServer;
    private DateTimeOffset _lastHeartbeat = DateTimeOffset.MinValue;

    /// <summary>
    /// 随包发布的 <c>vcamctl.exe</c>（就在 CamTransmitter.exe 旁边）。
    /// 本机没跑过原生构建时是 null —— 界面要说「这个构建没带它」，而不是崩。
    /// </summary>
    private readonly VcamCli? _vcamCli = VcamCli.Locate();

    /// <summary>
    /// 我们自己起的那个 <c>vcamctl start</c>。**它阻塞到被 stop**，所以持有它只是为了
    /// 「知道是哪个进程」和关窗时放掉句柄 —— 关窗时故意**不**停它、更不 Kill（见 Closed）。
    /// </summary>
    private System.Diagnostics.Process? _vcamProcess;

    /// <summary>装 / 卸 / 启 / 停 正在跑 —— 防连点，尤其是别让 UAC 弹两次。</summary>
    private bool _vcamBusy;

    /// <summary>后台查「装没装」是否在进行。一秒一拍，不挡的话会堆积。</summary>
    private bool _vcamProbeInFlight;

    /// <summary>最近一次查到的「装没装」。只用来决定那个按钮的文案和可用性。</summary>
    private bool _vcamInstalled;

    /// <summary>
    /// 上一次**真的写进 <c>vcamrc</c>** 的几何（旋转已经算进去了）。
    /// 它是「要不要重启设备」的唯一判据 —— 几何没变还去重启，就是在无事生非。
    /// </summary>
    private (int Width, int Height, int Fps)? _vcamGeometrySynced;

    /// <summary>
    /// 会话里试过一次「读回 vcamrc 里现在生效的几何」了吗。
    ///
    /// 存在的理由是<b>开局的第一次比较</b>：不知道现在生效的是什么，就没法判断「变了没有」，
    /// 于是每次开 App 都会无条件重启一遍摄像头。读一次就够了，失败也算试过
    /// （否则 vcamctl 一旦不听话就是每秒一个子进程）。
    /// </summary>
    private bool _vcamGeometrySeeded;

    /// <summary>最近一次观察到的候选几何，以及它连着出现了几拍 —— 去抖用，见 <see cref="SyncVcamGeometryAsync"/>。</summary>
    private (int Width, int Height, int Fps)? _vcamGeometryPending;
    private int _vcamGeometryStreak;

    /// <summary>
    /// 「停 → 写 → 起」这一整套正在进行。挡掉 tick 和用户点击叠在一起
    /// （往同一个设备上起第二个实例是「谁都没报错、就是没画面」的经典成因）。
    /// </summary>
    private bool _vcamGeometryBusy;
    private readonly DispatcherTimer _statsTimer = new() { Interval = TimeSpan.FromSeconds(1) };
    private readonly SolidColorBrush _warn = new(Color.FromRgb(0xFF, 0xB4, 0x54));
    private readonly SolidColorBrush _good = new(Color.FromRgb(0x5E, 0xD0, 0x7A));
    private readonly SolidColorBrush _bad = new(Color.FromRgb(0xE5, 0x6B, 0x6B));

    /// <summary>
    /// 重建下拉框时置位。WPF 在 <c>SelectedItem</c> 被换掉时会同步触发
    /// <c>SelectionChanged</c>，不挡掉的话「刷新一下列表」会被当成「用户选了别的设备」——
    /// 和设置面板那边 <see cref="StreamViewModel.IsApplying"/> 挡的是同一类回环。
    /// </summary>
    private bool _applyingDevices;

    /// <summary>
    /// 一次 <c>adb connect</c> 正在跑。
    ///
    /// 挡连点不只是礼貌：连不上的地址要走完整整一次 TCP 超时（实测约 20 秒），
    /// 期间连按十下就是十个 adb 子进程同时对着一个不存在的地址超时。
    /// </summary>
    private bool _connectBusy;

    /// <summary>画面方向的当前值。来源是 <see cref="AppSettings"/>，不来自手机。</summary>
    private int _rotation;
    private bool _mirror;

    /// <summary>
    /// 当前选的虚拟摄像头后端（<c>mf</c> / <c>dshow</c>）。构造里从 settings 解析出来，
    /// 之后只由后端下拉框改。它是所有 vcamctl 调用和状态分叉的判据。
    /// </summary>
    private string _backend = AppSettings.VcamBackendMf;

    /// <summary>PC 端抠像的三项本机设置；都不进控制通道。</summary>
    private bool _mattingEnabled;
    private string _mattingBackground = "blur";
    private string _mattingImagePath = "";
    private int _mattingGpuDevice = -1;

    /// <summary>
    /// 上一拍 <see cref="StreamViewModel.IsLive"/> 是不是真。
    /// 用它认「手机刚开始推流」那一拍 —— 停滞基准要打在那儿，见 <see cref="UpdateDecodeStats"/>。
    /// </summary>
    private bool _wasLive;

    /// <summary>
    /// 上一拍虚拟摄像头「有没有被创建出来」。null = 还没问过（第一次评估也要记一行日志）。
    /// </summary>
    private bool? _vcamHostWas;

    public MainWindow()
    {
        InitializeComponent();
        DataContext = _vm;

        _session = new DeviceSession(_settings.PreferredSerial);

        // 先摆上「自动」。设备列表要等隧道第一拍 adb 调用回来才有，
        // 在那之前下拉框不该是空的 —— 空的下拉框看起来像坏了。
        RenderDevices([], seenAnyList: false);

        // 解码统计和虚拟摄像头状态共用一个一秒的拍子：都是「现在这一拍是什么样」，
        // 没必要为此再开一个定时器。
        _statsTimer.Tick += (_, _) =>
        {
            UpdateDecodeStats();
            UpdateVcamStatus();
            RefreshVcamInstallState();

            // 几何同步也挂在这一拍上：它要「连着两次观察看到同一个值」才动手
            // （见 SyncVcamGeometryAsync），而 1 秒的拍子正好是那个去抖的节拍。
            // evt:state 那条路提供额外的观察点。
            _ = SyncVcamGeometryAsync();
        };

        // 在渲染器之前建：渲染器要把帧发给它，段一开就得能用。
        // 日志接到 AddLog —— 尺寸对不上、段头改了几何这类事没别的地方讲得出来，
        // 而那正是「画面停在某一帧不动」的成因。
        _vcam = new SharedMemoryWriter(log: msg => Dispatch(() => AddLog($"虚拟摄像头：{msg}")));

        _preview = new PreviewRenderer(Dispatcher, _vcam, _settings.MattingGpuDevice);

        // 手机 → PC 这条 TCP 已经是延迟最低的一段；OBS 直接吃这份包的裸 FLV，
        // 不再走手机 RTMP，也不经过虚拟摄像头。端口只绑 loopback。
        _obsFlv = new ObsFlvServer(
            ObsFlvServer.DefaultPort,
            requestKeyFrame: () => _session.RequestKeyFrame());
        _obsFlv.ViewersChanged += count => Dispatch(() => UpdateObsStatus(count));
        _obsFlv.Error += msg => Dispatch(() =>
        {
            AddLog(msg);
            ObsTcpStatus.Text = msg;
        });
        _obsFlv.Start();
        UpdateObsStatus(0);

        _obsSharedEnabled = _settings.ObsPluginEnabled;
        ObsPluginBox.IsChecked = _obsSharedEnabled;
        if (_obsSharedEnabled)
        {
            try { _obsShared.Start(); }
            catch (Exception e) { AddLog($"OBS 插件共享内存启动失败：{e.Message}"); }
        }
        _preview.MattedFrameReady += frame =>
        {
            if (_obsSharedEnabled) _obsShared.Publish(frame);
        };

        void ShowFrame()
        {
            PreviewImage.Source = _preview.Bitmap;
            PreviewPlaceholder.Visibility = Visibility.Collapsed;
        }

        _preview.BitmapChanged += () =>
        {
            ShowFrame();

            // 换分辨率会换一个新的 Bitmap，尺寸变了，旋转矩阵里的宽高也得跟着换 ——
            // 90°/270° 那个平移补偿是按像素数算的，拿旧尺寸会在换档之后错位。
            ApplyViewTransform();
        };

        // ★ 断线时画面被收掉了（见 OnSessionStatus），重连后得有人把它放回来。
        //   不能指望上面那条 BitmapChanged：它**只在换分辨率时**抛，而换设备/重连时
        //   新手机往往就是同一个分辨率 —— 于是 Source 一直是空的，
        //   表现就是「切了设备画面就没了，切回来也不恢复」，而两侧日志一切正常。
        _preview.Resumed += ShowFrame;
        _preview.Failed += msg => Dispatch(() => AddLog($"解码出错：{msg}"));
        // 预览丢帧后要手机补 IDR；这个回调在接收线程上，直接发控制命令即可。
        _preview.KeyFrameNeeded += () => _session.RequestKeyFrame();
        _preview.CodecChanged += codec => Dispatch(() =>
        {
            // 用解码器实际配置的格式，而不是 evt:state 里的 hdr 位去猜 ——
            // 猜的话手机端一旦降级（HDR 编不出来退 SDR），这边就跟着错。
            _vm.SetCodecLabel(codec == VideoCodec.Hevc ? "H.265" : "H.264");
            AddLog($"解码器：{(codec == VideoCodec.Hevc ? "H.265 / HEVC" : "H.264")}");
        });

        _vm.PatchRequested += patch => _session.Send(patch);

        _session.StatusChanged += s => Dispatch(() => OnSessionStatus(s));
        _session.DevicesChanged += devices => Dispatch(() => RenderDevices(devices, seenAnyList: true));
        _session.Handshake += hs => Dispatch(() => OnHandshake(hs));
        _session.CapsChanged += caps => Dispatch(() => _vm.UpdateFromCaps(caps));
        _session.StateChanged += state => Dispatch(() => OnState(state));
        _session.ErrorReported += e => Dispatch(() => AddLog($"手机报错 {e.Code}：{e.Msg}"));

        // **直接在接收线程上投递，不切 UI 线程。** 解码是重活，每帧排一次 Dispatcher
        // 就等于让 UI 线程串行等解码。队列满了会阻塞这里，反压到 TCP —— 那正是想要的。
        _session.FrameReceived += pkt =>
        {
            // 先喂 OBS：它只是入队，不会阻塞；预览那边的队列满了会反压 TCP，
            // 顺序反过来会把 OBS 的包也一起拖住。
            _obsFlv.Submit(pkt);
            _preview.Submit(pkt);
        };

        // 画面方向是 PC 本地设置，先把它读回来摆上控件。
        // device.json 是能用记事本改的，里面放个 45 是个必然会发生的手滑 ——
        // 下拉框里根本没有这一项，按「没存过」落回 0，不要照着 45 转。
        _rotation = RotationOptions.Any(o => o.Degrees == _settings.Rotation) ? _settings.Rotation : 0;
        _mirror = _settings.Mirror;

        // 后端：settings 里没存过就按系统默认（Win11 → MF，Win10 → DirectShow），
        // 存过就用存过的（ResolvedVcamBackend 顺手把手改坏的值也拦掉）。
        _backend = _settings.ResolvedVcamBackend();
        VcamBackendBox.ItemsSource = VcamBackendOptions;
        // 赋值会同步触发 SelectionChanged，靠它开头的「值没变就返回」挡掉，不会存一次盘。
        VcamBackendBox.SelectedItem = VcamBackendOptions.First(o => o.Value == _backend);

        // 上次连过的地址回填进输入框。端口多半已经变了（开关一次无线调试就换一个），
        // 所以它是个**起点**而不是答案 —— 用户照着手机上现在显示的那个改一下就能按「连接」。
        ConnectBox.Text = _settings.ConnectTarget ?? "";

        RotationBox.ItemsSource = RotationOptions;
        // 两个赋值都会同步触发下面的回调，靠它们开头的「值没变就返回」挡掉，不会再存一次盘
        RotationBox.SelectedItem = RotationOptions.First(o => o.Degrees == _rotation);
        MirrorBox.IsChecked = _mirror;
        ApplyViewTransform();

        // PC 抠像：控件初值从本机配置读回来，赋值触发的回调靠「值没变就返回」挡掉。
        _mattingEnabled = _settings.MattingEnabled;
        _mattingBackground = _settings.ResolvedMattingBackground();
        _mattingImagePath = _settings.MattingImagePath ?? "";

        _mattingGpuDevice = _settings.MattingGpuDevice;
        var gpuOptions = new List<MattingGpuOption> { new(-1, "自动（推荐：实测选最快）") };
        foreach (var adapter in GpuAdapters.Enumerate())
        {
            var vram = adapter.DedicatedVideoMemory / (1024.0 * 1024 * 1024);
            var label = vram >= 0.1
                ? $"{adapter.Index} · {adapter.Name}（{vram:0.#} GB）"
                : $"{adapter.Index} · {adapter.Name}";
            gpuOptions.Add(new MattingGpuOption(adapter.Index, label));
        }
        MattingGpuBox.ItemsSource = gpuOptions;
        var savedGpu = gpuOptions.FirstOrDefault(o => o.DeviceId == _mattingGpuDevice);
        if (savedGpu is null)
        {
            _mattingGpuDevice = -1;
            savedGpu = gpuOptions[0];
        }
        MattingGpuBox.SelectedItem = savedGpu;

        MattingBackgroundBox.ItemsSource = MattingBackgroundOptions;
        MattingBox.IsChecked = _mattingEnabled;
        MattingBackgroundBox.SelectedItem = MattingBackgroundOptions
            .First(o => o.Value == _mattingBackground);
        MattingImagePathBox.Text = _mattingImagePath;
        MattingStatusText.Text = _preview.MattingStatus;
        AddLog(_preview.MattingStatus);
        ApplyMatting();

        Loaded += (_, _) =>
        {
            if (_headless)
            {
                ShowInTaskbar = false;
                WindowState = WindowState.Minimized;
                Visibility = Visibility.Hidden;
            }

            // OBS 插件的本地控制口。即使不是 --headless 也开着，方便在可见窗口里调参。
            try
            {
                _controlServer = new HeadlessControlServer(27186, HandleControlRequest);
                _controlServer.Start();
                AddLog("OBS 控制口已监听 127.0.0.1:27186");
            }
            catch (Exception e)
            {
                AddLog($"OBS 控制口启动失败（可能已有实例在跑）：{e.Message}");
            }

            // OBS 源会每秒发一次 heartbeat。如果 OBS 关了 / 源被删了，
            // 10 秒没心跳就自己退 —— 这是「无头宿主不残留」的那半边契约。
            if (_headless)
            {
                var idle = new DispatcherTimer(TimeSpan.FromSeconds(1), DispatcherPriority.Background,
                    (_, _) =>
                    {
                        if (_lastHeartbeat != DateTimeOffset.MinValue &&
                            (DateTimeOffset.Now - _lastHeartbeat).TotalSeconds > 10)
                        {
                            AddLog("OBS 源已经不在了，无头宿主自动退出");
                            Close();
                        }
                    }, Dispatcher);
                idle.Start();
            }

            AddLog($"adb：{CamTransmitter.Adb.AdbClient.Locate()?.Path ?? "没找到"}");
            AddLog("开始监视链路。手机上点「开始」之后这里会自动连上。");
            _session.Start();

            // 解码统计每秒刷一次，**进状态栏不进日志** —— 日志是给人翻事件的，
            // 每秒一行会把真正的事件冲得看不见。
            // 关心的就一件事：软解跟不跟得上（4K60 的 HEVC Main10 是几个核的活）。
            _statsTimer.Start();

            // 先自己拍一拍，别等那一秒：起来就该看得见虚拟摄像头那边是什么状态。
            UpdateVcamStatus();
            // 按钮也一样：起来就先按「有没有 vcamctl」摆一次，别让用户等一秒才看到文案。
            // 装没装要读注册表，走后台（RefreshVcamInstallState 回来会再摆一次）。
            ApplyVcamButtons();
            RefreshVcamInstallState();

            // 顺手问一句 vcamrc 里现在生效的是什么几何，当「已经对齐」的基准。
            // 没有这个基准，第一次比较必然判成「变了」→ 正在跑的摄像头被白重启一遍。
            _ = SeedVcamGeometryAsync();

            // ★ 上次用的设备本身就是「无线调试连上的」（序列号形如 主机:端口）时，
            //   自动重连一次。adb connect 是幂等的，已经连着会回 already connected。
            //   反过来（上次是 USB / mDNS 连的）就不做：那种情况下存着的那个地址
            //   多半已经失效，白等 20 秒再报一次没用的失败，只会让启动日志看起来像出了故障。
            if (IsHostPort(_settings.PreferredSerial ?? "") && _settings.ConnectTarget is { Length: > 0 } address)
            {
                _ = ConnectToAsync(address, auto: true);
            }
        };

        Closed += async (_, _) =>
        {
            // 虚拟摄像头**故意不停**（也不 Kill）。--lifetime session 的语义是「建它的进程一退，
            // 设备就从系统里消失」，而「关掉 PC 端软件」和「把摄像头从系统里删掉」不是一回事 ——
            // 相机 App / 会议软件可能正用着它。这里只是放掉我们这头的句柄；想停就点「停止」。
            // 代价：我们是那个子进程 stdout 的唯一读端，它下次写会撞上断管，但 Windows 没有 SIGPIPE，
            // 写失败不会把它弄崩，而它启动时那句「已上线」早就写完了。
            if (_vcamProcess is { } vcamProcess)
            {
                vcamProcess.EnableRaisingEvents = false;
                vcamProcess.Dispose();
                _vcamProcess = null;
            }

            _controlServer?.Dispose();
            _controlServer = null;

            // 先停 OBS 出口：共享内存和 TCP 的 Submit 都在接收线程/解码线程上被调用。
            _obsShared.Dispose();
            _obsFlv.Dispose();

            // 先停解码再断链路：反过来的话，接收线程可能正卡在满队列的 Submit 里，
            // 而队列要等解码线程消费 —— 顺序反了就得等到超时。
            _preview.Dispose();

            // 渲染器停掉之后才轮到写方 —— 反过来的话解码线程可能正拿着一个已释放的映射视图。
            // （写方 Dispose 里会顺手 MarkStopped，让相机 App 那边看到「停了」而不是「消失了」。）
            _vcam.Dispose();

            await _session.DisposeAsync();
        };
    }

    /// <summary>会话事件在后台线程上抛，界面更新一律切回 UI 线程。</summary>
    private void Dispatch(Action action)
    {
        if (Dispatcher.CheckAccess()) action();
        else Dispatcher.BeginInvoke(action);
    }

    // ---- 设备选择 ----

    /// <summary>
    /// 按最新一次 <c>adb devices</c> 重建下拉框。
    ///
    /// @param seenAnyList 是否已经真的读过一次设备列表。构造时那次调用传 false ——
    ///   那时候还没问过 adb，「选定的设备不在列表里」是个还没验证过的断言，不该先摆出来。
    /// </summary>
    private void RenderDevices(IReadOnlyList<AdbDevice> devices, bool seenAnyList)
    {
        var selected = _settings.PreferredSerial;

        var items = new List<DeviceOption> { DeviceOption.Auto };
        foreach (var d in devices) items.Add(DeviceOption.From(d));

        // 选中的那台掉出列表时要补一条占位项，**不能就这么让它空着**：
        // 状态栏那边正说着「选定的设备不在 adb 列表里」，下拉框却显示成「自动」的话，
        // 两处对不上，而且用户会以为选择被重置了。
        if (seenAnyList && selected is not null && devices.All(d => d.Serial != selected))
        {
            items.Add(new DeviceOption(selected, $"{selected}（不在 adb 列表里）"));
        }

        _applyingDevices = true;
        try
        {
            DeviceBox.ItemsSource = items;
            DeviceBox.SelectedItem = items.FirstOrDefault(i => i.Serial == selected) ?? items[0];
        }
        finally
        {
            _applyingDevices = false;
        }

        DeviceHint.Text = devices.Count == 0 ? "" : $"adb 看到 {devices.Count} 台";
    }

    private void DeviceBox_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (_applyingDevices || DeviceBox.SelectedItem is not DeviceOption option) return;
        if (option.Serial == _settings.PreferredSerial) return;

        AddLog(option.Serial is null ? "→ 设备：自动（唯一可用设备）" : $"→ 设备：{option.Serial}");
        _session.SelectDevice(option.Serial);

        // 选择本身就是那个「记住的选择」，不再另存一份状态。
        _settings.PreferredSerial = option.Serial;
        _settings.Save();
    }

    // ---- 无线连接（IP:端口） ----

    /// <summary>
    /// 「连接」按钮：<c>adb connect &lt;主机&gt;:&lt;端口&gt;</c>。
    ///
    /// 这是**用户明确要求的动作**，所以后面自动选中那台设备是符合预期的
    /// ——「绝不静默换设备」那条针对的是掉线后的自动回退，不是这里。
    /// </summary>
    private async void ConnectButton_Click(object sender, RoutedEventArgs e)
    {
        if (_connectBusy) return;

        var target = ConnectBox.Text.Trim();

        // 必须带端口。端口每次开关「无线调试」都会变，替用户猜一个 :5555
        // 只会把「没填全」换成一种更像网络故障的失败。
        if (target.Length == 0 || !IsHostPort(target))
        {
            AddLog(target.Length == 0
                ? "连接：先填地址 —— 手机上「无线调试」里那一行，形如 192.168.1.88:44597。"
                : $"连接：「{target}」不是一个「主机:端口」—— 端口要一起填，" +
                  "形如 192.168.1.88:44597。");
            return;
        }

        _connectBusy = true;
        ConnectButton.IsEnabled = false;
        try
        {
            await ConnectToAsync(target, auto: false);
        }
        finally
        {
            _connectBusy = false;
            ConnectButton.IsEnabled = true;
        }
    }

    /// <summary>
    /// 连接 + 等它进设备列表 + 选中它。<paramref name="auto"/> 只影响日志措辞
    /// （启动时的自动重连要说清「这是上次那个地址」，免得用户以为是自己点出来的）。
    ///
    /// 不在这里校验格式：两个调用点都各自校验过了（按钮那条要给人话，
    /// 自动那条只在自己存过地址时才跑）。
    /// </summary>
    private async Task ConnectToAsync(string target, bool auto)
    {
        var what = auto ? "自动重连" : "连接";

        try
        {
            AddLog($"{what}：adb connect {target} …（连不上的话要等大约 20 秒才有回话）");
            var result = await _session.ConnectAsync(target);

            // ★ adb 的原话**原样**带出来，一行一条。
            // 这条命令连不上也返回 0（实测），所以退出码在这儿一点用都没有 ——
            // 结论只在输出里，而我们不该替它总结。
            foreach (var line in (result.StdOut + "\n" + result.StdErr).Split('\n'))
            {
                if (line.Trim() is { Length: > 0 } l) AddLog($"adb: {l}");
            }

            var text = result.StdOut + " " + result.StdErr;
            if (ConnectsFailed(text))
            {
                // 端口随时会变，这不是「出错」，是「这次那个地址上没人」——
                // 说清楚下一步是去手机上再看一眼端口，而不是让人去查网络。
                AddLog($"{what}：没连上 —— 去手机上确认「无线调试」还开着、" +
                       "端口跟这里填的是同一个（重开一次无线调试就会换端口）。" +
                       "另外要保证手机和这台电脑在同一个局域网里。");
                return;
            }

            // 记住的是**成功连上的地址**，不是用户敲过的每一串 —— 填错了不该被记住。
            _settings.ConnectTarget = target;
            _settings.Save();

            var serial = await WaitForDeviceAsync(target, TimeSpan.FromSeconds(3));
            if (serial is null)
            {
                AddLog($"{what}：adb 说连上了，但设备列表里还没有它 —— 看手机屏幕上的授权弹窗" +
                       "（「允许 USB 调试吗？」之类），点允许之后它才会出现在列表里。");
                return;
            }

            AddLog($"{what}：{serial} 已经在设备列表里，把它选上。");
            _session.SelectDevice(serial);

            _settings.PreferredSerial = serial;
            _settings.Save();
        }
        catch (Exception ex)
        {
            // 起进程、读流、网络都在这一路上。兜住：界面继续能用，原因进日志。
            AddLog($"{what}：出错 —— {ex.Message}");
        }
    }

    /// <summary>
    /// 等那台设备真的出现在 <c>adb devices</c> 里。
    ///
    /// 为什么要等：<c>connect</c> 成功了、设备列表里却没有，是一种很常见的中转状态
    /// （授权弹窗还没点、adbd 那边刚起来）。立刻去选一台还不存在的设备，
    /// 表现就是「选了但没反应」—— 而日志里那句「已连接」看着一切正常。
    ///
    /// 比对的是<b>原样那串</b>：无线调试连上的设备，序列号就是 <c>主机:端口</c>。
    /// </summary>
    private async Task<string?> WaitForDeviceAsync(string target, TimeSpan timeout)
    {
        var deadline = Environment.TickCount64 + (long)timeout.TotalMilliseconds;

        while (true)
        {
            foreach (var d in _session.Devices)
            {
                if (string.Equals(d.Serial, target, StringComparison.OrdinalIgnoreCase)) return d.Serial;
            }

            if (Environment.TickCount64 >= deadline) return null;
            await Task.Delay(250);
        }
    }

    /// <summary>
    /// 形如 <c>主机:端口</c>。只看「有冒号 + 冒号后面是个端口号」——
    /// 不做主机名的合法性判断，那是 adb 的事，我们多判一层只会把合法的
    /// （IPv6、主机名、局域网里的怪名字）挡在外面。
    /// </summary>
    private static bool IsHostPort(string s)
    {
        var i = s.LastIndexOf(':');
        return i > 0
            && i < s.Length - 1
            && int.TryParse(s[(i + 1)..], out var port)
            && port is > 0 and <= 65535;
    }

    /// <summary>
    /// adb 那句「连上了」还是「没连上」。
    ///
    /// 三种失败措辞都认，是因为它们来自不同版本的 adb：<c>cannot connect to</c>
    /// （本机 adb 实测用的就是这句）、<c>failed to connect to</c>（较老的版本）、
    /// <c>unable to connect to</c>。**成功时反而不必认** —— 成功的措辞里
    /// 也含 <c>connected to</c>，认它会和失败那两串打架（<c>failed to connect to</c>
    /// 里同样有 <c>connect to</c>），所以这里只判失败。
    /// </summary>
    private static bool ConnectsFailed(string output)
    {
        foreach (var bad in new[] { "cannot connect", "failed to connect", "unable to connect" })
        {
            if (output.Contains(bad, StringComparison.OrdinalIgnoreCase)) return true;
        }

        return false;
    }

    private void OnSessionStatus(SessionStatus status)
    {
        _vm.ApplySessionStatus(status);

        // 断线就把画面收掉。留着最后一帧不动，看起来和「手机卡住了」一模一样 ——
        // 让人分不清是链路问题还是摄像头问题。
        if (!status.IsConnected)
        {
            _preview.Reset();
            PreviewImage.Source = null;
            PreviewPlaceholder.Visibility = Visibility.Visible;
            DecodeStats.Text = "";
        }

        StatusDot.Fill = status.State switch
        {
            SessionState.Connected => _good,
            SessionState.Error or SessionState.NoAdb => _bad,
            _ => _warn,
        };

        if (!_vm.HasCaps)
        {
            CapsHint.Text = status.State == SessionState.WaitingForPhone
                ? "隧道已就绪，但手机还没开始推流 —— 去手机上点「开始」。"
                : "还没连上手机。";
            CapsHint.Visibility = Visibility.Visible;
        }
    }

    private void OnHandshake(HandshakeInfo hs)
    {
        _vm.SetDeviceLabel($"{hs.DeviceName ?? "未知设备"} · Android SDK {hs.AndroidSdk?.ToString() ?? "?"}");
        _vm.SetCodecLabel(hs.CodecLabel ?? "?");
        AddLog($"握手成功：{hs.DeviceName} / SDK {hs.AndroidSdk} / {hs.CodecLabel}");

        if (hs.Caps is { } caps)
        {
            _vm.UpdateFromCaps(caps);
            CapsHint.Visibility = Visibility.Collapsed;
            AddLog($"能力：{caps.Sizes.Count} 种尺寸，{caps.FpsRanges.Count} 个帧率区间，" +
                   $"HDR={caps.Hdr}" +
                   (caps.Lenses.Count > 0
                       ? $"，镜头 {string.Join(" / ", caps.Lenses.Select(l => l.Detail))}"
                       : "，没有物理镜头（换镜头只能靠变焦近似）"));
        }

        if (hs.Current is { } cur)
        {
            // 手机可能是**已经在推流**的状态被我们接进来的，也可能没在推。
            // 这里只能把当前设置渲染出来；running 要靠随后的 evt:state 才能确定。
            AddLog($"当前设置：{cur.Width}×{cur.Height}@{cur.Fps} {cur.Bitrate / 1000}kbps " +
                   $"{(cur.Hdr ? "HDR" : "SDR")}");
        }
    }

    /// <summary>
    /// <c>evt:state</c>。**所有设置变化的唯一来源** —— 手机自己改的、PC 请求被接受的、
    /// 被拒绝的，全从这一条来。所以这里既刷界面也记一行日志：
    /// 双向同步有没有真的成立，看这行日志比盯着界面猜可靠得多。
    /// </summary>
    private void OnState(StateEvent state)
    {
        _vm.UpdateFromState(state);

        var s = state.Settings;
        AddLog(
            $"← {(state.Ok ? "" : "被拒 ")}{s.Width}×{s.Height}@{s.Fps} {s.Bitrate / 1000}kbps " +
            $"变焦{s.Zoom:0.0} 防抖{s.Stabilization} 对焦{s.AfMode} 曝光{s.ExposureCompensation} " +
            $"{(s.Hdr ? "HDR" : "SDR")}" +
            (state.Reason is null ? "" : $" —— {state.Reason}"));

        // 尺寸变了虚拟摄像头声明的几何也得变 —— 但**不在这儿动手**：这条事件在换镜头、
        // 开关 HDR、编码器重建时会连着抖好几条，这里只是递一个观察点，
        // 真要动手得等 SyncVcamGeometryAsync 里那个「连着两次都一样」。
        _ = SyncVcamGeometryAsync();
    }

    private void AddLog(string line)
    {
        var entry = $"{DateTime.Now:HH:mm:ss.fff}  {line}";
        LogList.Items.Add(entry);
        Console.WriteLine(entry);

        while (LogList.Items.Count > MaxLogLines)
        {
            LogList.Items.RemoveAt(0);
        }

        if (LogList.Items.Count > 0)
        {
            LogList.ScrollIntoView(LogList.Items[^1]);
        }
    }

    // ---- 控件回调 ----
    //
    // 每一个都先问 IsApplying：回灌 evt:state 时 WPF 会同步触发这些事件，
    // 不挡掉就会「手机改了什么 → 界面跟着变 → 又把同样的改动发回手机」，
    // 变成一条自己喂自己的回环。

    private void SizeBox_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (_vm.IsApplying || SizeBox.SelectedItem is not SizeOption size || size == _vm.Size) return;
        AddLog($"→ 分辨率 {size.Label}");
        _vm.UserSetSize(size);
    }

    private void FpsBox_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (_vm.IsApplying || FpsBox.SelectedItem is not FpsOption fps || fps == _vm.Fps) return;
        AddLog($"→ 帧率 {fps.Value} fps");
        _vm.UserSetFps(fps);
    }

    private void LensBox_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (_vm.IsApplying || LensBox.SelectedItem is not LensOption lens || lens == _vm.Lens) return;
        AddLog($"→ 镜头 {lens.Label}");
        _vm.UserSetLens(lens);
    }

    private void StabBox_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (_vm.IsApplying || StabBox.SelectedItem is not StabOption stab || stab == _vm.Stabilization) return;
        AddLog($"→ 防抖 {stab.Label}");
        _vm.UserSetStabilization(stab);
    }

    private void AfBox_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (_vm.IsApplying || AfBox.SelectedItem is not AfOption af || af == _vm.AfMode) return;
        AddLog($"→ 对焦 {af.Label}");
        _vm.UserSetAfMode(af);
    }

    private void HdrBox_Changed(object sender, RoutedEventArgs e)
    {
        if (_vm.IsApplying) return;
        var on = HdrBox.IsChecked == true;
        if (on == _vm.Hdr) return;

        // 打开 HDR 会换编码器（H.264 → HEVC Main10），是一次完整重建：
        // 手机上会黑 200–500ms，PC 这边连接不断。
        AddLog(on ? "→ HDR 开（重建编码器，画面会黑一下）" : "→ HDR 关");
        _vm.UserSetHdr(on);
    }

    private void KeyFrameButton_Click(object sender, RoutedEventArgs e)
    {
        if (_session.RequestKeyFrame() is not null) AddLog("→ 请求关键帧");
    }

    // ---- 画面方向（PC 本地） ----
    //
    // 和上面那批回调刻意长得不一样：它们不先问 IsApplying，因为**根本没有回灌**
    // —— 这两个值手机不知道也不关心，不存在「手机改了什么 → 又发回去」的回环。
    // 挡循环的是开头那句「值没变就返回」，它同时挡住了构造时摆控件那两次赋值。

    private void RotationBox_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (RotationBox.SelectedItem is not RotOption option || option.Degrees == _rotation) return;

        _rotation = option.Degrees;
        AddLog($"→ 画面旋转 {option.Label}（本机：预览 + 虚拟摄像头）");
        ApplyViewTransform();

        _settings.Rotation = _rotation;
        _settings.Save();

        // 90°/270° 会换宽高，虚拟摄像头声明的尺寸得跟着走。用户刚点的动作，不等去抖：
        // 会抖的只有 _vm.Size 那一侧，_rotation 是本机存的值。
        _ = SyncVcamGeometryAsync(force: true);
    }

    private void MirrorBox_Changed(object sender, RoutedEventArgs e)
    {
        var on = MirrorBox.IsChecked == true;
        if (on == _mirror) return;

        _mirror = on;
        AddLog(on
            ? "→ 画面水平翻转开（本机：预览 + 虚拟摄像头）"
            : "→ 画面水平翻转关（本机：预览 + 虚拟摄像头）");
        ApplyViewTransform();

        _settings.Mirror = _mirror;
        _settings.Save();
    }

    private void MattingBox_Changed(object sender, RoutedEventArgs e)
    {
        var on = MattingBox.IsChecked == true;
        if (on == _mattingEnabled) return;
        _mattingEnabled = on;
        _settings.MattingEnabled = on;
        _settings.Save();
        ApplyMatting();
        AddLog(on ? "→ PC 抠像开" : "→ PC 抠像关");
    }

    /// <summary>
    /// OBS 插件控制口。请求体是小型 JSON；故意不引第三方 HTTP 框架，
    /// 插件只需发 POST /apply。
    /// </summary>
    private string HandleControlRequest(string path, string body)
    {
        try
        {
            if (path.StartsWith("/state", StringComparison.Ordinal))
            {
                return Dispatcher.Invoke(() => JsonSerializer.Serialize(new
                {
                    ok = true,
                    live = _vm.IsLive,
                    width = _vm.Size?.W ?? 0,
                    height = _vm.Size?.H ?? 0,
                    fps = _vm.Fps?.Value ?? 0,
                    bitrate = _vm.Bitrate,
                    pcMatting = MattingBox.IsChecked == true,
                    rotation = _rotation,
                    mirror = _mirror,
                }));
            }

            if (path.StartsWith("/devices.csv", StringComparison.Ordinal))
            {
                // OBS 插件不引 JSON 库；CSV 足够它把下拉框填出来。
                var lines = _session.Devices
                    .Select(d => $"{EscapeCsv(d.Serial)}|{EscapeCsv(d.State)}|{EscapeCsv(d.Model ?? "")}")
                    .ToList();
                lines.Insert(0, "serial|state|model");
                lines.Insert(1, $"selected|{EscapeCsv(_session.SelectedSerial ?? "")}||");
                return string.Join("\n", lines);
            }

            if (path.StartsWith("/select-device", StringComparison.Ordinal))
            {
                using var doc = JsonDocument.Parse(body);
                var serial = doc.RootElement.TryGetProperty("serial", out var s)
                    ? s.GetString() ?? ""
                    : "";
                Dispatcher.Invoke(() => _session.SelectDevice(serial.Length == 0 ? null : serial));
                return "{\"ok\":true}";
            }

            if (path.StartsWith("/heartbeat", StringComparison.Ordinal))
            {
                // OBS 源还活着。宿主靠这个判断「OBS 已经关了/源被删了」要不要自杀。
                _lastHeartbeat = DateTimeOffset.Now;
                return "{\"ok\":true}";
            }

            if (path.StartsWith("/shutdown", StringComparison.Ordinal))
            {
                Dispatcher.BeginInvoke(Close);
                return "{\"ok\":true}";
            }

            if (body.Length > 0)
            {
                using var doc = JsonDocument.Parse(body);
                var root = doc.RootElement;
                Dispatcher.Invoke(() => ApplyControl(root));
            }
            return "{\"ok\":true}";
        }
        catch (Exception e)
        {
            return JsonSerializer.Serialize(new { ok = false, error = e.Message });
        }
    }

    private static string EscapeCsv(string? value)
    {
        // 这个“CSV”只给 OBS 插件自己解析，唯一要防的是字段里出现分隔符。
        return (value ?? "").Replace("|", "\\|").Replace('\n', ' ').Replace('\r', ' ');
    }

    private void ApplyControl(JsonElement root)
    {
        if (root.TryGetProperty("width", out var w) && w.TryGetInt32(out var width) &&
            root.TryGetProperty("height", out var h) && h.TryGetInt32(out var height) &&
            width > 0 && height > 0 && _vm.HasCaps)
        {
            _vm.UserSetSize(new SizeOption(width, height));
        }

        if (root.TryGetProperty("fps", out var f) && f.TryGetInt32(out var fps) && fps > 0)
        {
            _vm.UserSetFps(new FpsOption(fps));
        }

        if (root.TryGetProperty("bitrate", out var b) && b.TryGetInt32(out var bitrate) && bitrate > 0)
        {
            _vm.Bitrate = bitrate;
        }

        if (root.TryGetProperty("phoneMatting", out var pm) &&
            (pm.ValueKind == JsonValueKind.True || pm.ValueKind == JsonValueKind.False))
        {
            _session.Send(new SettingsPatch().Set("mattingEnabled", pm.GetBoolean()));
        }

        if (root.TryGetProperty("pcMatting", out var cm) &&
            (cm.ValueKind == JsonValueKind.True || cm.ValueKind == JsonValueKind.False))
        {
            MattingBox.IsChecked = cm.GetBoolean();
        }

        if (root.TryGetProperty("rotation", out var r) && r.TryGetInt32(out var degrees) &&
            RotationOptions.FirstOrDefault(o => o.Degrees == degrees) is { } option)
        {
            RotationBox.SelectedItem = option;
        }

        if (root.TryGetProperty("mirror", out var m) &&
            (m.ValueKind == JsonValueKind.True || m.ValueKind == JsonValueKind.False))
        {
            MirrorBox.IsChecked = m.GetBoolean();
        }

        AddLog("OBS 控制口应用了一组设置");
    }

    private void ObsPluginBox_Changed(object sender, RoutedEventArgs e)
    {
        var enabled = ObsPluginBox.IsChecked == true;
        if (enabled == _obsSharedEnabled) return;

        _obsSharedEnabled = enabled;
        _settings.ObsPluginEnabled = enabled;
        _settings.Save();
        try
        {
            if (enabled)
            {
                _obsShared.Start();
                AddLog($"OBS 插件共享内存已启用：{ObsSharedMemoryWriter.MapName}");
            }
            else
            {
                _obsShared.Stop();
                AddLog("OBS 插件共享内存已停用");
            }
        }
        catch (Exception ex)
        {
            _obsSharedEnabled = false;
            ObsPluginBox.IsChecked = false;
            AddLog($"OBS 插件共享内存启动失败：{ex.Message}");
        }
    }

    private void OpenObsCaptureWindow_Click(object sender, RoutedEventArgs e)
    {
        if (_obsCaptureWindow is { IsVisible: true })
        {
            _obsCaptureWindow.Activate();
            return;
        }

        var image = new Image
        {
            Stretch = Stretch.Uniform,
            Source = _preview.Bitmap,
        };
        var window = new Window
        {
            Title = "CamTransmitter OBS",
            Width = 1280,
            Height = 720,
            MinWidth = 320,
            MinHeight = 180,
            Background = Brushes.Black,
            Content = image,
            WindowStartupLocation = WindowStartupLocation.CenterScreen,
            ResizeMode = ResizeMode.CanResize,
            // 普通边框，方便拖动/缩放；OBS 的窗口采集默认只取客户区。
        };

        void Refresh() => image.Source = _preview.Bitmap;
        _preview.BitmapChanged += Refresh;
        _preview.Resumed += Refresh;
        window.Closed += (_, _) =>
        {
            _preview.BitmapChanged -= Refresh;
            _preview.Resumed -= Refresh;
            _obsCaptureWindow = null;
            _obsCaptureImage = null;
        };

        _obsCaptureImage = image;
        _obsCaptureWindow = window;
        window.Show();
        AddLog("OBS 采集窗口已打开：OBS 用「窗口采集」选 CamTransmitter OBS（不要最小化）");
    }

    private void MattingGpuBox_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (MattingGpuBox.SelectedItem is not MattingGpuOption opt ||
            opt.DeviceId == _mattingGpuDevice) return;

        _mattingGpuDevice = opt.DeviceId;
        _settings.MattingGpuDevice = opt.DeviceId;
        _settings.Save();

        MattingStatusText.Text = "正在切换抠像显卡…";
        // 重建 session 会占住解码线程约 1 秒；放后台，别让 UI 卡住。
        _ = Task.Run(() =>
        {
            var status = _preview.SetMattingGpu(opt.DeviceId);
            Dispatcher.BeginInvoke(() =>
            {
                MattingStatusText.Text = status;
                AddLog(status);
            });
        });
    }

    private void MattingBackgroundBox_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (MattingBackgroundBox.SelectedItem is not MattingBackgroundOption opt ||
            opt.Value == _mattingBackground) return;
        _mattingBackground = opt.Value;
        _settings.MattingBackground = opt.Value;
        _settings.Save();
        ApplyMatting();
    }

    private void MattingImagePathBox_Changed(object sender, TextChangedEventArgs e)
    {
        var path = MattingImagePathBox.Text.Trim();
        if (path == _mattingImagePath) return;
        _mattingImagePath = path;
        _settings.MattingImagePath = path;
        _settings.Save();
        ApplyMatting();
    }

    /// <summary>把本机抠像设置塞进渲染器。图片在 UI 线程解码一次，解码线程只拿字节。</summary>
    private void ApplyMatting()
    {
        byte[]? imageBytes = null;
        var imageW = 0;
        var imageH = 0;
        if (_mattingBackground == "image" && _mattingImagePath.Length > 0)
        {
            try
            {
                var bmp = new BitmapImage();
                bmp.BeginInit();
                bmp.CacheOption = BitmapCacheOption.OnLoad;
                bmp.UriSource = new Uri(_mattingImagePath);
                bmp.EndInit();
                var converted = new FormatConvertedBitmap(bmp, PixelFormats.Bgra32, null, 0);
                imageW = converted.PixelWidth;
                imageH = converted.PixelHeight;
                var stride = imageW * 4;
                imageBytes = new byte[stride * imageH];
                converted.CopyPixels(imageBytes, stride, 0);
            }
            catch (Exception ex)
            {
                AddLog($"背景图片打不开（退回纯色）：{ex.Message}");
            }
        }

        _preview.MattingOptions = new MattingOptions(
            _mattingEnabled, _mattingBackground, _settings.MattingSolidArgb,
            imageBytes, imageW, imageH);
    }

    private void VcamBackendBox_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (VcamBackendBox.SelectedItem is not VcamBackendOption opt || opt.Value == _backend) return;

        _backend = opt.Value;
        // 「要重新点一次安装」必须说清楚：光换下拉框不会动系统里已经注册的那个 CLSID，
        // 用户很容易以为「选了就切过去了」，然后发现摄像头还是旧的。
        AddLog($"→ 虚拟摄像头后端：{opt.Label}。换后端之后要重新点一次「安装」才生效。");

        _settings.VcamBackend = _backend;
        _settings.Save();

        // Win11 上选 DirectShow：提示但不拦。MF 才是那条原生路（系统设置、相机 App、
        // 新版 Teams 都认它）；DirectShow 只在给「只按 DirectShow 枚举摄像头」的老应用
        // 用时才有必要 —— 两个不是平级关系，不能因为「用户能选」就默认一样好。
        if (_backend == AppSettings.VcamBackendDshow && AppSettings.IsWindows11OrGreater())
        {
            AddLog("提示：这台机器是 Windows 11，Media Foundation 才是原生那条路。" +
                   "DirectShow 只在老应用用得到时再选，不是更高级的那个。");
        }

        // 换后端后「装没装」问的是另一个 CLSID，刚才那个答案作废。先把按钮摆成「还没装」，
        // 再立刻后台重查一次真实状态，别让用户看到一秒「已安装」的旧答案。
        _vcamInstalled = false;
        ApplyVcamButtons();
        RefreshVcamInstallState();
        UpdateVcamStatus();
    }

    /// <summary>把当前的角度/翻转贴到预览图上。换过分辨率（换了 Bitmap）之后也要再叫一次。</summary>
    private void ApplyViewTransform()
    {
        // ★ 同一个方向要同时喂给两处：屏幕上那个 LayoutTransform，**和**
        // 发给虚拟摄像头的像素（解码线程每帧读预览器上的那份，所以 180°/纯翻转
        // 这种不换尺寸的角度也能立刻生效）。
        _preview.ViewTransform = (_rotation, _mirror);

        // 尺寸取的是**位图自己的像素数**：WPF 在 96 DPI 下把位图像素当 DIP 用，
        // 所以 LayoutTransform 里的平移补偿可以直接按这个数算，不用管窗口缩放
        // ——那是它之后才做的另一层变换。
        var bmp = _preview.Bitmap;
        PreviewImage.LayoutTransform = BuildViewTransform(
            _rotation, _mirror, bmp?.PixelWidth ?? 0, bmp?.PixelHeight ?? 0);
    }

    /// <summary>
    /// 预览那一侧的 LayoutTransform：「顺时针转 <paramref name="rotation"/> 度，再按
    /// <paramref name="mirror"/> 在显示空间里左右对调」。
    ///
    /// 线性部分**只从 Core 那份定义取**（<see cref="Nv12Transform.Matrix"/>）——
    /// 发给虚拟摄像头的那一路用的是同一份，两边靠 <c>ctprobe rotate</c> 逐像素对账。
    /// 各写一套正是这个项目最防的「预览是正的、发出去的流是歪的」。
    ///
    /// 「两条路共用一份定义」指的是**方向本身**，不是同一种做法：
    /// 预览这边是 WPF 的 LayoutTransform（GPU 合成、每帧成本为零，90°/270° 的
    /// 宽高互换由布局系统自己处理），发帧那边是在 NV12 上真的搬一次像素
    /// （见 <c>Nv12Transform.Copy</c>）。
    ///
    /// 预览这条路的**像素一个都不动**：把 8 MB 的 BGRA 每帧转一遍会和 4K60 的软解
    /// 抢同一条解码线程 —— 那正是当初把它做成 LayoutTransform 的理由。
    /// </summary>
    private static Transform BuildViewTransform(int rotation, bool mirror, double w, double h)
    {
        // WPF 的矩阵是行向量约定：x' = x*M11 + y*M21 + OffsetX。（平移不在这份定义里 ——
        // 那是布局系统特有的，见下。）
        var (m11, m12, m21, m22) = Nv12Transform.Matrix(rotation, mirror);

        // 镜像会把坐标压到负半轴，而 LayoutTransform 要一个从原点起的框，
        // 否则元素会画到布局槽外面。算一遍外接矩形再平移回来。
        // 起点取 0 就够：(0,0) 在这个线性部分下恒映射到自己，所以最小值永远 ≤ 0。
        double minX = 0, minY = 0;
        foreach (var (x, y) in new[] { (0.0, 0.0), (w, 0.0), (0.0, h), (w, h) })
        {
            minX = Math.Min(minX, x * m11 + y * m21);
            minY = Math.Min(minY, x * m12 + y * m22);
        }

        return new MatrixTransform(new Matrix(m11, m12, m21, m22, -minX, -minY));
    }

    protected override void OnSourceInitialized(EventArgs e)
    {
        base.OnSourceInitialized(e);
        UpdateHdrNote();
        _vm.PropertyChanged += (_, args) =>
        {
            if (args.PropertyName is nameof(StreamViewModel.HdrAvailable)
                or nameof(StreamViewModel.Hdr)
                or nameof(StreamViewModel.SessionState))
            {
                UpdateHdrNote();
            }

            if (_vm.HasCaps) CapsHint.Visibility = Visibility.Collapsed;
        };
    }

    /// <summary>
    /// 虚拟摄像头那一侧现在到底怎么样了。**每秒一拍，在 UI 线程上。**
    ///
    /// 顺手**探一下段**：段存在和「有没有帧在流」是两件事。用户是在相机 App 里选中这个
    /// 摄像头、Frame Server 把 DLL 加载起来的那一刻段才生出来的，而解码线程只在有帧可发时
    /// 才顺带去开 —— 手机没推流的话，界面就永远不知道段到底建出来没有。
    /// 打开一次之后 <see cref="SharedMemoryWriter.TryOpen"/> 是常数时间返回的，探起来不要钱。
    /// </summary>
    private void UpdateObsStatus(int viewers)
    {
        var url = $"tcp://127.0.0.1:{ObsFlvServer.DefaultPort}";
        ObsTcpStatus.Text = viewers > 0
            ? $"{url} — {viewers} 个 OBS 连接"
            : $"{url} — 等待 OBS 连接";
    }

    private void UpdateVcamStatus()
    {
        // 两个后端「怎么算上线」完全不是一回事：MF 靠 vcamctl start 那个宿主进程，
        // DirectShow 靠注册 + 有没有应用打开它，所以状态机分两条。分开写比塞一个
        // 「backend == dshow」的三元表达式到每一行里清楚得多。
        if (_backend == AppSettings.VcamBackendDshow)
        {
            UpdateDshowStatus();
            return;
        }

        // 谁在建这个摄像头，比段本身还靠前一层 —— 设备都没了的话，段是死是活都无所谓了。
        var host = VcamHostRunning();
        if (host != _vcamHostWas)
        {
            _vcamHostWas = host;
            AddLog(host
                ? "虚拟摄像头：设备已上线（创建它的那个进程在跑）。"
                : "虚拟摄像头：没上线 —— 没有任何程序在创建它。");
        }

        if (!host)
        {
            // 建它的进程一走，设备就从系统里消失了（--lifetime session 的语义）。
            // 而**段可能还挂在我们这儿**（是这个进程打开的映射撑着它），
            // 那种「段在、但没人读得到」的状态比「段没建」更容易骗人，得先说清楚。
            VcamDot.Fill = _bad;
            VcamStatus.Text = DescribeVcamOffline();
            return;
        }

        if (!_vcam.IsOpen) _vcam.TryOpen();

        if (!_vcam.IsOpen)
        {
            // 设备在线、段还没建：段是 DLL 被加载的那一刻建的，也就是**得先有程序打开它**。
            VcamDot.Fill = _warn;
            VcamStatus.Text = "虚拟摄像头：设备在线，但还没有程序在用它 —— " +
                              "去相机 App 里选「CamTransmitter」（段要等它被打开才建出来）";
            return;
        }

        var geometry = $"{_vcam.Width}×{_vcam.Height}";

        // 尺寸对不上是**整帧丢**，那边会停在上一帧 —— 比「没画面」更难查，所以最优先说。
        if (_vcam.GeometryMismatch)
        {
            VcamDot.Fill = _bad;
            VcamStatus.Text =
                $"虚拟摄像头：段是 {geometry}，收到的帧尺寸对不上 —— 整帧在丢，那边会停在上一帧";
            return;
        }

        var frames = _vcam.PublishedFrames;
        if (frames == 0)
        {
            VcamDot.Fill = _warn;
            VcamStatus.Text = $"虚拟摄像头：已连上段 {geometry}，但一帧都还没发出去";
            return;
        }

        // 段还开着、手机停了的时候，这个数字会一直涨 —— 那本身就是答案
        // （「那边画面不动了」到底是手机停了还是段没了，一眼就能分开）。
        var age = TimeSpan.FromMilliseconds(Environment.TickCount64 - _vcam.LastPublishTicks);
        VcamDot.Fill = age < TimeSpan.FromSeconds(2) ? _good : _warn;
        VcamStatus.Text = $"虚拟摄像头：{geometry} · 已发 {frames} 帧 · 最近 {DescribeAge(age)}";
    }

    /// <summary>
    /// DirectShow 后端的状态行。它没有 MF 那个「vcamctl start」宿主进程，判据只有三样：
    /// 注册了吗 / 段在不在 / 发了多少帧 —— 和任务要求一一对应。
    ///
    /// 段名走的是 <see cref="SharedMemoryWriter.TryOpen"/> 的 Local\ 候选：DirectShow 滤镜
    /// 在消费进程里建 <c>Local\</c> 段，写方两个候选都试、连上哪个算哪个，所以这里照样用
    /// <see cref="_vcam"/>，不用知道后端。
    /// </summary>
    private void UpdateDshowStatus()
    {
        if (!_vcamInstalled)
        {
            VcamDot.Fill = _bad;
            VcamStatus.Text = "虚拟摄像头（DirectShow）：还没安装 —— 点右边「安装虚拟摄像头」（会弹一次 UAC）";
            return;
        }

        if (!_vcam.IsOpen) _vcam.TryOpen();

        if (!_vcam.IsOpen)
        {
            // 装了、但还没有应用打开它。DirectShow 没有「启动」，要催的是「去应用里选」。
            // 用**FriendlyName**：下拉列表里显示的就是它，实例名只在注册表里（见 VcamCli）。
            VcamDot.Fill = _warn;
            VcamStatus.Text = "虚拟摄像头（DirectShow）：已安装，但还没有程序在用它 —— " +
                              $"在要用它的软件里选一次「{VcamCli.DshowFilterFriendlyName}」" +
                              "（装了就在，不用点「启动」）";
            return;
        }

        var geometry = $"{_vcam.Width}×{_vcam.Height}";

        // 尺寸对不上是**整帧丢**，那边会停在上一帧 —— 比「没画面」更难查，所以最优先说。
        if (_vcam.GeometryMismatch)
        {
            VcamDot.Fill = _bad;
            VcamStatus.Text =
                $"虚拟摄像头（DirectShow）：段是 {geometry}，收到的帧尺寸对不上 —— 整帧在丢，那边会停在上一帧";
            return;
        }

        var frames = _vcam.PublishedFrames;
        if (frames == 0)
        {
            VcamDot.Fill = _warn;
            VcamStatus.Text = $"虚拟摄像头（DirectShow）：已连上段 {geometry}，但一帧都还没发出去";
            return;
        }

        var age = TimeSpan.FromMilliseconds(Environment.TickCount64 - _vcam.LastPublishTicks);
        VcamDot.Fill = age < TimeSpan.FromSeconds(2) ? _good : _warn;
        VcamStatus.Text = $"虚拟摄像头（DirectShow）：{geometry} · 已发 {frames} 帧 · 最近 {DescribeAge(age)}";
    }

    // ---- 虚拟摄像头：装 / 卸 / 启 / 停 ----

    /// <summary>
    /// 后台探一次「装没装」，回来摆按钮。
    ///
    /// **不在每秒那一拍里同步查。** 注册表读本身很便宜，但它跑在 UI 线程上，
    /// 而这个定时器已经扛着解码统计和状态行；能挪到后台的就别往上加。
    /// 带 in-flight 闸门是因为一拍 1 秒、而一次查询可能跨过下一拍。
    /// </summary>
    private async void RefreshVcamInstallState()
    {
        if (_vcamProbeInFlight) return;
        _vcamProbeInFlight = true;

        // 拷一份后端再进 Task.Run：查询期间用户可能改了后端，闭包直接读字段会读到
        // 中途被换掉的值，把「这个后端装没装」答成「那个后端装没装」。
        var backend = _backend;

        try
        {
            _vcamInstalled = await Task.Run(() => VcamCli.IsRegistered(backend));
            ApplyVcamButtons();
        }
        finally
        {
            _vcamProbeInFlight = false;
        }
    }

    /// <summary>
    /// 按「有没有 vcamctl / 装没装 / 在不在跑」摆那两个按钮的文案和可用性。
    ///
    /// 「在不在跑」用 <see cref="VcamHostRunning"/> —— 它认进程名，所以**别人在终端里起的
    /// vcamctl 这里也看得见**，不只是我们自己起的那个。
    /// </summary>
    private void ApplyVcamButtons()
    {
        if (_vcamCli is null)
        {
            // 这个构建没带原生侧（csproj 里那几条是条件项）。按钮和后端下拉框都点不动，
            // 为什么由状态行说。
            VcamBackendBox.IsEnabled = false;
            VcamInstallButton.IsEnabled = false;
            VcamRunButton.IsEnabled = false;
            return;
        }

        VcamBackendBox.IsEnabled = !_vcamBusy && !_vcamGeometryBusy;

        VcamInstallButton.Content = _vcamInstalled ? "卸载虚拟摄像头" : "安装虚拟摄像头";
        VcamInstallButton.IsEnabled = !_vcamBusy && !_vcamGeometryBusy;

        if (_backend == AppSettings.VcamBackendDshow)
        {
            // DirectShow 没有「启动/停止」：滤镜在消费进程里，注册之后只要被某个应用枚举到
            // 就在。这里置灰而不是为了按钮对称去启动一个根本不存在的宿主 —— 界面不撒谎
            // 优先于按钮对称。原因同时写在 ToolTip 和状态行里。
            VcamRunButton.Content = "启动";
            VcamRunButton.IsEnabled = false;
            VcamRunButton.ToolTip =
                "DirectShow 的摄像头只要装了就在 —— 在用它的软件里选一次" +
                $"「{VcamCli.DshowFilterFriendlyName}」，没有「启动」这个动作。";
            return;
        }

        VcamRunButton.ToolTip = null;

        var running = VcamHostRunning();

        // 没装的时候别让点「启动」—— vcamctl start 会回一句「先去 register」，
        // 那句话原样摆给用户等于没说。
        VcamRunButton.Content = running ? "停止" : "启动";
        VcamRunButton.IsEnabled = !_vcamBusy && !_vcamGeometryBusy && (_vcamInstalled || running);
    }

    // ---- 虚拟摄像头：让声明的几何跟上手机流 + 本机方向 ----

    /// <summary>
    /// 手机推多大 + 本机画面方向是什么 → 虚拟摄像头该声明成多大、多少帧。
    /// 还没握过手（<see cref="StreamViewModel.Size"/> 是 null）返回 null。
    /// </summary>
    private (int Width, int Height, int Fps)? DesiredVcamGeometry()
    {
        if (_vm.Size is not { } size || _vm.Fps is not { } fps) return null;
        if (size.W <= 0 || size.H <= 0 || fps.Value <= 0) return null;

        return VcamGeometry.For(size.W, size.H, fps.Value, _rotation, _mirror);
    }

    /// <summary>
    /// 开局读一次 <c>vcamrc</c> 里现在生效的几何，当作「已经对齐了」的基准。
    ///
    /// 不读这一次的后果很具体：<see cref="_vcamGeometrySynced"/> 一直是 null，
    /// 于是第一次观察必然判成「变了」—— 开 App 时那个正在跑的摄像头会被白重启一遍。
    /// </summary>
    private async Task SeedVcamGeometryAsync()
    {
        try
        {
            if (_vcamCli is not null) _vcamGeometrySynced = await _vcamCli.ReadGeometryAsync();
        }
        catch (Exception e)
        {
            AddLog($"虚拟摄像头：读当前几何失败 —— {e.Message}");
        }
        finally
        {
            _vcamGeometrySeeded = true;
        }
    }

    /// <summary>
    /// 让虚拟摄像头对外声明的几何跟上「手机流的尺寸 + 本机画面方向」。
    /// <b>每次观察调一次</b>：每秒那一拍、<c>evt:state</c>、用户改旋转，三个地方都叫它，
    /// 去抖和判重都在这里面。
    ///
    /// 为什么要去抖：<c>evt:state</c> 会因为换镜头、开关 HDR、编码器重建在 100–300ms 内
    /// 抖一下尺寸，而这里一旦动手就是**把设备从系统里拆掉再建回来**。不挡的话，
    /// 一次抖动会被放大成一串「摄像头消失 / 重现」。
    /// 判据是「<b>连着两次观察</b>看到同一个值」：抖动的每个值都不一样，攒不出两拍；
    /// 而真的换到某个尺寸，一秒左右就攒满了。观察点同时来自每秒那一拍和 <c>evt:state</c>，
    /// 所以 200ms 内连着两条内容相同的 state 也算数 —— 那本来就是「稳定」的证据。
    /// </summary>
    /// <param name="force">
    /// 跳过去抖。只给**用户刚点的那个动作**用（改旋转、点启动）：那些值是本机存的、
    /// 不会抖，让用户等一秒才看到反应没道理。抖动只发生在 <c>_vm.Size</c> 那一侧。
    /// </param>
    private async Task SyncVcamGeometryAsync(bool force = false)
    {
        // 没带 vcamctl：写不了 vcamrc，也没人会读它。
        if (_vcamCli is null || _vcamGeometryBusy) return;

        // 还没读出「现在生效的是什么」—— 这时候比较没有意义，等种子落地。
        if (!_vcamGeometrySeeded) return;

        if (DesiredVcamGeometry() is not { } target)
        {
            // 还没握过手。**什么都不做**，段保持原样 —— 这会儿去写一个猜出来的几何，
            // 就是把「我们不知道」变成一个设备上看得见的错误尺寸。
            ResetGeometryDebounce();
            return;
        }

        if (target == _vcamGeometrySynced)
        {
            // 已经是这个几何了。清掉去抖状态：后面再变要从头数两拍。
            ResetGeometryDebounce();
            return;
        }

        if (!force)
        {
            if (target == _vcamGeometryPending) _vcamGeometryStreak++;
            else (_vcamGeometryPending, _vcamGeometryStreak) = (target, 1);

            if (_vcamGeometryStreak < 2) return;
        }

        ResetGeometryDebounce();
        _vcamGeometryBusy = true;
        ApplyVcamButtons();

        // 设备原来的下场：它现在在跑，而这一轮会把它拆掉 —— 所以最后要负责放回去。
        // DirectShow 没有那个宿主进程，wasRunning 恒为 false，下面那套拆/建自然不会跑。
        var wasRunning = _backend == AppSettings.VcamBackendDshow ? false : VcamHostRunning();
        var deviceRestored = false;

        try
        {
            if (_backend == AppSettings.VcamBackendDshow)
            {
                // DirectShow 不重启任何东西：滤镜在消费进程里，媒体类型是它被加载时一次性
                // 协商的，中途改不了。这里只写 vcamrc —— 已经在用它的软件要重新打开一次
                // 摄像头，才会按新尺寸出声明的。
                var dshowGot = await _vcamCli.SetGeometryCheckedAsync(target.Width, target.Height, target.Fps, AddLog);
                if (dshowGot is { } dshowActual)
                {
                    _vcamGeometrySynced = dshowActual;
                    AddLog($"虚拟摄像头（DirectShow）：几何已写入 {dshowActual.Width}×{dshowActual.Height}@{dshowActual.Fps} fps。" +
                           "已经在用它的软件要重新打开一次摄像头才会按新尺寸出声明的（DirectShow 不会中途改媒体类型）。");
                }
                // 写失败 / 被夹：原因 SetGeometryCheckedAsync 已经打进日志了，这里不用再补。
                return;
            }

            if (wasRunning)
            {
                AddLog($"虚拟摄像头：画面几何变成 {target.Width}×{target.Height}@{target.Fps} fps，" +
                       "正在重启设备 —— 用它的软件（相机 App、会议软件）要重新选一次这个摄像头，" +
                       "切换期闪一下彩条是预期的。");

                var stop = await _vcamCli.StopAsync();
                if (!stop.Ok) AddLog($"虚拟摄像头：{stop.Describe("停止")}");

                // ★ 必须等到进程**真的**没了再往下走。
                // 用进程名轮询而不是 WaitForExit：终端里手工起的 vcamctl 也要认
                // （_vcamProcess 只覆盖我们自己起的那个）。而两个实例同时建同一个设备，
                // 表现就是「什么错都不报，就是没画面」。
                if (!await WaitForVcamHostGoneAsync(TimeSpan.FromSeconds(5)))
                {
                    AddLog("虚拟摄像头：vcamctl 还没退干净 —— 这一轮不改几何了，也不另起一个实例。" +
                           "先点「停止」，或者去任务管理器里看一眼那个进程。");

                    // 故意**不**放回去：设备还是原来那个（配置也一个字没写），
                    // 这会儿再起一个才是真把它搞坏。
                    deviceRestored = true;
                    return;
                }
            }

            // 顺序是**先停后写**。反过来（先写后停）几何写失败时相机已经拆了，
            // 用户面对一个凭空消失的摄像头，而配置其实没变；先写则不会写坏正在跑的实例
            // ——运行中的实例不重读段头。
            var got = await _vcamCli.SetGeometryCheckedAsync(target.Width, target.Height, target.Fps, AddLog);

            if (got is { } actual)
            {
                _vcamGeometrySynced = actual;

                if (!wasRunning)
                {
                    // 设备没在跑的时候写配置是「先备好」：用户点「启动」时按的就是它。
                    // 不说清楚会让人以为已经生效了 —— 而那个设备还没出生。
                    AddLog($"虚拟摄像头：几何已改为 {actual.Width}×{actual.Height}@{actual.Fps} fps，" +
                           "下次「启动」就按它建。");
                }
                else
                {
                    // 写方（SharedMemoryWriter）每帧重读段头，几何一变它自己会打一行
                    // 「段头改了几何」——**那一行才是「真的落地了」**，这一行只说明我们写进去了。
                    AddLog($"虚拟摄像头：几何已写入 {actual.Width}×{actual.Height}@{actual.Fps} fps；" +
                           "要等日志里出现写方那句「段头改了几何」才算真的生效。");
                }
            }
            else
            {
                // 写失败 / 被夹（原因 SetGeometryCheckedAsync 已经打进日志了）。
                // 设备**不能就这个样留在外面**：它已经从系统里消失了，再起一次至少
                // 让用户拿回一个能用的（几何是旧的）设备，而不是「刚才还在、现在没了」。
                AddLog("虚拟摄像头：几何没改成 —— 按原样把设备放回去，声明的是旧几何。");
            }

            if (wasRunning)
            {
                StartVcamHost();
                deviceRestored = true;
            }
        }
        catch (Exception e)
        {
            AddLog($"虚拟摄像头：换几何时出错 —— {e.Message}");
        }
        finally
        {
            // 兜底：半路抛异常（比如 vcamctl 起不来）时设备已经拆掉了，
            // 那时候把它放回去 —— 「尺寸是旧的」比「摄像头没了」轻得多。
            if (wasRunning && !deviceRestored) StartVcamHost();

            _vcamGeometryBusy = false;
            ApplyVcamButtons();
            UpdateVcamStatus();
        }
    }

    private void ResetGeometryDebounce()
    {
        _vcamGeometryPending = null;
        _vcamGeometryStreak = 0;
    }

    /// <summary>
    /// 等 <c>vcamctl</c> 进程真的消失，最多等 <paramref name="timeout"/>。
    /// 退不干净返回 false —— 调用方必须据此**放弃这一轮**，不能硬起第二个实例。
    /// </summary>
    private static async Task<bool> WaitForVcamHostGoneAsync(TimeSpan timeout)
    {
        var deadline = Environment.TickCount64 + (long)timeout.TotalMilliseconds;

        while (VcamHostRunning())
        {
            if (Environment.TickCount64 >= deadline) return false;
            await Task.Delay(100);
        }

        return true;
    }

    /// <summary>
    /// 装 / 卸。<b>只做这一个动作</b> —— 装完要不要顺手起，是用户的决定。
    ///
    /// 这是界面上唯一会弹 UAC 的地方：vcamctl 的 register / unregister 要写
    /// <c>%ProgramFiles%</c> 和 HKLM，而本程序自己是 asInvoker（见 app.manifest）。
    /// </summary>
    private async void VcamInstallButton_Click(object sender, RoutedEventArgs e)
    {
        // 几何同步那边正在拆设备重建的时候别动 DLL：那会把「重启一下」变成
        // 「装的那个东西中途被卸了」，两边的错误都不好复现。
        if (_vcamCli is null || _vcamBusy || _vcamGeometryBusy) return;

        // 点下去的那一刻是「装」还是「卸」、装的是哪个后端，先记下来：
        // await 回来时 _vcamInstalled / _backend 都可能已经变了。
        var backend = _backend;
        var display = VcamBackendDisplay(backend);
        var uninstall = _vcamInstalled;
        var what = uninstall ? "卸载" : "安装";

        _vcamBusy = true;
        ApplyVcamButtons();

        try
        {
            if (uninstall)
            {
                AddLog($"虚拟摄像头（{display}）：正在{what}（这一步会弹一次 UAC）…");
                LogVcamResult(what, await _vcamCli.UnregisterAsync(backend));
            }
            else
            {
                // 安装 = **一条命令、一次 UAC**。另一个后端由 `vcamctl register` 自己在
                // 同一次提权里卸掉（native 侧 Main.cpp 的第 5 步），因为「系统里同时只留
                // 一个 CamTransmitter」这条规矩的权威在那边：两个后端都注册上，设备列表里
                // 会冒出两个同名摄像头，而写方只往一个段里发帧 —— 用户随手选的那个多半
                // 是没画面的那个，表现像「有时好有时坏」。
                //
                // ⚠️ 别在这里顺手补一次 `UnregisterAsync(other)`：那会**多弹一次 UAC**，
                //    而 native 那一步本来就在做同一件事。界面这一侧只负责说清会发生什么。
                var other = VcamBackendDisplay(OtherVcamBackend(backend));
                AddLog($"虚拟摄像头（{display}）：正在安装（会弹一次 UAC；vcamctl 会在同一次" +
                       $"提权里把 {other} 也卸干净，系统里只留一个 CamTransmitter）…");
                LogVcamResult("安装", await _vcamCli.RegisterAsync(backend));
            }
        }
        catch (Exception ex)
        {
            // 提权、临时文件、cmd 拼串都在这一路上，每一步都可能抛。兜住 ——
            // 界面继续能用，原因进日志。
            AddLog($"虚拟摄像头：{what}失败 —— {ex.Message}");
        }
        finally
        {
            _vcamBusy = false;
            // 立刻重查，别等下一拍：刚点完，按钮得马上对上结果。
            _vcamInstalled = await Task.Run(() => VcamCli.IsRegistered(backend));
            ApplyVcamButtons();
            UpdateVcamStatus();
        }
    }

    /// <summary>
    /// 把 <c>vcamctl</c> 这次调用的**全部输出**逐行写进日志，而不是只留它最后那句结论。
    ///
    /// 装 / 卸是这个界面上唯一会改系统全局状态的动作，而它的证据全在中途那几行里：
    /// 拷的是哪个 DLL、<c>InprocServer32</c> 读回来是什么、设备类别那一栏指向谁、
    /// 另一个后端是「已卸掉」还是「本来就没装」。只留一句「√ 注册完成」的话，
    /// 事后想回答「现在到底装成什么样了」就只剩再去跑一遍 <c>reg query</c> 这一条路 ——
    /// 而那正是装进界面的意义所在。
    ///
    /// 输出是**提权进程**写的：<c>RunElevatedAsync</c> 用 <c>cmd /c … &gt; 文件</c> 兜回来的，
    /// 所以 stderr 也在这份 stdout 文本里（每条 <c>×</c> 那行就是它的报错）。
    /// </summary>
    private void LogVcamResult(string what, VcamResult r)
    {
        // UAC 被取消时没有任何输出（进程压根没起来），只有这一个特例要单独说。
        if (r.ExitCode == VcamResult.Cancelled)
        {
            AddLog($"虚拟摄像头：{r.Describe(what)}");
            return;
        }

        AddLog(r.Ok
            ? $"虚拟摄像头：{what}完成"
            : $"虚拟摄像头：{what}失败（vcamctl 退出 {r.ExitCode}）—— 下面是它的原话");

        foreach (var raw in r.StdOut.Split('\n'))
        {
            var line = raw.TrimEnd('\r', ' ', '\t');
            if (line.Length > 0) AddLog($"  │ {line}");
        }
    }

    /// <summary>启 / 停。两个都不需要提权（start 默认 <c>--access user</c>，stop 走 Local 命名事件）。</summary>
    private async void VcamRunButton_Click(object sender, RoutedEventArgs e)
    {
        if (_vcamCli is null || _vcamBusy) return;

        _vcamBusy = true;
        ApplyVcamButtons();

        try
        {
            if (VcamHostRunning())
            {
                var result = await _vcamCli.StopAsync();
                AddLog($"虚拟摄像头：{result.Describe("停止")}");
                if (result.Tail.Length > 0) AddLog($"vcamctl: {result.Tail}");

                // 子进程退出是异步的，按钮要等下一拍（≤1 秒）才翻回「启动」；
                // 「真退了」那条日志由 Exited 处理器写，它带着退出码。
            }
            else
            {
                // ★ 起之前先把 vcamrc 对齐一次。设备**只在自己被创建的那一刻**读那个配置，
                // 而它上一次是拿旧值建出来的：不对齐的话，用户会因为「改了分辨率但摄像头
                // 还是小的」而反复点这个按钮。
                await SyncVcamGeometryAsync(force: true);
                StartVcamHost();
            }
        }
        catch (Exception ex)
        {
            AddLog($"虚拟摄像头：操作失败 —— {ex.Message}");
        }
        finally
        {
            _vcamBusy = false;
            ApplyVcamButtons();
            UpdateVcamStatus();
        }
    }

    /// <summary>
    /// 起 <c>vcamctl start</c>：它把虚拟摄像头建出来，然后**自己阻塞着**等停止信号。
    ///
    /// 输出按 <c>DataReceived</c> 收，**不能用 ReadToEndAsync** —— start 是长驻的，
    /// 「读到结尾」就是永远不返回。回调跑在 IOCP 线程上，所以一律经 <see cref="Dispatch"/> 回 UI 线程。
    /// </summary>
    private void StartVcamHost()
    {
        if (_vcamCli is null) return;

        try
        {
            var process = _vcamCli.StartCamera();
            _vcamProcess = process;

            process.OutputDataReceived += (_, e) =>
            {
                if (e.Data is { Length: > 0 } line) Dispatch(() => AddLog($"vcamctl: {line}"));
            };
            process.ErrorDataReceived += (_, e) =>
            {
                if (e.Data is { Length: > 0 } line) Dispatch(() => AddLog($"vcamctl ! {line}"));
            };

            // Exited 只能在我们还持有进程对象时可靠地报「它走了」——关窗时我们会把
            // RaisingEvents 关掉（见 Closed），因为那时候这个窗口已经在拆了。
            process.EnableRaisingEvents = true;
            process.Exited += (_, _) => Dispatch(() =>
            {
                AddLog($"虚拟摄像头：vcamctl start 退出了（退出码 {TryExitCode(process)}）—— " +
                       "设备会从系统里消失");
                _vcamProcess = null;
                ApplyVcamButtons();
            });

            process.BeginOutputReadLine();
            process.BeginErrorReadLine();

            AddLog("虚拟摄像头：已启动 vcamctl start —— 设备要一两秒才会出现在「相机」App 的摄像头列表里");
        }
        catch (Exception ex)
        {
            AddLog($"虚拟摄像头：启动失败 —— {ex.Message}");
        }
    }

    /// <summary>
    /// 读子进程退出码。刚退出、句柄已经放掉的时候会抛 —— 报个「?」就够了，
    /// 这一行是日志，不是判据。
    /// </summary>
    private static string TryExitCode(System.Diagnostics.Process process)
    {
        try { return process.ExitCode.ToString(); }
        catch (InvalidOperationException) { return "?"; }
    }

    /// <summary>后端词 → 下拉框里的显示名，日志里给用户看的那一个。</summary>
    private static string VcamBackendDisplay(string backend)
        => VcamBackendOptions.First(o => o.Value == backend).Label;

    /// <summary>另一个后端。系统里同时只留一个 CamTransmitter，装这个就得卸那个。</summary>
    private static string OtherVcamBackend(string backend)
        => backend == AppSettings.VcamBackendDshow ? AppSettings.VcamBackendMf : AppSettings.VcamBackendDshow;

    /// <summary>
    /// 「摄像头没出现在系统里」时说清下一步该点哪儿。三种成因的下一步完全不同，
    /// 混成一句话就把人引到错的方向上：这个构建没带 vcamctl（去编译原生侧）、
    /// 还没注册（点安装，会弹 UAC）、注册了但没起（点启动）。
    ///
    /// 按钮就在这一行的右边，所以文案只说点哪个 —— 不再让人去开终端跑命令。
    /// </summary>
    private string DescribeVcamOffline()
    {
        if (_vcamCli is null)
        {
            return "虚拟摄像头：这个构建里没带 vcamctl.exe —— 先在 pc\\native 跑一次 build-native.cmd";
        }

        return _vcamInstalled
            ? "虚拟摄像头：没上线 —— 点右边「启动」，这个摄像头才会出现在系统里"
            : "虚拟摄像头：还没安装 —— 点右边「安装虚拟摄像头」（会弹一次 UAC）";
    }

    private static string DescribeAge(TimeSpan age) => age.TotalSeconds switch
    {
        < 60 => $"{age.TotalSeconds:0.0} 秒前",
        < 3600 => $"{age.TotalMinutes:0} 分钟前",
        _ => $"{age.TotalHours:0.0} 小时前",
    };

    /// <summary>
    /// 有没有进程在创建这个虚拟摄像头。
    ///
    /// 摄像头是 <c>vcamctl start</c> 用 <c>MFCreateVirtualCamera</c> 建出来的，而它默认用
    /// <c>--lifetime session</c> —— **建它的进程一退，设备就从系统里消失了**（见 vcamctl 的用法说明）。
    /// 所以「那个进程还在不在」就是「这个摄像头现在存不存在」。
    ///
    /// ⚠️ 这个代理只在默认用法下成立。将来要是改由常驻服务来建（或者有人用
    /// <c>--lifetime system</c> 建了个跨重启的设备），这里得换成真的设备枚举 ——
    /// <c>vcamctl list</c> 干的那件事。
    /// </summary>
    private static bool VcamHostRunning()
    {
        try
        {
            var running = System.Diagnostics.Process.GetProcessesByName("vcamctl");
            var any = running.Length > 0;
            foreach (var p in running) p.Dispose();
            return any;
        }
        catch (Exception e) when (e is InvalidOperationException
            or System.ComponentModel.Win32Exception)
        {
            // 连进程列表都读不到的时候，说「没上线」比不吭声强：
            // 这一行是用来催人去看一眼的，宁可误报也别让人以为一切正常。
            return false;
        }
    }

    private void UpdateDecodeStats()
    {
        if (!_vm.IsLive)
        {
            DecodeStats.Text = "";
            _wasLive = false;
            _vm.SetStalled(false);
            return;
        }

        // 手机刚开始推流这一拍，把「最后一包」的基准打在这儿。
        // 不在构造时打，是因为「连上了、但手机还没点开始」不算停滞；
        // 但完全不打的话，「报了推流中却一个包都没来」就会被同一个「还没有基准」
        // 一直放过 —— 那恰恰是要抓的故障（MIX Flip 折叠态 HAL 卡死就是这个样子）。
        if (!_wasLive)
        {
            _wasLive = true;
            _preview.ResetStallClock();
        }

        if (_preview.TimeSinceLastPacket > StallTimeout)
        {
            // 状态栏那行已经在说「已连接，但没有画面」了。这里再挂一个冻住的
            // 「解码 58.0 fps」只会自相矛盾 —— 那是最后一个包还在时的读数。
            _vm.SetStalled(true);
            DecodeStats.Text = "";
            StatusDot.Fill = _warn;
            return;
        }

        _vm.SetStalled(false);
        StatusDot.Fill = _good;

        var skipped = _preview.SkippedFrames;
        var text = $"解码 {_preview.DecodedFps:0.0} fps";

        // 只有真丢了才提。平时一直挂个「丢 0」是噪音，会让人对这条统计脱敏。
        if (skipped > 0) text += $" · 丢 {skipped}";

        DecodeStats.Text = text;
    }

    private void UpdateHdrNote()
    {
        HdrNote.Text = !_vm.HdrAvailable
            ? "这台设备的相机没有声明 10-bit 动态范围档位，HDR 用不了"
            : "打开会换成 HEVC Main10（HLG）。编码器编不出来的话手机端会自动退回 SDR。";
    }
}
