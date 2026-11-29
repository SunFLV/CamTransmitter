using System.Collections.Concurrent;
using System.IO;
using System.Runtime.InteropServices;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Threading;
using CamTransmitter.Core;
using CamTransmitter.Decode;

// System.Windows.Media 也有个 PixelFormat（而且是结构体不是枚举），
// 和 Decode 的那个撞名。这里只认解码层的。
using DecodePixelFormat = CamTransmitter.Decode.PixelFormat;

namespace CamTransmitter.App;

/// <summary>
/// 把收到的帧包变成屏幕上的画面：<c>解码 → 转 BGRA → 写进 WriteableBitmap</c>。
///
/// **三条设计约束，都不是可选的：**
///
/// 1. **解码不能在 UI 线程上。** 4K60 的 HEVC Main10 软解实测约 58 fps，
///    那是几个核的活。放 UI 线程上，窗口拖动、点按钮全会卡。
///
/// 2. **配置包必须和视频包走同一条队列。** 配置包意味着「后面全是新编码格式 /
///    新分辨率」，处理它要 <c>avcodec_free_context</c> —— 解码线程正在用的时候去释放，
///    是即崩。排队保证「先重建、再解」，顺序天然正确。
///
/// 3. **接收线程绝不阻塞。** 这条线程同时喂预览、虚拟摄像头和 OBS 低延迟通道；
///    预览解不动时如果在这里等，OBS 的包也会被一起卡住（4K 软解 21fps vs 手机 30fps
///    就会这样）。所以队列满了就清积压、等下一个 IDR，让 TCP 读循环一直跑。
///    P 帧不跳着解 —— 清空后从 IDR 重新开始，避免一路花屏。
/// </summary>
public sealed class PreviewRenderer : IDisposable
{
    /// <summary>
    /// 预览队列容量。满了不阻塞，直接丢积压并要一个 IDR。
    /// 8 帧 ≈ 30fps 下 267ms，是预览能接受的延迟上限；OBS 有自己的 3 帧队列。
    /// </summary>
    private const int QueueCapacity = 8;

    /// <summary>
    /// 预览宽度上限。手机上可能是 4096 宽，但预览窗口撑死一千多像素 ——
    /// 按原分辨率转 BGRA 再交给 WPF 缩，等于每秒白搬 2 GB 显存。
    /// 交给 swscale 顺手缩掉，成本几乎为零。
    /// </summary>
    private const int MaxPreviewWidth = 1920;

    /// <summary>
    /// 段还没出现时，多久去开一次（毫秒）。<c>SharedMemoryWriter.TryOpen</c> 没有内建退避，
    /// 而解码线程上每帧调一次是白费：段只在用户真的选中了这个摄像头之后才存在。
    /// </summary>
    private const int WriterOpenRetryMs = 1000;

    private readonly BlockingCollection<FramePacket> _queue = new(QueueCapacity);

    /// <summary>预览跟不上时丢掉积压，等下一个关键帧再继续解码。</summary>
    private volatile bool _previewWaitKey;
    private readonly FFmpegDecoder _decoder = new();
    private readonly PixelConverter _converter = new();
    private readonly Thread _worker;
    private readonly Dispatcher _dispatcher;
    private readonly CancellationTokenSource _cts = new();

    /// <summary>
    /// 往虚拟摄像头那侧喂帧的那个写方。**由窗口持有**（见 <c>MainWindow</c>），
    /// 这里只借来用，所以 <see cref="Dispose"/> 里**不**释放它。
    /// </summary>
    private readonly SharedMemoryWriter? _writer;

    /// <summary>
    /// 发往虚拟摄像头的第二个转换器。**必须和 <see cref="_converter"/> 分开** ——
    /// <c>PixelConverter</c> 一个实例只缓存一个 <c>SwsContext</c>，共用一个的话
    /// 每帧都会在「BGRA 预览」和「NV12 虚拟摄像头」之间重建上下文。
    /// </summary>
    private readonly PixelConverter _publishConverter = new();

    /// <summary>
    /// PC 端抠像。构造期试配 DirectML → CPU；任一步失败都只是「这个功能不可用」，
    /// 不能让解码线程起不来 —— 没有抠像时这条链跟以前一模一样。
    /// </summary>
    private PersonMatting? _matting;

    /// <summary>换卡时会整只换掉 <see cref="_matting"/>，解码线程每帧读，必须串行。</summary>
    private readonly object _mattingLock = new();

    private readonly string _mattingModelPath;

    /// <summary>UI 线程写、解码线程读的运行期抠像选项。</summary>
    private MattingOptions? _mattingOptions;

    /// <summary>上一帧抠像失败的节流时刻，避免每帧都往界面弹一条。</summary>
    private long _lastMattingErrorTick;


    /// <summary>当前那块 BGRA 暂存区。非托管 —— 直接喂 <c>WritePixels</c>，不用 pin。</summary>
    private IntPtr _buffer;
    private int _bufferSize;
    private int _width;
    private int _height;
    private int _stride;

    /// <summary>发往虚拟摄像头的 NV12 暂存区。**只在解码线程上碰**。</summary>
    private IntPtr _publishBuffer;
    private int _publishStride;
    private int _publishHeight;

    /// <summary>上一次尝试开段（或打开失败）的时刻，见 <see cref="WriterOpenRetryMs"/>。</summary>
    private long _lastOpenAttempt;

    /// <summary>上一次因为「帧尺寸和段要的对不上」而走缩放那条路时打日志的时刻（节流用）。</summary>
    private long _lastScaleLogTick;

    /// <summary>
    /// 画面的方向（顺时针旋转 + 水平翻转）。**UI 线程写、解码线程读**，所以是
    /// <c>Volatile</c> 的。这样每一帧都拿的是当下的值 —— 180° 和纯翻转不换尺寸，
    /// 只在几何变的时候同步一次的话，就会出现「预览转了、发给摄像头的那路没转」。
    ///
    /// 和预览那一路共用同一份定义（<see cref="Nv12Transform.Matrix"/>），
    /// 由 <c>ctprobe rotate</c> 逐像素对账。
    /// </summary>
    private int _viewRotation;
    private int _viewMirror;

    /// <summary>当前画面方向。方向只有一个来源，预览和发帧都从这儿读。</summary>
    public (int Rotation, bool Mirror) ViewTransform
    {
        get => (Volatile.Read(ref _viewRotation), Volatile.Read(ref _viewMirror) != 0);
        set
        {
            Volatile.Write(ref _viewRotation, Nv12Transform.Normalize(value.Rotation));
            Volatile.Write(ref _viewMirror, value.Mirror ? 1 : 0);
        }
    }

    /// <summary>
    /// 有一帧正排在 UI 线程上等着上屏。解码线程靠它决定「这一帧要不要转」——
    /// 见类注释第 3 条。**只在解码线程上写**，UI 线程只负责清掉。
    /// </summary>
    private int _renderPending;

    /// <summary>
    /// 画面被 <see cref="Reset"/> 收掉了，还没等到下一帧真的上屏。见 <see cref="Resumed"/>。
    /// </summary>
    private int _blanked;

    private VideoCodec? _codec;
    private bool _disposed;

    // 统计，日志里要用
    private long _packets;
    private long _frames;
    private long _shown;
    private long _skipped;

    /// <param name="dispatcher">UI 线程的调度器。</param>
    /// <param name="writer">
    /// 往虚拟摄像头喂帧的写方。**可以为 null**（功能关掉、或者段根本没建起来），
    /// 那时这个类就退化成纯粹的预览渲染器。**所有权不在这里** —— 见 <see cref="Dispose"/>。
    /// </param>
    public PreviewRenderer(
        Dispatcher dispatcher,
        SharedMemoryWriter? writer = null,
        int mattingGpuDevice = -1)
    {
        _dispatcher = dispatcher;
        _writer = writer;

        _mattingModelPath = Path.Combine(
            AppContext.BaseDirectory, "models", "selfie_segmentation_landscape.onnx");
        try
        {
            _matting = PersonMatting.Create(_mattingModelPath, mattingGpuDevice);
            MattingStatus = $"抠像可用（{_matting.Provider}）";
        }
        catch (Exception e)
        {
            _matting = null;
            MattingStatus = $"抠像不可用：{e.Message}";
        }

        _worker = new Thread(WorkerLoop) { IsBackground = true, Name = "preview-decode" };
        _worker.Start();
    }

    /// <summary>抠像引擎状态，给界面显示「跑在 DirectML/哪块卡，还是 CPU」。</summary>
    public string MattingStatus { get; private set; }

    /// <summary>
    /// 用户换卡。会重建 ONNX session；重建期间解码线程会短暂停在锁上（约 1 秒），
    /// 但不会丢帧链之外的任何东西 —— 返回新状态给界面显示。
    /// </summary>
    public string SetMattingGpu(int deviceId)
    {
        lock (_mattingLock)
        {
            var old = _matting;
            _matting = null;
            old?.Dispose();
            try
            {
                _matting = PersonMatting.Create(_mattingModelPath, deviceId);
                MattingStatus = $"抠像可用（{_matting.Provider}）";
            }
            catch (Exception e)
            {
                MattingStatus = $"抠像不可用：{e.Message}";
            }
        }
        return MattingStatus;
    }

    /// <summary>抠像选项。UI 线程写，解码线程每帧读一次。</summary>
    public MattingOptions? MattingOptions
    {
        get => Volatile.Read(ref _mattingOptions);
        set => Volatile.Write(ref _mattingOptions, value);
    }

    /// <summary>换过尺寸就会换一个新实例，所以界面每次都要重新取。</summary>
    public WriteableBitmap? Bitmap { get; private set; }

    /// <summary>在 UI 线程上抛，通知界面 <see cref="Bitmap"/> 换了新对象。</summary>
    public event Action? BitmapChanged;

    /// <summary>预览队列溢出、需要手机补一个 IDR。接收线程上抛，订阅方自己发命令。</summary>
    public event Action? KeyFrameNeeded;

    /// <summary>解码 + PC 抠像后的帧（NV12）。同步调用，回调返回前有效。</summary>
    public event Action<DecodedFrame>? MattedFrameReady;

    /// <summary>
    /// <see cref="Reset"/> 之后**第一帧真的上了屏**时抛。**在 UI 线程上抛。**
    ///
    /// 存在的理由：断线时界面会把画面收掉（<c>MainWindow.OnSessionStatus</c> 把
    /// <c>Image.Source</c> 置空——留着最后一帧不动，看起来和「手机卡住了」一模一样）。
    /// 但把 Source 放回去的活儿不能指望 <see cref="BitmapChanged"/>：那一条**只在换分辨率时**抛，
    /// 而换设备/重连时新手机往往是同一个分辨率，它永远不来 —— 表现就是
    /// 「切了设备画面没了，切回来也不恢复」，而手机 PC 两侧的日志一切正常。
    /// </summary>
    public event Action? Resumed;

    /// <summary>
    /// 解码器重建了。**在解码线程上抛。**
    ///
    /// 存在的理由：握手时那个「编码 h265」是**一次性**的，之后开关 HDR 会让流在
    /// H.264 / HEVC 之间来回跳，那个标签就再也没对过 —— 显示「h265」而实际在解 H.264，
    /// 比不显示更糟。界面要的是「现在真在解什么」，那就只有这一层知道。
    /// </summary>
    public event Action<VideoCodec>? CodecChanged;

    /// <summary>解出来的帧率，日志用。</summary>
    public double DecodedFps { get; private set; }

    /// <summary>
    /// 最后一包到达的时刻（<see cref="Environment.TickCount64"/>，毫秒）。0 = 还没收到过。
    ///
    /// **用收包时刻，不能用 <see cref="DecodedFps"/> 当存活信号** —— 那是个累计平均值，
    /// 一旦流停了它就冻在最后一个值上不动了，正好在最需要它说话的时候不说话。
    /// </summary>
    private long _lastPacketTicks;

    /// <summary>
    /// 距上一包多久。从没收到过（或刚 <see cref="ResetStallClock"/>）返回 0，
    /// 也就是「还谈不上停滞」—— 见 <see cref="ResetStallClock"/> 为什么要显式调。
    /// </summary>
    public TimeSpan TimeSinceLastPacket =>
        _lastPacketTicks == 0
            ? TimeSpan.Zero
            : TimeSpan.FromMilliseconds(Environment.TickCount64 - _lastPacketTicks);

    /// <summary>
    /// 把「最后一包」的基准打到现在。
    ///
    /// **必须由界面在手机刚开始推流那一刻调一次**，不能在构造时打：
    /// 从没收到过包时 <see cref="TimeSinceLastPacket"/> 恒为 0，是为了避免
    /// 「刚连上、手机还没开始推」就报停滞。但那样一来「连上了、也报了推流中、
    /// 却一个包都没来」也会被同一个 0 放过 —— 而那正是要抓的故障
    /// （MIX Flip 折叠态 HAL 卡死时就是这样，界面一直绿着）。
    /// 所以基准要打在 <c>IsLive</c> 变真的那一拍上：从那一刻起有 3 秒没有包，就是真的没有。
    /// </summary>
    public void ResetStallClock() => _lastPacketTicks = Environment.TickCount64;

    /// <summary>
    /// 链路断了的时候叫一下。**必须做**：队列里还压着断线前的几帧，
    /// 重连之后它们会被解出来显示 —— 于是画面看起来「接上了」，其实是几秒前的旧帧。
    /// 解码器本身不用动，重连后手机会重新发配置包，那时自然会重建。
    /// </summary>
    public void Reset()
    {
        while (_queue.TryTake(out _)) { }
        Volatile.Write(ref _renderPending, 0);

        // 界面那边跟着就把画面收掉了，所以从这里起要记着「下次真上屏了得喊一声」。
        Volatile.Write(ref _blanked, 1);

        // 断线不是「停滞」，是另一回事，界面那边有它自己的话说。
        _lastPacketTicks = 0;
    }

    /// <summary>因为 UI 还没画完而省掉的转换次数 —— 它一直涨说明预览跟不上，该降分辨率了。</summary>
    public long SkippedFrames => Interlocked.Read(ref _skipped);

    /// <summary>
    /// 收一个帧包。**在接收线程上调用，绝不允许阻塞。**
    ///
    /// 这条线程同时喂 PC 预览、虚拟摄像头和 OBS 低延迟通道；预览解码跟不上时
    /// 阻塞在这里会把 OBS 的包也一起卡住（4K 软解 21fps vs 手机 30fps 就会这样）。
    /// 所以队列满了直接丢积压、等 IDR，让网络读循环一直跑。
    /// </summary>
    private void ClearQueue()
    {
        while (_queue.TryTake(out _)) { }
    }

    public void Submit(FramePacket packet)
    {
        if (_disposed) return;
        _lastPacketTicks = Environment.TickCount64;

        // 配置包永远要进去：它是解码器换 SPS/PPS 的唯一入口。
        if (packet.Type == PacketType.Config)
        {
            ClearQueue();
            _previewWaitKey = true;
            _queue.TryAdd(packet);
            return;
        }

        if (_previewWaitKey && !packet.IsKeyFrame) return;

        if (_queue.TryAdd(packet))
        {
            if (packet.IsKeyFrame) _previewWaitKey = false;
            return;
        }

        // 队列满：预览已经落后 8 帧以上。清掉旧帧，等下一个 IDR。
        ClearQueue();
        _previewWaitKey = true;
        if (packet.IsKeyFrame && _queue.TryAdd(packet))
        {
            _previewWaitKey = false;
        }
        else
        {
            KeyFrameNeeded?.Invoke();
        }
    }

    private void WorkerLoop()
    {
        // 先喂一次，让 FFmpeg.AutoGen 找到同目录的原生 DLL
        FFmpegDecoder.Init();

        var firstPts = 0L;
        var lastPts = 0L;

        try
        {
            foreach (var packet in _queue.GetConsumingEnumerable(_cts.Token))
            {
                if (packet.Type == PacketType.Config)
                {
                    // 每次配置包都重建。HDR 开关会让编码格式在 H.264 ↔ HEVC 之间跳，
                    // 沿用旧解码器就是黑屏 —— 而手机日志一切正常，最难查的那种。
                    var codec = packet.IsHevc ? VideoCodec.Hevc : VideoCodec.H264;
                    _decoder.Configure(codec, packet.Payload);

                    if (codec != _codec)
                    {
                        _codec = codec;
                        CodecChanged?.Invoke(codec);
                    }

                    continue;
                }

                Interlocked.Increment(ref _packets);

                _decoder.Decode(packet.Payload, packet.PtsUs, frame =>
                {
                    Interlocked.Increment(ref _frames);

                    if (firstPts == 0) firstPts = frame.PtsUs;
                    lastPts = frame.PtsUs;
                    if (firstPts != lastPts && lastPts > firstPts)
                    {
                        DecodedFps = (_frames - 1) * 1e6 / (lastPts - firstPts);
                    }

                    // PC 抠像：解码之后、分叉之前做一次，虚拟摄像头和预览看到的是同一份结果。
                    // 手机端抠像开着的话，这里拿到的是已经抠完的画面，再抠一次只是空转，
                    // 所以两个开关可以同时开，方便 A/B 对比。
                    var target = frame;
                    var opts = MattingOptions;
                    if (opts is { Enabled: true })
                    {
                        // 和 SetMattingGpu 串行：换卡时不能把正在用的 session 释放掉。
                        lock (_mattingLock)
                        {
                            if (_matting is not null)
                            {
                                try
                                {
                                    target = _matting.Apply(frame, opts);
                                }
                                catch (Exception e) when (Environment.TickCount64 - _lastMattingErrorTick > 1000)
                                {
                                    _lastMattingErrorTick = Environment.TickCount64;
                                    Failed?.Invoke($"PC 抠像这一帧失败，已退回原画：{e.Message}");
                                }
                            }
                        }
                    }

                    // OBS 插件共享内存要的是「和虚拟摄像头同一份」的抠像结果。
                    MattedFrameReady?.Invoke(target);

                    // ★ 发帧给虚拟摄像头必须在这道早退**之前**。
                    //
                    // 预览可以丢显示帧（下面那个 return），虚拟摄像头不行：Frame Server
                    // 是按需拉帧的，拉不到就判定设备失效，相机 App 直接黑掉或者掉出设备列表。
                    // 这也是唯一能拿到 frame 的地方 —— DecodedFrame 只在回调返回前有效。
                    PublishToVirtualCamera(target);

                    // 上一步还没画完就直接跳过 —— 但**帧已经解出来了**，
                    // 参考帧链是完整的，下一个能显示的时候画面照样对。
                    if (Interlocked.CompareExchange(ref _renderPending, 1, 0) != 0)
                    {
                        Interlocked.Increment(ref _skipped);
                        return;
                    }

                    ConvertAndPost(target);
                });
            }
        }
        catch (OperationCanceledException)
        {
            // 正常关窗
        }
        catch (Exception e)
        {
            // 解码线程不能带着异常悄悄死掉，否则界面永远停在最后一帧上，
            // 看起来和「手机停了」一模一样。
            Failed?.Invoke(e.Message);
        }
    }

    /// <summary>解码线程自己出错时报出来（异常逃不出去，得让界面知道）。</summary>
    public event Action<string>? Failed;

    /// <summary>
    /// 把这一帧发到虚拟摄像头。**在解码线程上同步跑**，而且在预览那道丢帧早退之前 ——
    /// 预览可以丢显示帧，虚拟摄像头不行。
    ///
    /// 尺寸取自**段头**（<see cref="SharedMemoryWriter.Width"/> 等），不是配置 —— 这是设计上
    /// 刻意的：两边都去读配置文件的话，一旦路径/权限出岔子导致读到的尺寸不一致，
    /// 表现就是「什么都不报，就是没画面」。头是唯一权威。
    /// </summary>
    private void PublishToVirtualCamera(DecodedFrame frame)
    {
        var writer = _writer;
        if (writer is null) return;

        try
        {
            if (!writer.IsOpen)
            {
                // 段只在用户真在相机 App 里选了「CamTransmitter」之后才存在，
                // 而解码线程每帧都跑 —— 不节流的话每秒几十次失败的 OpenFileMapping。
                var now = Environment.TickCount64;
                if (now - _lastOpenAttempt < WriterOpenRetryMs) return;
                _lastOpenAttempt = now;
                if (!writer.TryOpen()) return;
            }

            var w = writer.Width;
            var h = writer.Height;
            if (w < 2 || h < 2) return;

            var (rotation, mirror) = ViewTransform;

            // 段头声明的是**转完之后**的尺寸，所以帧该是什么尺寸得倒着算：
            // 90°/270° 那两档，宽高是换过来的。
            var (srcW, srcH) = Nv12Transform.SwapsAxes(rotation) ? (h, w) : (w, h);

            // 零转换快路：本来就是 NV12、尺寸正好对得上，那就一个字节都不用多搬
            // （两个平面各给各的指针，所以 Y 和 UV 之间隔着一段对齐填充也没关系）。
            // 方向那一路折在写方的槽拷贝里做，这里不额外走 swscale。
            if (frame.Format == DecodePixelFormat.Nv12 &&
                frame.Width == srcW && frame.Height == srcH &&
                (frame.Width & 1) == 0 && (frame.Height & 1) == 0 &&
                frame.Planes.Count >= 2 &&
                frame.Planes[0].Stride >= srcW &&       // NV12 每行至少 srcW 字节
                frame.Planes[1].Stride >= srcW)         // 色度交错行也是 srcW 字节
            {
                writer.Publish(frame.Planes[0].Data, frame.Planes[0].Stride,
                    frame.Planes[1].Data, frame.Planes[1].Stride,
                    srcW, srcH, rotation, mirror, frame.PtsUs);
                return;
            }

            // 其余情况（10-bit、或者手机推的尺寸和段要的对不上）走 swscale 转到
            // 「旋转之前的应有尺寸」。这条兜底同时盖住两件事：HDR 那类非 NV12 的帧，
            // 以及几何刚改完、新尺寸还没落地的过渡期 —— 后者会缩一下，但不会黑。
            //
            // ⚠️ 这一条要**节流地**打一行日志。今天它是静默的，而它正是
            // 「段要的尺寸和手机推的尺寸不一致」的唯一信号 —— 不吭声的话，
            // 用户看到的是「画面糊了」，而不是「有人在做缩放」。
            var nowTick = Environment.TickCount64;
            if (nowTick - _lastScaleLogTick >= WriterOpenRetryMs)
            {
                _lastScaleLogTick = nowTick;
                writer.Log?.Invoke(
                    $"帧是 {frame.Width}x{frame.Height}（{frame.Format}），段要的是旋转前 " +
                    $"{srcW}x{srcH}（转 {rotation}° 后 {w}x{h}）—— 这一路走缩放转换。" +
                    "一直这样就是手机推的尺寸和虚拟摄像头声明的不一致。");
            }

            EnsurePublishBuffer(srcW, srcH);
            unsafe
            {
                _publishConverter.Convert(
                    frame, DecodePixelFormat.Nv12, _publishBuffer, _publishStride, srcW, srcH);
            }

            // 暂存区是紧密排布（stride == srcW），所以 UV 正好接在 Y 后面。
            writer.Publish(_publishBuffer, _publishStride,
                _publishBuffer + (nint)((long)_publishStride * srcH), _publishStride,
                srcW, srcH, rotation, mirror, frame.PtsUs);
        }
        catch (Exception e)
        {
            // **绝不能让它逃出去**：这个回调里抛异常会被 WorkerLoop 接住，
            // 于是整条解码链停摆 —— 预览和虚拟摄像头一起死，而用户只看到画面冻住。
            // 发不出去就是发不出去，下一帧照常试。
            writer.Log?.Invoke($"发帧给虚拟摄像头时出错（这一帧丢了）：{e.Message}");
        }
    }

    /// <summary>
    /// 确保暂存区装得下 <paramref name="w"/>×<paramref name="h"/> 的紧密 NV12。
    /// **只在解码线程上调用**（<see cref="_publishBuffer"/> 没有加锁）。
    ///
    /// stride 取 width —— 写方自己会按行拷进段里的跨距，这里不需要对齐填充。
    /// </summary>
    private void EnsurePublishBuffer(int w, int h)
    {
        if (_publishBuffer != IntPtr.Zero && _publishStride == w && _publishHeight == h) return;

        var size = (int)((long)w * h * 3 / 2);

        if (_publishBuffer != IntPtr.Zero) Marshal.FreeHGlobal(_publishBuffer);
        _publishBuffer = Marshal.AllocHGlobal(size);
        _publishStride = w;
        _publishHeight = h;
    }

    private void ConvertAndPost(DecodedFrame frame)
    {
        try
        {
            var (w, h) = PreviewSize(frame.Width, frame.Height);

            // 分辨率变了、或者第一次来，才重新分配。**先分配后投递** ——
            // 等 UI 线程那边确认了新尺寸再分配的话，中间这一帧会写到旧大小的缓冲区里。
            if (w != _width || h != _height || _buffer == IntPtr.Zero)
            {
                var previous = _buffer;
                AllocBuffer(w, h);
                _dispatcher.Invoke(() => SwapBitmap(w, h, previous));
            }

            // ★ 上屏要用的几个值**在这里抄成局部变量**，下面那个 lambda 只认它们。
            //
            // 那个 lambda 是**异步**跑在 UI 线程上的，而解码线程投完帧就去处理下一帧了 ——
            // 下一帧如果换了分辨率，缓冲区会被换成新的、旧的会被释放。lambda 里直接读字段的话，
            // 拿到的就是「新缓冲区 + 旧宽高」这种撕裂组合：轻则写到错的地方，
            // 重则 WritePixels 直接抛 ArgumentNullException 把整个程序带崩（app.log 里记过两次，
            // 都在 4K HDR 下切镜头之后)。
            var buffer = _buffer;
            var bufferSize = _bufferSize;
            var stride = _stride;
            var width = _width;
            var height = _height;

            // 只有在窗口正在关的那一小段里理论上能走到：那块暂存区已经被收走了。
            // 投出去也是白投，但**必须把闸放掉**，不然预览就永久冻住了。
            if (buffer == IntPtr.Zero || bufferSize <= 0 || width < 1 || height < 1 ||
                stride < width * 4)
            {
                Volatile.Write(ref _renderPending, 0);
                return;
            }

            unsafe
            {
                _converter.Convert(frame, DecodePixelFormat.Bgra, buffer, stride, w, h);
            }

            var generation = Bitmap;
            _dispatcher.BeginInvoke(() =>
            {
                try
                {
                    generation?.WritePixels(
                        new System.Windows.Int32Rect(0, 0, width, height), buffer, bufferSize, stride);
                    Interlocked.Increment(ref _shown);

                    // 断线时界面把 Source 收掉了，这一帧才是「画面回来了」的证据。
                    if (Interlocked.Exchange(ref _blanked, 0) == 1) Resumed?.Invoke();
                }
                finally
                {
                    // 无论成败都要放行，否则一次 WritePixels 失败就把预览永久冻住
                    Volatile.Write(ref _renderPending, 0);
                }
            });
        }
        catch (Exception)
        {
            // 转换失败也得放行，不然 _renderPending 永远是 1，预览再也不更新
            Volatile.Write(ref _renderPending, 0);
            throw;
        }
    }

    /// <summary>
    /// 按 <see cref="MaxPreviewWidth"/> 收一下尺寸，保持宽高比。
    /// 偶数对齐 —— 4:2:0 的色度是 2×2 下采样的，奇数宽高在 swscale 里会走慢路径。
    /// </summary>
    private static (int Width, int Height) PreviewSize(int srcWidth, int srcHeight)
    {
        if (srcWidth <= MaxPreviewWidth) return (srcWidth, srcHeight);

        var w = MaxPreviewWidth & ~1;
        var h = (int)Math.Round(srcHeight * (double)MaxPreviewWidth / srcWidth) & ~1;
        return (w, Math.Max(2, h));
    }

    /// <summary>
    /// 换一块 <paramref name="width"/>×<paramref name="height"/> 的 BGRA 暂存区。
    ///
    /// ★ **旧的这块不在这里释放**，由调用方交给 <see cref="SwapBitmap"/> 去放（那是 UI 线程）。
    /// 在这里 <c>FreeHGlobal</c> 的话，排在上屏队列里、还没执行的那一帧会拿着一个已释放的指针
    /// 去 <c>WritePixels</c> —— 而它引用的可能正是这块。
    /// </summary>
    private void AllocBuffer(int width, int height)
    {
        var stride = width * 4;
        var size = stride * height;

        _buffer = Marshal.AllocHGlobal(size);
        _bufferSize = size;
        _stride = stride;
    }

    /// <summary>**在 UI 线程上跑。** 尺寸一变就得换一个新的 WriteableBitmap —— 它不可变尺寸。</summary>
    /// <param name="previousBuffer">
    /// 上一块暂存区，在这里释放。**这一步放在这个位置是有理由的**：这个调用点和上屏那些
    /// lambda 走的是同一条派发队列、同一个优先级，而上屏的 lambda 一定是**先入队**的
    /// （解码线程投完帧之后，要到下一帧才会来换缓冲区）。所以走到这里时，
    /// 还在引用旧缓冲区的那一帧已经跑完了，放掉是安全的。
    /// </param>
    private void SwapBitmap(int width, int height, IntPtr previousBuffer)
    {
        _width = width;
        _height = height;

        Bitmap = new WriteableBitmap(width, height, 96, 96, PixelFormats.Bgra32, null);

        if (previousBuffer != IntPtr.Zero) Marshal.FreeHGlobal(previousBuffer);

        BitmapChanged?.Invoke();
    }

    public void Dispose()
    {
        if (_disposed) return;
        _disposed = true;

        _cts.Cancel();
        _queue.CompleteAdding();

        // 解码线程可能正卡在 _dispatcher.Invoke 上等 UI —— 所以**不能**在 UI 线程上 Join，
        // 那就是自己等自己。给一小会儿，等不到就算了：它是后台线程，不会拦住进程退出。
        _worker.Join(TimeSpan.FromSeconds(2));

        _queue.Dispose();
        _cts.Dispose();
        _decoder.Dispose();
        _converter.Dispose();
        _publishConverter.Dispose();
        _matting?.Dispose();

        // ★ 注意这里**没有** _writer.Dispose() —— 它由 MainWindow 持有，
        //   生命周期比这个渲染器长（窗口级）。在这里放掉的话，窗口还没关、
        //   段就被拆了，相机 App 那边会看到设备消失。

        // ★ 这块暂存区也**不能在这里直接放**：可能还有一帧排在 UI 线程上没跑，而它引用的
        //   正是这块内存。直接释放的话那一帧会拿着一个已释放的指针去 WritePixels ——
        //   上次就是这么崩的（app.log 里那条 ArgumentNullException，参数 'buffer'）。
        //   所以释放也排进那条队列，让它老老实实排在那帧后面。
        //   （先置零：解码线程万一还没停干净（Join 超时），它投出来的帧会被上面那个守卫挡掉。）
        var buffer = _buffer;
        _buffer = IntPtr.Zero;
        if (buffer != IntPtr.Zero) FreeOnUiThread(buffer);

        if (_publishBuffer != IntPtr.Zero)
        {
            Marshal.FreeHGlobal(_publishBuffer);
            _publishBuffer = IntPtr.Zero;
        }
    }

    /// <summary>
    /// 把释放一块暂存区的活儿排到 UI 线程队列的**末尾**，让它排在所有已经投出去的上屏帧后面。
    /// 关窗时调度器可能已经关了 —— 那这一帧也不会再跑，而且进程马上就走，这块内存不用管。
    /// </summary>
    private void FreeOnUiThread(IntPtr buffer)
    {
        try
        {
            _dispatcher.BeginInvoke(() => Marshal.FreeHGlobal(buffer));
        }
        catch (Exception e) when (e is InvalidOperationException or TaskCanceledException)
        {
            // 调度器正在关。见上面的说明：不管它。
        }
    }
}
