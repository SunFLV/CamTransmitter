using System.Runtime.InteropServices;

namespace CamTransmitter.Core;

/// <summary>
/// 把解码完的 NV12 写进 <c>docs/shmem-contract.md</c> 定义的共享内存段，
/// 供虚拟摄像头读。**契约三个实现里的写方那一个。**
/// </summary>
/// <remarks>
/// <para>
/// <b>段不是这个类建的，是读方（虚拟摄像头 DLL）建的。</b> 这一点和契约最初的写法相反，
/// 2026-10-12 改过，原因是硬约束：<c>Global\</c> 命名空间只在<b>创建</b>对象时要
/// <c>SeCreateGlobalPrivilege</c>（打开一个已经存在的对象不要），而这个特权只有管理员、
/// 服务以及几个服务账户默认持有 —— PC 客户端是用户在交互会话里跑的非提权进程，
/// 它的令牌里根本没有这一条。实测（同一份 DACL，只换命名空间）：<c>Global\</c> 返回
/// <c>ERROR_ACCESS_DENIED</c>，<c>Local\</c> 立刻就成 —— 卡住的不是 DACL，就是命名空间。
/// </para>
/// <para>
/// 于是创建落到读方：那个 DLL 在真机上跑在 <c>NT AUTHORITY\LocalService</c> 里，
/// 特权是它有的。这也正是微软给这个场景的推荐做法 —— 全局对象让服务去建，用户程序去打开。
/// 这个类因此是<b>打开方</b>：<c>OpenFileMappingW</c> + 重试等段出现。
/// </para>
/// <para>
/// <b>读方后来多了一个（DirectShow 后端），段名也就多了一个。</b> DirectShow 滤镜跑在
/// 消费进程里，没有 <c>SeCreateGlobalPrivilege</c>，建不出 <c>Global\</c> 对象 —— 它建的是
/// <see cref="LocalDefaultSectionName"/>。写方在 <see cref="TryOpen"/> 里把两个候选都试一遍
/// （先 <c>Global\</c> 再 <c>Local\</c>），连上哪个就是哪个后端在跑，日志里记下全名。
/// 契约的布局一条不变，变的只是命名空间前缀。
/// </para>
/// <para>
/// <b>几何尺寸由段说了算，不是由调用方说了算。</b> 段是 DLL 建的，它按自己的配置
/// （<c>%ProgramData%\CamTransmitter\vcamrc</c>，用 <c>vcamctl geometry</c> 改）
/// 把宽高 stride 写进段头。<see cref="Publish"/> 只接受完全对得上的帧。
/// </para>
/// <para>
/// <b>而且这个头是会被改的，所以要每帧重读。</b> DLL 那侧接管一个已经存在的段时，
/// 会按<b>它当时读到的配置</b>重写头里的几何（同一台机器上的配置是共享的，但用户随时
/// 可能改；改完重开相机就是新几何）。只在 <see cref="TryOpen"/> 时读一次的话，配置一变
/// 这边就永远按旧几何写，而读方按新几何算槽偏移 —— 两边算出来的偏移不是同一个地方，
/// 表现是花屏，而且什么都不报。
/// </para>
/// <para>
/// <b>这里不缩放。</b> 调用方（<c>PreviewRenderer</c>）负责把帧弄成头里声明的尺寸，
/// 因为缩放要 FFmpeg，而 Core 零依赖是硬规矩。尺寸确实对不上就整帧丢掉，
/// 这是为了不往段里塞一份读方会误读的数据。
/// </para>
/// <para>
/// 于是这里全是裸 Win32（<c>OpenFileMappingW</c> / <c>OpenEventW</c>）而不是
/// <c>MemoryMappedFile</c>：要按名字打开、要用 <c>FILE_MAP_ALL_ACCESS</c> 直接拿裸指针，
/// 托管那套层（<c>MemoryMappedViewAccessor</c>）还给不了 <c>ref</c>，做不了下面那套
/// seqlock 发布序列。Core 现在零依赖，这条也保持不变。
/// </para>
/// </remarks>
public sealed unsafe class SharedMemoryWriter : IDisposable
{
    // ---- 契约第 1 节的名字。v1 是契约版本 ------------------------------------

    /// <summary>MF 后端（Frame Server，session 0）建的段 —— <c>Global\</c> 命名空间。</summary>
    public const string DefaultSectionName = @"Global\CamTransmitter.VCam.v1";

    /// <summary>
    /// DirectShow 后端建的段 —— <c>Local\</c> 命名空间。
    ///
    /// 为什么同一个契约有两个段名：建 <c>Global\</c> 内核对象要 <c>SeCreateGlobalPrivilege</c>。
    /// MF 那个 DLL 跑在 session 0 的 <c>NT AUTHORITY\LocalService</c> 里，有这特权；
    /// DirectShow 滤镜跑在**消费进程**（OBS / Chrome，就是当前交互用户）里，**没有** ——
    /// 所以 DShow 那侧只能建/开 <c>Local\</c> 段。写方（本类）不知道读方是哪一个，
    /// 只能在 <see cref="TryOpen"/> 里两个都试（先 <c>Global\</c>，再 <c>Local\</c>），
    /// 连上哪个就是哪个后端在跑。
    /// </summary>
    public const string LocalDefaultSectionName = @"Local\CamTransmitter.VCam.v1";

    /// <summary>契约 2.1：内存里按序写 <c>'C','T','S','M'</c>，小端 u32 读出来就是这个值。</summary>
    private const uint Magic = 0x4D534354u;

    private const uint Version = 1;
    private const uint FormatNv12 = 0;
    private const uint StateStopped = 0;
    private const uint FlagPublishedOnce = 1u;

    /// <summary>契约 2.2：段头后面**恰好** 3 个帧槽。</summary>
    private const int SlotCount = 3;

    private const int HeaderSize = 64;
    private const int SlotPrefixSize = 32;

    /// <summary>
    /// 写方存活心跳的周期（契约 3）：读方靠它区分「写方挂了」和「暂时没新帧」。
    /// </summary>
    private const int WriterAliveIntervalMs = 1000;

    /// <summary>
    /// 打开段和映射视图时要的权限：<c>FILE_MAP_WRITE | FILE_MAP_READ</c>。
    ///
    /// ★ **不能用 `FILE_MAP_ALL_ACCESS`（0x000F001F）。** 那个值等于 <c>SECTION_ALL_ACCESS</c>，
    /// 要求 DACL 给**完全控制**；而段的 DACL 是虚拟摄像头那侧立的，给交互用户（`IU`）的是
    /// <c>GRGW</c>（表 5.1）—— 正好够映射，不够「完全控制」。要多了就是
    /// <c>OpenFileMapping</c> 直接返回 `ACCESS_DENIED`，而那条失败路径和
    /// 「段还没建出来」长得一模一样：**什么都报不出来，就是永远没画面**。
    ///
    /// 自检之所以没暴露它：那边段是同一个用户建的，`OW` 一给就是 GA，要多少有多少。
    /// 只有真机上「LocalService 建段、交互用户开」才会撞上 —— 见 <see cref="TryOpen"/> 里
    /// 那条专门为 `ACCESS_DENIED` 加的日志。
    /// </summary>
    private const uint FileMapReadWrite = 0x0002u | 0x0004u;

    /// <summary><c>SetEvent</c> 需要的就是这一个位；DACL 里给用户的 <c>GENERIC_WRITE</c> 覆盖它。</summary>
    private const uint EventModifyState = 0x0002;

    // ---- 段头（契约 2.1）。字段顺序和偏移都是契约的一部分，不许动。 ----------

    [StructLayout(LayoutKind.Sequential)]
    private struct Header
    {
        public uint magic;
        public uint version;
        public uint width;
        public uint height;
        public uint stride;
        public uint format;
        public uint fps;
        public uint state;
        public uint flags;
        public uint reserved;
        public long frameIndex;
        public long ptsUs;
        public long headerSeqlock;
    }

    // ---- 帧槽前缀（契约 2.2）-------------------------------------------------

    [StructLayout(LayoutKind.Sequential)]
    private struct Slot
    {
        public long slotSeqlock;
        public long frameIndex;
        public long ptsUs;
        public uint width;
        public uint reserved;
    }

    private readonly string _sectionName;

    /// <summary><see cref="TryOpen"/> 按这个顺序试的段名。真机是 Global\ → Local\，自检只有一个。</summary>
    private readonly string[] _sectionNameCandidates;

    private int _width;
    private int _height;
    private int _stride;
    private long _slotBytes;

    private nint _mapping;
    private nint _frameReady;
    private nint _writerAlive;
    private byte* _view;
    private ulong _frameIndex;
    private long _lastAliveTick;
    private bool _disposed;

    /// <summary>
    /// <see cref="TryOpen"/> 的互斥。<see cref="TryOpen"/> 现在会被**界面**每秒探一次
    /// （用户要看「段到底建出来没有」），而解码线程也在探 —— 两个线程同时走到
    /// 「映射 + 覆盖字段」那一段就会漏一个句柄、或者把 <c>_view</c> 指向半初始化状态。
    /// 只圈住开段这一次调用，热路径（<see cref="Publish"/>）一帧都不进锁。
    /// </summary>
    private readonly object _openGate = new();

    /// <summary>
    /// 正在因为尺寸对不上而整帧丢弃（0/1，见 <see cref="GeometryMismatch"/>）。
    /// 以前只是个「这条日志吼过没有」的开关，现在顺带当状态用。
    /// </summary>
    private int _geometryMismatch;

    /// <summary>成功写进段的帧数，见 <see cref="PublishedFrames"/>。</summary>
    private long _published;

    /// <summary>最后一次成功写入的时刻（<see cref="Environment.TickCount64"/>，毫秒）。</summary>
    private long _lastPublishTicks;

    /// <summary>「拒绝访问」只吼一次，见 <see cref="LogAccessDeniedOnce"/>。</summary>
    private bool _loggedAccessDenied;

    /// <summary>
    /// 出问题时往哪里说。Core 没有日志设施（也不该有），所以由调用方接。
    /// 尺寸对不上、段建不出来这类事**必须**有地方讲 —— 否则表现就是
    /// 「画面停在某一帧不动」，而原因在几百行之外。
    /// </summary>
    /// <remarks>
    /// 由构造函数参数传进来，而不是做成可写属性：构造里就会去开一次段，
    /// 属性赋值要等构造返回 —— 那样最需要日志的那几条一条都出不来。
    /// </remarks>
    public Action<string>? Log { get; }

    /// <summary>段名。自检会用 <c>Local\</c> 下的名字覆盖它 —— 见 <see cref="DefaultSectionName"/> 的说明。</summary>
    public string SectionName => _sectionName;

    public int Width => _width;
    public int Height => _height;
    public int Stride => _stride;

    /// <summary>段是否已经打开。<see cref="Publish"/> 在没打开时直接返回 false。</summary>
    public bool IsOpen => _view != null;

    /// <summary>成功写进段里的帧数。**给界面看的**：段开了但一帧都没发出去和正在发，是两回事。</summary>
    public long PublishedFrames => Interlocked.Read(ref _published);

    /// <summary>
    /// 最后一次成功写入的时刻（<see cref="Environment.TickCount64"/>，毫秒）。0 = 从没写进去过。
    /// 界面拿它显示「最近一帧多久之前」—— 段还开着、但手机停了的时候，这个数字会一直涨，
    /// 那正是要看出来的事。
    /// </summary>
    public long LastPublishTicks => Interlocked.Read(ref _lastPublishTicks);

    /// <summary>
    /// 正在整帧丢（帧尺寸和段声明的对不上）。每成功写一帧就自动清掉。
    /// 这条以前只写一行日志就再也不吭声了，而它的表现是「那边画面停在某一帧」——
    /// 得让界面一直看得见。
    /// </summary>
    public bool GeometryMismatch => Volatile.Read(ref _geometryMismatch) != 0;

    /// <param name="sectionName">
    /// 段名。传 null（默认）时，<see cref="TryOpen"/> 会按 <c>Global\</c> → <c>Local\</c>
    /// 依次试（读方是哪个后端不知道）。**只有自检会传别的**：<c>ctprobe vcam</c> 和
    /// <c>vcamctl selftest</c> 是同一个非提权用户在同一个会话里跑的两个进程，两边都建不出
    /// <c>Global\</c> 对象，所以自检那一趟必须换成 <c>Local\</c> 下的名字。契约的布局一条
    /// 不改，验的正是布局。
    /// </param>
    /// <param name="log">诊断输出。见 <see cref="Log"/> 的说明。</param>
    public SharedMemoryWriter(string? sectionName = null, Action<string>? log = null)
    {
        Log = log;
        _sectionName = sectionName ?? DefaultSectionName;

        // 没显式传段名 = 真机场景：读方是哪个后端不知道，Global\ 和 Local\ 都要试。
        // 显式传了 = 自检：两边都是同一个非提权用户，建不出 Global\，只试它给的那个名字。
        _sectionNameCandidates = sectionName is null
            ? new[] { DefaultSectionName, LocalDefaultSectionName }
            : new[] { sectionName };
    }

    /// <summary>
    /// 试着打开一次段。**不等待**，失败就返回 false —— 调用方自己决定多久再来一次。
    /// </summary>
    /// <remarks>
    /// 段是虚拟摄像头 DLL 在它加载时建的（见类注释），所以「段还不存在」是**常态**：
    /// 用户还没在哪个 App 里选中这个摄像头时，段就还没生出来。不要把这当成错误。
    /// </remarks>
    public bool TryOpen()
    {
        if (_disposed) return false;
        if (_view != null) return true;

        lock (_openGate)
        {
            // 锁外面那次判断是给热路径省一次锁 —— 真进来了还得再看一眼。
            if (_disposed) return false;
            if (_view != null) return true;

            // 候选段名按顺序试：真机是 Global\ → Local\，自检只试它显式传的那一个。
            // 第一个候选失败不一定是错误（段还没建出来是常态），试完再试下一个。
            foreach (var name in _sectionNameCandidates)
            {
                if (TryOpenSection(name)) return true;
            }
            return false;
        }
    }

    /// <summary>
    /// 按名字打开一次段。<see cref="TryOpen"/> 的候选循环里每次调用它。
    /// 失败就安静退回（和原来同一个语义）：段还没建出来是**常态**，不是错误。
    /// </summary>
    private bool TryOpenSection(string name)
    {
        var frameReadyName = name + ".FrameReady";
        var writerAliveName = name + ".WriterAlive";

        // 段出现 → 映射 → 头写好，这中间有个窗口（DLL 那边 WriteHeader 还没跑完），
        // 所以下面每一步失败都要**安静地退回去重试**，不能留下半个状态。
        var mapping = OpenFileMappingW(FileMapReadWrite, false, name);
        if (mapping == nint.Zero)
        {
            // 段还没建出来是**常态**（用户还没在哪个 App 里选这个摄像头），所以这条路
            // 平时不吭声。但「拒绝访问」不是常态，是权限/契约出了问题 —— 它和「还没建」
            // 返回的是同一个 false，不专门说一句的话，表现就是「什么都不报，就是没画面」。
            LogAccessDeniedOnce("OpenFileMapping", Marshal.GetLastWin32Error(), name);
            return false;
        }

        var view = MapViewOfFile(mapping, FileMapReadWrite, 0, 0, 0);
        if (view == null)
        {
            Log?.Invoke($"段在，但映射失败（Win32 错误 {Marshal.GetLastWin32Error()}）—— 重试。");
            CloseHandle(mapping);
            return false;
        }

        var hdr = (Header*)view;
        if (hdr->magic != Magic || hdr->version != Version || hdr->format != FormatNv12)
        {
            // 段刚建出来、头还没写完。**这条路径是设计里就走得到的**，不是异常。
            UnmapViewOfFile((nint)view);
            CloseHandle(mapping);
            return false;
        }

        var viewSize = QueryViewSize(view);
        var width = (int)hdr->width;
        var height = (int)hdr->height;
        var stride = (int)hdr->stride;
        var slotBytes = SlotPrefixSize + (long)stride * height * 3 / 2;
        var mappingBytes = (HeaderSize + SlotCount * slotBytes + 63) / 64 * 64;

        if (viewSize != 0 && (ulong)viewSize < (ulong)mappingBytes)
        {
            // 段比头里写的还小 = 头是垃圾。别按它算偏移，那是越界写。
            Log?.Invoke(
                $"段的头写着 {width}x{height} stride={stride}（需要 {mappingBytes} 字节），" +
                $"但段只有 {viewSize} 字节 —— 头是坏的，不打开。");
            UnmapViewOfFile((nint)view);
            CloseHandle(mapping);
            return false;
        }

        // 事件开不到不算致命：没有它就少一个「帧好了」的信号，读方会退化成每次
        // 调用都去扫三个槽。照样出画面。
        var frameReady = OpenEventW(EventModifyState, false, frameReadyName);
        var writerAlive = OpenEventW(EventModifyState, false, writerAliveName);

        // ★ 所有字段都摆好了，**最后**才把 _view 亮出去。发帧那边（解码线程）不进这把锁，
        //   它只认 _view 是不是非空 —— 先把 _view 亮出去的话，它有可能看到一个
        //   「段有了、宽度还是 0」的中间状态。那道栅栏是给这条交叉读用的。
        _mapping = mapping;
        _width = width;
        _height = height;
        _stride = stride;
        _slotBytes = slotBytes;
        _frameReady = frameReady;
        _writerAlive = writerAlive;
        _lastAliveTick = Environment.TickCount64;
        Thread.MemoryBarrier();
        _view = view;

        Log?.Invoke(
            $"已连上共享内存段 {name} —— {width}x{height} stride={stride}" +
            $"（这段是虚拟摄像头那侧建的），FrameReady={(frameReady != nint.Zero ? "有" : "无")}、" +
            $"WriterAlive={(writerAlive != nint.Zero ? "有" : "无")}");
        return true;
    }

    /// <summary>
    /// `OpenFileMapping` / `MapViewOfFile` 失败时叫一下 —— **但只在 <c>ERROR_ACCESS_DENIED</c>
    /// 时**。
    ///
    /// 理由：其它失败（最典型的是 `ERROR_FILE_NOT_FOUND`）意味着「段还没建出来」，
    /// 那是**常态**，每秒叫一次只会把日志刷满。而「拒绝访问」意味着 DACL 或访问掩码不对，
    /// 是契约级的错，而且它和「还没建」返回的是同一个 false —— 不点名的话，
    /// 现场表现就是「PC 客户端在跑、手机在推流，虚拟摄像头里永远是彩条，日志里一个字都没有」。
    /// </summary>
    private void LogAccessDeniedOnce(string what, int error, string sectionName)
    {
        if (error != 5 /* ERROR_ACCESS_DENIED */ || _loggedAccessDenied) return;
        _loggedAccessDenied = true;

        Log?.Invoke(
            $"{what} 被拒绝访问（Win32 错误 5）—— 段 {sectionName} 是**在的**，" +
            "问题出在权限上，不是「还没建出来」。段由虚拟摄像头那侧（Frame Server，LocalService）" +
            "用契约 5.1 的 DACL 建，交互用户必须落在 IU/GRGW 或更宽的那一条里；" +
            "这边请求的也只有 FILE_MAP_READ|FILE_MAP_WRITE。两边对不上就只能永远没画面。");
    }

    /// <summary>
    /// 反复 <see cref="TryOpen"/> 直到成功或超时。给「启动时就想要段、没有就等一会儿」的
    /// 调用方用（自检、以及 PC 客户端启动时）。
    /// </summary>
    /// <returns>打开成功返回 true；超时返回 false（**不是错误**，段本来就只在相机会话
    /// 活着的时候存在）。</returns>
    public bool TryOpenFor(TimeSpan timeout, int retryIntervalMs = 50)
    {
        if (TryOpen()) return true;

        var deadline = Environment.TickCount64 + (long)timeout.TotalMilliseconds;
        while (!_disposed && Environment.TickCount64 < deadline)
        {
            Thread.Sleep(retryIntervalMs);
            if (TryOpen()) return true;
        }
        return false;
    }

    /// <summary>
    /// 重读段头里的几何，更新 <see cref="Width"/> / <see cref="Height"/> / <see cref="Stride"/>
    /// 和槽长。<see cref="Publish"/> 每帧都调它。
    /// </summary>
    /// <returns>头现在可用返回 true；不可用（对面正在重写、或者是垃圾）返回 false。</returns>
    /// <remarks>
    /// 按契约 2.1 的 seqlock 规矩读：对面写头时先把 <c>headerSeqlock</c> 变奇数、顺手把
    /// magic 打成 0，写完再变回偶数。所以要**两头夹一次**并且查 magic。
    ///
    /// 失败在这条路上**不是错误**，也不打日志：对面重写头只持续几微秒，那一帧不发就是了，
    /// 而一秒 30 帧撞上的概率足以把日志刷满。
    /// </remarks>
    private bool RefreshGeometry()
    {
        var hdr = (Header*)_view;
        for (var attempt = 0; attempt < 8; attempt++)
        {
            var s1 = Volatile.Read(ref hdr->headerSeqlock);
            if ((s1 & 1) != 0) continue;  // 对面正在写头

            var magic = hdr->magic;
            var version = hdr->version;
            var format = hdr->format;
            var width = (int)hdr->width;
            var height = (int)hdr->height;
            var stride = (int)hdr->stride;

            if (Volatile.Read(ref hdr->headerSeqlock) != s1) continue;

            // 判据和 TryOpen 里那一套保持一致：宽高下限 2 是为了槽偏移算得出来，
            // stride < width 说明数据不自洽。
            if (magic != Magic || version != Version || format != FormatNv12 ||
                width < 2 || height < 2 || stride < width)
            {
                return false;
            }

            var slotBytes = SlotPrefixSize + (long)stride * height * 3 / 2;

            if (width == _width && height == _height && stride == _stride)
            {
                _slotBytes = slotBytes;
                return true;
            }

            // 几何真的变了。**这一步不能省**：段的大小建完就改不了，虚拟摄像头那侧理论上
            // 已经缩过了（`ShmemFrameSource::FitGeometryToSection`），但那是它的账 ——
            // 这边按头算出来的偏移必须自己确认落在段里，才敢往里写。
            // 这也是整个函数里唯一一次 VirtualQuery：正常每帧只有上面那几次内存读。
            var mappingBytes = (HeaderSize + SlotCount * slotBytes + 63) / 64 * 64;
            var viewSize = QueryViewSize(_view);
            if (viewSize != 0 && (ulong)viewSize < (ulong)mappingBytes) return false;

            Log?.Invoke(
                $"段头改了几何：{_width}x{_height} stride={_stride} → {width}x{height} " +
                $"stride={stride}（虚拟摄像头那侧按它读到的配置重写的）。这边跟着它走。");
            _width = width;
            _height = height;
            _stride = stride;
            _slotBytes = slotBytes;
            // 几何变了，之前那句「尺寸对不上」的抱怨就不再适用 —— 让它有机会再喊一次。
            Volatile.Write(ref _geometryMismatch, 0);
            return true;
        }
        return false;
    }

    /// <summary>
    /// 发布一帧。数据按 <paramref name="srcStride"/> 分行的 NV12，**假定 UV 紧跟在
    /// Y 之后**（<c>data + srcStride * height</c>）。解码器的两个平面一般不满足这个假定 ——
    /// 见下面那个重载。
    /// </summary>
    /// <param name="data">NV12 数据起点。**调用方要保证这块内存在这个调用期间有效** ——
    /// 这里会同步拷完，不持有它。</param>
    /// <param name="srcStride">
    /// 源数据的行跨距（字节）。硬解码器常常对齐到 16/32/64，**通常大于 width** ——
    /// 所以下面按行拷，不是一次 memcpy 拉倒。
    /// </param>
    /// <param name="ptsUs">这一帧的时间戳（微秒），原样进段里，读方只拿它写日志。</param>
    /// <returns>写进去了返回 true。段没打开、尺寸对不上、或者虚拟摄像头那侧正在重写段头
    /// 返回 false（**并且不写**）—— 后两种都只是丢掉这一帧，下一帧照常。</returns>
    public bool Publish(nint data, int srcStride, int width, int height, long ptsUs)
        => Publish(data, srcStride,
            data == nint.Zero ? nint.Zero : data + (nint)((long)srcStride * height),
            srcStride, width, height, ptsUs);

    /// <summary>
    /// 发布一帧，**两个平面分别给指针**。
    ///
    /// 存在的理由：解码器给的两片**不一定挨着**。FFmpeg 默认分配器把两个平面放在同一块里，
    /// 但 Y 之后会按 32 对齐（1080 → 1088），于是 UV 的起点是
    /// <c>linesize * 1088</c>，不是 <c>linesize * 1080</c>。
    /// 硬解码器就更不用说了。只给 Y 的指针的话，这类帧只能整个丢掉或者白转一趟。
    /// </summary>
    /// <param name="y">Y 平面起点。</param>
    /// <param name="yStride">Y 的行跨距（字节）。</param>
    /// <param name="uv">UV 交错平面起点（U0 V0 U1 V1 …）。</param>
    /// <param name="uvStride">UV 的行跨距（字节），通常等于 <paramref name="yStride"/>。</param>
    public bool Publish(nint y, int yStride, nint uv, int uvStride, int width, int height, long ptsUs)
        => Publish(y, yStride, uv, uvStride, width, height, 0, false, ptsUs);

    /// <summary>
    /// 发布一帧，**两个平面分别给指针**，同时把画面方向（顺时针旋转 + 水平翻转）在拷贝
    /// 的那一趟里做掉。
    /// </summary>
    /// <remarks>
    /// <para>
    /// 方向是<b>折进本来就要做的这次拷贝</b>的，不多走一趟内存 —— 旋转对 CPU 来说就是
    /// 「换个位置写」，既然非拷不可，就没有必要先拷后转。代价是 seqlock 的奇数窗口变长
    /// （90° 比 memcpy 慢一个数量级，实测 2880×2160 是 2.7ms），读方 8 次重试的余量
    /// 相应变小；三槽通常还能挑到旧一帧的稳定槽，所以只是偶尔多丢一帧。
    /// </para>
    /// <para>
    /// <paramref name="width"/> / <paramref name="height"/> 是<b>旋转之前</b>的源尺寸；
    /// 段头声明的是旋转<b>之后</b>的尺寸。两者必须能对上，对不上整帧丢掉（和尺寸不匹配
    /// 是同一条路）。
    /// </para>
    /// </remarks>
    /// <param name="rotation">顺时针 0 / 90 / 180 / 270。其他值按 <see cref="Nv12Transform.Normalize"/> 规整。</param>
    /// <param name="mirror">左右翻转。**在目标空间里**最后一步生效，和预览那侧同一件事。</param>
    public bool Publish(nint y, int yStride, nint uv, int uvStride,
                        int width, int height, int rotation, bool mirror, long ptsUs)
    {
        if (_disposed || _view == null || y == nint.Zero || uv == nint.Zero) return false;

        // ★ 每帧重读头里的几何 —— 见类注释里「这个头是会被改的」那一段。
        // 读不到（对面正在重写头、或者头变得不可用）就这一帧不发：宁可少一帧，
        // 也不能按错误算出来的槽偏移往里写。
        if (!RefreshGeometry()) return false;

        var (wantWidth, wantHeight) = Nv12Transform.RotatedSize(width, height, rotation);

        if (wantWidth != _width || wantHeight != _height)
        {
            if (Volatile.Read(ref _geometryMismatch) == 0)
            {
                Volatile.Write(ref _geometryMismatch, 1);
                Log?.Invoke(
                    $"这一帧是 {width}x{height}（转 {rotation}° 之后 {wantWidth}x{wantHeight}），" +
                    $"段却声明 {_width}x{_height} —— **整帧丢掉**，虚拟摄像头那边会停在上一帧。" +
                    "段的尺寸是它那侧定的（来自 " +
                    @"%ProgramData%\CamTransmitter\vcamrc，用 vcamctl geometry 改），" +
                    "要么把帧缩放到它要的尺寸，要么把段改过来。");
            }
            return false;
        }

        if (yStride < width)
        {
            Log?.Invoke($"源 stride={yStride} 比宽度 {width} 还小 —— 数据不自洽，丢帧。");
            return false;
        }

        // 旋转那条路把 UV 当成「2 字节一个单元」来搬，宽度和跨距都得是偶数，
        // 否则会把 U/V 对拆开。NV12 的色度本来就是 2×2 下采样，出现奇数就是上游
        // 数据已经坏了 —— 这里只负责不把它变成花屏。
        if ((rotation != 0 || mirror) && (((width | height | uvStride) & 1) != 0))
        {
            Log?.Invoke(
                $"要旋转的帧 {width}x{height}、UV 跨距 {uvStride} 里有奇数 —— " +
                "NV12 的 UV 是按 2 字节一组的，奇数没法整组搬，丢帧。");
            return false;
        }

        Volatile.Write(ref _geometryMismatch, 0);
        var frameIndex = ++_frameIndex;
        var hdr = (Header*)_view;
        var slotOffset = (long)(frameIndex % SlotCount) * _slotBytes;
        var slot = (Slot*)(_view + HeaderSize + (nint)slotOffset);

        // 契约 3 的发布序列。memcpy 期间 seqlock 是奇数，读方会跳过这一槽 ——
        // **不要**用 MemoryBarrier 偷懒省掉这两次递增：读方判「这一槽稳不稳」看的就是
        // 它的奇偶，省掉就等于把撕裂的帧交给读方。
        Interlocked.Increment(ref slot->slotSeqlock);
        Volatile.Write(ref slot->frameIndex, (long)frameIndex);
        Volatile.Write(ref slot->ptsUs, ptsUs);
        Volatile.Write(ref slot->width, (uint)_width);

        if (rotation == 0 && !mirror)
        {
            // 不转那条路一个字节的语义都不能动 —— 它有整帧 memcpy 的快路。
            CopyNv12ToSlot(y, yStride, uv, uvStride, slot + 1);
        }
        else
        {
            var dstY = (nint)(slot + 1);
            Nv12Transform.Copy(y, yStride, uv, uvStride, width, height,
                               dstY, dstY + (nint)((long)_stride * _height), _stride,
                               rotation, mirror);
        }

        Interlocked.Increment(ref slot->slotSeqlock);

        Interlocked.Increment(ref hdr->frameIndex);
        Volatile.Write(ref hdr->ptsUs, ptsUs);
        hdr->flags |= FlagPublishedOnce;

        if (_frameReady != nint.Zero) SetEvent(_frameReady);

        // 心跳：每秒一次，读方靠它区分「写方挂了」和「暂时没新帧」（契约 3）。
        var now = Environment.TickCount64;
        if (now - _lastAliveTick >= WriterAliveIntervalMs)
        {
            _lastAliveTick = now;
            if (_writerAlive != nint.Zero) SetEvent(_writerAlive);
        }

        // 界面那份统计。**先写时刻再计数**：这样界面只要看到帧数不为零，
        // 「最近一帧」就一定有个真时刻可读，不会是那个「从没发过」的 0。
        Interlocked.Exchange(ref _lastPublishTicks, now);
        Interlocked.Increment(ref _published);

        return true;
    }

    /// <summary>
    /// 按行把 NV12 拷进槽里。目标一侧是**紧密**的（stride == width，DLL 建段时就是这么写的），
    /// 源一侧的行跨距和两个平面的位置由调用方给。
    /// </summary>
    /// <remarks>
    /// 两个前提都满足了才走一次 memcpy 的快路：源 stride 等于目标 stride，**并且** UV 正好
    /// 接在 Y 后面。1080p 是每帧 3 MB、每秒 30 帧，逐行拷那一百多万次 memcpy 是白花的。
    /// 但**不能**因此假设源总是紧密的：硬解码器给的就是带对齐的，
    /// 而 FFmpeg 默认分配器也会把 Y 之后按 32 对齐（1080 → 1088）。
    /// </remarks>
    private void CopyNv12ToSlot(nint y, int yStride, nint uv, int uvStride, void* dst)
    {
        var dstBytes = (byte*)dst;

        if (yStride == _stride && uvStride == _stride &&
            uv == y + (nint)((long)yStride * _height))
        {
            Buffer.MemoryCopy((void*)y, dstBytes, _slotBytes - SlotPrefixSize,
                (long)_stride * _height * 3 / 2);
            return;
        }

        var srcY = (byte*)y;
        for (var r = 0; r < _height; r++)
        {
            Buffer.MemoryCopy(srcY + (long)r * yStride, dstBytes + (long)r * _stride,
                _stride, _width);
        }

        // UV 是交错平面，行数是 height/2，每行 width 字节。
        var srcUv = (byte*)uv;
        var dstUv = dstBytes + (long)_stride * _height;
        for (var r = 0; r < _height / 2; r++)
        {
            Buffer.MemoryCopy(srcUv + (long)r * uvStride, dstUv + (long)r * _stride, _stride,
                _width);
        }
    }

    /// <summary>
    /// 主动说一句「我停了」。读方（相机 App）据此知道不是「暂时没新帧」而是写方走了。
    /// </summary>
    public void MarkStopped()
    {
        if (_view == null) return;
        ((Header*)_view)->state = StateStopped;
        if (_writerAlive != nint.Zero) SetEvent(_writerAlive);
    }

    public void Dispose()
    {
        if (_disposed) return;
        _disposed = true;

        // 和 TryOpen 互斥：界面每秒都在探段，正好和关窗撞上就会「这边刚映射好、
        // 那边已经把句柄关了」，那条路会漏一个句柄和一个视图。
        lock (_openGate)
        {
            MarkStopped();

            if (_view != null)
            {
                UnmapViewOfFile((nint)_view);
                _view = null;
            }
            // 句柄泄漏是这个设计的头号敌人（契约第 6 节）：DLL 会被反复加载卸载，
            // 每一条路径都要配一个 CloseHandle，包括这里。
            Close(_frameReady);
            Close(_writerAlive);
            Close(_mapping);
            _frameReady = _writerAlive = _mapping = nint.Zero;
        }
    }

    private static void Close(nint h)
    {
        if (h != nint.Zero) CloseHandle(h);
    }

    private static nint QueryViewSize(byte* view)
    {
        if (VirtualQuery((nint)view, out var mbi, (nuint)Marshal.SizeOf<MEMORY_BASIC_INFORMATION>())
            != 0)
        {
            return (nint)mbi.RegionSize;
        }
        return nint.Zero;
    }

    // ---- P/Invoke ------------------------------------------------------------

    [StructLayout(LayoutKind.Sequential)]
    private struct MEMORY_BASIC_INFORMATION
    {
        public nint BaseAddress;
        public nint AllocationBase;
        public uint AllocationProtect;
        public nuint RegionSize;
        public uint State;
        public uint Protect;
        public uint Type;
    }

    [DllImport("kernel32.dll", EntryPoint = "OpenFileMappingW", SetLastError = true,
        CharSet = CharSet.Unicode)]
    private static extern nint OpenFileMappingW(uint desiredAccess, bool inheritHandle, string name);

    [DllImport("kernel32.dll", EntryPoint = "OpenEventW", SetLastError = true,
        CharSet = CharSet.Unicode)]
    private static extern nint OpenEventW(uint desiredAccess, bool inheritHandle, string name);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern byte* MapViewOfFile(nint hMapping, uint access, uint offsetHigh,
        uint offsetLow, nuint bytes);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool UnmapViewOfFile(nint baseAddress);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool SetEvent(nint hEvent);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool CloseHandle(nint hObject);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern nuint VirtualQuery(nint address, out MEMORY_BASIC_INFORMATION buffer,
        nuint length);
}
