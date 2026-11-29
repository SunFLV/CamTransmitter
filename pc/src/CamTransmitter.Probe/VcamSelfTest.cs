using System.Diagnostics;
using System.Globalization;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.RegularExpressions;
using CamTransmitter.Core;

namespace CamTransmitter.Probe;

/// <summary>
/// <c>ctprobe vcam</c>：**一个进程写共享内存，让 DLL 自己去读**，然后核对读回来的是不是我们写的东西。
///
/// <para>
/// 这条路存在的理由是计划里那句话 —— 它能把两种完全不同的失败分开：
/// </para>
/// <list type="bullet">
/// <item><b>契约实现错了</b>：这边红。共享内存的布局、seqlock、stride 拷贝有一处不对，
/// 这里就过不去，而原因离得很近，能直接查。</item>
/// <item><b>Frame Server 加载不了 DLL</b>：这边全绿，相机 App 里还是没画面。
/// 那方向就只剩注册、DACL、媒体源契约三件事，不用再怀疑共享内存。</item>
/// </list>
/// <para>
/// 关键在于**读方是真的 C++ 那一半**：这里不自己再写一个 C# 读方去自证 ——
/// 那只能证明「我写的东西我自己读得懂」，而真正会被加载进 session 0 的是
/// <c>ShmemFrameSource</c>。所以走法是把 DLL 交给 <c>vcamctl selftest</c> 直接驱动
/// （它不注册、不提权、不经过 Frame Server），再看它从帧里抄出来的头 8 个字节。
/// </para>
/// <para>
/// 为什么要比**像素**而不是比帧数或时间戳：样本时间戳由
/// <c>VcamSource::CreateSample</c> 用 <c>MFGetSystemTime()</c> 盖，画面一动不动它照样
/// 每帧都不同。只有内容能证明「帧来源真的在给新东西」——
/// 而这一点正是「真帧」和「合成彩条兜底」的分界。
/// </para>
/// <para>
/// <b>段是 DLL 那侧建的</b>（见 <see cref="SharedMemoryWriter"/> 的类注释：建 <c>Global\</c>
/// 对象要特权，非提权的用户进程没有）。所以这里的顺序是反的：**先让写方开始等段，
/// 再启动 DLL**。反过来的话，DLL 那三轮会在写方连上之前就跑完，抓到的全是彩条。
/// </para>
/// <para>
/// 也正因为两边都是**同一个非提权用户、同一个会话**，这一趟用的段名是
/// <c>Local\</c> 下的（<see cref="SelfTestSectionName"/>）—— <c>Global\</c> 那个名字
/// 在这一趟里两边都建不出来。**契约的布局一条不改，验的正是布局**；没验到的是
/// 「LocalService 身份下建 <c>Global\</c> 段」这一步，那一步只能在真机上验
/// （相机 App 打开 → Frame Server 加载 DLL）。
/// </para>
/// </summary>
internal static class VcamSelfTest
{
    /// <summary>
    /// 自检专用的段名。**必须和 DLL 那边看到的一样** —— 通过环境变量
    /// <c>CAMTRANSMITTER_VCAM_SHMEM</c> 传给子进程，见
    /// <c>ShmemFrameSource.cpp</c> 里的 <c>ReadSectionName</c>。
    /// </summary>
    private const string SelfTestSectionName = @"Local\CamTransmitter.VCam.selftest";

    private const int Fps = 30;

    /// <summary>写进每帧头 4 个字节的标记。合成彩条永远不可能产出它 ——</summary>
    /// <remarks>
    /// 这就是「读到的是真帧」的判据：彩条的头几个字节是亮度的斜坡，是连续变化的值，
    /// 撞上这 4 个字节只能是巧合。
    /// </remarks>
    private static readonly byte[] Marker = "CTSH"u8.ToArray();

    private static readonly Regex MarkerLine =
        new(@"^\s*MARKER ([0-9A-Fa-f]{16})\s*$", RegexOptions.Multiline | RegexOptions.Compiled);

    public static int Run(string[] args)
    {
        var nativeDir = Path.Combine("pc", "native", "bin", "x64", "Release");
        var seconds = 0.0;
        var splitPlanes = false;
        var rotation = 0;
        var mirror = false;

        for (var i = 0; i < args.Length; i++)
        {
            switch (args[i])
            {
                case "--native" when i + 1 < args.Length: nativeDir = args[++i]; break;
                case "--seconds" when i + 1 < args.Length:
                    seconds = double.Parse(args[++i], CultureInfo.InvariantCulture);
                    break;
                case "--split-planes": splitPlanes = true; break;
                case "--rotate" when i + 1 < args.Length:
                    rotation = int.Parse(args[++i], CultureInfo.InvariantCulture);
                    break;
                case "--mirror": mirror = true; break;
                default:
                    if (!args[i].StartsWith("--")) nativeDir = args[i];
                    break;
            }
        }

        rotation = Nv12Transform.Normalize(rotation);

        var dll = Path.GetFullPath(Path.Combine(nativeDir, "CamTransmitterVcamSource.dll"));
        var vcamctl = Path.GetFullPath(Path.Combine(nativeDir, "vcamctl.exe"));

        if (!File.Exists(dll))
        {
            Console.Error.WriteLine($"找不到 DLL：{dll}");
            Console.Error.WriteLine("先构建：pc\\native\\build-native.cmd");
            return 1;
        }
        if (!File.Exists(vcamctl))
        {
            Console.Error.WriteLine($"找不到 vcamctl：{vcamctl}");
            return 1;
        }

        Console.WriteLine($"DLL     : {dll}");
        Console.WriteLine($"vcamctl : {vcamctl}");
        Console.WriteLine($"段名    : {SelfTestSectionName}（自检专用，见类注释）");

        // ---- 写方。注意它现在只是「打开方」，段由 DLL 建 -------------------------
        // 日志从构造函数参数走，不是对象初始化器：失败原因必须在丢弃之前就有地方去。
        using var writer = new SharedMemoryWriter(SelfTestSectionName,
            m => Console.WriteLine($"[写方] {m}"));

        using var stop = new CancellationTokenSource();
        var buffer = nint.Zero;
        long published = 0;

        var publisher = new Thread(() =>
        {
            // 段由 DLL 建（反转之后是这样），所以这里只能**等它出现**。
            //
            // ★ 但绝不能把主线程挡在这儿等 —— DLL 不启动就永远不会有段。
            //   第一版就是这么写的，结果是等满 20 秒谁也没动。所以这里只在这个
            //   后台线程里轮询，主线程紧接着就去启动 vcamctl。
            var deadline = Environment.TickCount64 + 20_000;
            while (!stop.IsCancellationRequested && Environment.TickCount64 < deadline)
            {
                if (writer.TryOpen()) break;
                Thread.Sleep(5);
            }
            if (!writer.IsOpen)
            {
                Console.Error.WriteLine(
                    "× 等了 20 秒段都没出现 —— DLL 那边没建出来（原因见上面 [写方] 那几行）。");
                return;
            }

            // 几何尺寸是**段说了算**（DLL 建段时按自己的媒体类型写进头里），所以缓冲
            // 只能等打开之后才分配，不能再像以前那样用常量。
            var w = writer.Width;
            var h = writer.Height;
            var stride = writer.Stride;

            // ★ 旋转时：段里那个尺寸是**转完之后**的尺寸，源要按转之前的样子发
            //   —— 和 PreviewRenderer 从段头反推「旋转前应有尺寸」是同一件事。
            //   故意**不去改 vcamrc**：这一趟验的是发帧那一路，段声明多大就发多大。
            var (srcW, srcH) = Nv12Transform.SwapsAxes(rotation) ? (h, w) : (w, h);

            // 标记要落在**源**里能转到目标头 8 个字节的那 8 个像素上 —— DLL 抄的是
            // 目标平面最前面的 8 个字节，而转 90°/270° 之后它们**在源里不是连着的**
            // （沿目标的行方向走，在源里是一列），照搬连续 8 个字节会散到别的行去，
            // 表现出来正是「读回来是彩条」，和白忙一场长得一模一样。
            var markerPixels = MarkerSourcePixels(srcW, srcH, rotation, mirror);

            // UV 平面的起点。默认紧跟在 Y 后面（契约里的紧密排布）；--split-planes 时
            // 按 FFmpeg 默认分配器的样子往后再让一段：Y 之后按 32 行对齐，
            // 1080 的帧 UV 就从 `stride * 1088` 开始 —— 这正是应用那条路真正会遇到的排布
            // （见 SharedMemoryWriter.Publish 的 7 参重载）。
            // 源那一侧的行跨距：紧密排布就是源的宽度。目标那边 stride 是段声明的
            // （读方写头时 stride == width），和这里无关。
            var srcStride = srcW;

            var uvOffset = (long)srcStride * srcH;
            if (splitPlanes)
            {
                uvOffset = (long)srcStride * ((srcH + 31) & ~31);
                Console.WriteLine($"★ 分平面模式：UV 起点在 {uvOffset}（Y 只占 {srcStride * (long)srcH}）—— " +
                                  "模拟解码器给的两个不挨着的平面");
            }

            var frameBytes = uvOffset + (long)srcStride * (srcH / 2);
            buffer = Marshal.AllocHGlobal((nint)frameBytes);
            Console.WriteLine($"写方就绪：段声明 {w}x{h} stride={stride}；" +
                              $"源按 {srcW}x{srcH} 发，方向 {rotation}°{(mirror ? " + 翻转" : "")}" +
                              $"（{frameBytes} 字节/帧）；8 个标记字节落在源 " +
                              string.Join(" ", markerPixels.Select(p => $"({p.X},{p.Y})")));
            if (w != srcW || h != srcH)
            {
                Console.WriteLine($"★ 这一段就是「旋转真的落到了段里」的判据：源 {srcW}x{srcH} 转 " +
                                  $"{rotation}° 之后正好是段声明的 {w}x{h}，对不上的话" +
                                  "Publish 会整帧拒绝（published 会停在 0，DLL 只能看到彩条）。");
            }

            var clock = Stopwatch.StartNew();
            long attempt = 0;
            long failed = 0;
            while (!stop.IsCancellationRequested)
            {
                PublishFrame(buffer, buffer + (nint)uvOffset, srcW, srcH, srcStride,
                             markerPixels, attempt);
                var ptsUs = attempt * 1_000_000L / Fps;
                // ★ 这一行就是「写」这个动作本身。少了它，整个自检会变成
                //   「造了一堆帧放在自己的内存里，然后抱怨对面读不到」——
                //   第一版就是这样：段建出来了、DLL 也连上了、三个回合都拉到了
                //   1382400 字节的帧，唯独读回来的是彩条。失败也要计数，
                //   不然「发布了 61 帧」这句话照样会印出来，把人骗过去。
                // 一律走 9 参那个重载：它带着旋转/翻转，而且 rotation==0 && !mirror 时
                // 内部走的就是和 7 参那条完全相同的快路（7 参本身也只是转发给它）。
                // 分平面与否由 uvOffset 表达 —— 它本来就在参数里。
                if (writer.Publish(buffer, srcStride, buffer + (nint)uvOffset, srcStride,
                                   srcW, srcH, rotation, mirror, ptsUs))
                    published++;
                else failed++;
                attempt++;
                var target = TimeSpan.FromSeconds(attempt / (double)Fps);
                var wait = target - clock.Elapsed;
                if (wait > TimeSpan.Zero) Thread.Sleep(wait);
            }
            Console.WriteLine($"写方收尾：发布成功 {published} 帧、被丢掉 {failed} 帧");
        })
        { IsBackground = true, Name = "vcam-selftest-publisher" };
        publisher.Start();

        try
        {
            // ---- 让真正的读方去读 -------------------------------------------------
            Console.WriteLine();
            Console.WriteLine("驱动 DLL（不提权、不注册、不经过 Frame Server）……");
            Console.WriteLine(new string('-', 72));

            var psi = new ProcessStartInfo(vcamctl)
            {
                RedirectStandardOutput = true,
                RedirectStandardError = true,
                UseShellExecute = false,
                StandardOutputEncoding = Encoding.UTF8,
                StandardErrorEncoding = Encoding.UTF8,
            };
            psi.ArgumentList.Add("selftest");
            psi.ArgumentList.Add("--dll");
            psi.ArgumentList.Add(dll);

            // ★ 段名的自检覆盖。vcamctl 是**在它自己的进程里**加载 DLL 的，所以环境变量
            //   天然传得到 ShmemFrameSource。真机上这个变量永远是空的。
            psi.Environment["CAMTRANSMITTER_VCAM_SHMEM"] = SelfTestSectionName;

            using var proc = Process.Start(psi)!;
            var stdout = proc.StandardOutput.ReadToEnd();
            var stderr = proc.StandardError.ReadToEnd();
            proc.WaitForExit(120_000);

            Console.WriteLine(stdout);
            if (!string.IsNullOrWhiteSpace(stderr)) Console.Error.WriteLine(stderr);
            Console.WriteLine(new string('-', 72));

            // ---- 判据 -------------------------------------------------------------
            var markers = MarkerLine.Matches(stdout)
                .Select(m => m.Groups[1].Value.ToUpperInvariant())
                .ToList();

            Console.WriteLine($"写方发布了 {published} 帧；从 DLL 那侧抄回来 {markers.Count} 个标记。");
            foreach (var m in markers) Console.WriteLine($"    DLL 读到的首 8 字节：{m}");

            if (markers.Count == 0)
            {
                Console.Error.WriteLine(
                    "× DLL 一帧都没抄到首字节 —— 要么它根本没给出样帧，要么采样拿不到 buffer。");
                return 1;
            }

            var bad = markers.Where(m => !m.StartsWith("43545348", StringComparison.Ordinal)).ToList();
            if (bad.Count > 0)
            {
                Console.Error.WriteLine(
                    $"× 有 {bad.Count} 个标记的头 4 字节不是 43545348（\"CTSH\"）—— " +
                    "DLL 读到的不是写方写进去的东西。最可能是它没连上段，" +
                    "退回成了合成彩条兜底。");
                return 1;
            }

            // 帧号要往前走。**这一条证明的是「读到的是活的数据」**：如果三轮回来的
            // 都是同一帧（比如读方死盯着一槽不放），帧号就会一模一样，
            // 而上面那两条检查全都会通过。
            // 帧号是按小端写进去的，抄回来是一串按内存顺序排的十六进制 —— 直接当整数
            // 解析会在进位时反过来（255 → FF000000 比 256 → 00010000 大得多），
            // monotonic 检查就此失效。所以先还原字节序。
            var indices = markers.Select(m =>
            {
                var bytes = Convert.FromHexString(m[8..]);
                Array.Reverse(bytes);
                return BitConverter.ToUInt32(bytes);
            }).ToList();
            var advancing = indices.Zip(indices.Skip(1)).All(p => p.Second > p.First);
            if (!advancing)
            {
                Console.Error.WriteLine(
                    $"× 帧号没有往前走：{string.Join(" → ", indices)}。读方拿到的是同一个" +
                    "槽里的同一帧。");
                return 1;
            }

            if (seconds > 0)
            {
                Console.WriteLine($"（按 --seconds 再让它多跑 {seconds} 秒，看写方会不会丢帧）");
                Thread.Sleep(TimeSpan.FromSeconds(seconds));
            }

            Console.WriteLine();
            Console.WriteLine("√ 共享内存契约这一侧通了：DLL 从段里读到的正是写方写进去的像素，");
            Console.WriteLine("  而且帧号在往前走。真机上再没画面，方向就只剩 Frame Server 那侧");
            Console.WriteLine("  （注册 / DACL / 媒体源契约），不用再怀疑共享内存布局。");
            Console.WriteLine();
            Console.WriteLine("  ⚠ 这一趟用的是 Local\\ 段名，所以「LocalService 身份下建 Global\\ 段」");
            Console.WriteLine("    那一步还没验过 —— 它只能靠真机（相机 App 打开 → Frame Server 加载 DLL）。");
            return 0;
        }
        finally
        {
            stop.Cancel();
            publisher.Join(TimeSpan.FromSeconds(2));
            if (buffer != nint.Zero) Marshal.FreeHGlobal(buffer);
        }
    }

    /// <summary>
    /// 造一帧 NV12 并发布。标记（<c>CTSH</c> + 帧号）按 <paramref name="markerPixels"/>
    /// 给的源像素逐个写下去，其余是有内容的画面。
    /// </summary>
    /// <remarks>
    /// 画面不是凑数：它是唯一能在相机 App 里用眼睛确认「读方拿到的是这里的东西」
    /// 的东西（相机 App 那条路不经过 ctprobe）。所以这里画一个走动的竖条 ——
    /// 静止的图案分不出「在动」和「卡住了」。
    ///
    /// <b>标记为什么不能固定写在源 (0,0)：</b> 转 90° 之后源 (0,0) 会落到目标右上角，
    /// 而 DLL 抄的是**目标**平面最前面的 8 个字节。所以调用方把「能转到目标
    /// (0,0)…(7,0) 的那 8 个源像素」算出来交给这里（不旋转时就是源的第一行前 8 个）。
    /// </remarks>
    private static unsafe void PublishFrame(nint yPlane, nint uvPlanePtr, int width, int height,
        int stride, (int X, int Y)[] markerPixels, long frameIndex)
    {
        var p = (byte*)yPlane;

        // Y 平面：背景是视频范围的深灰，加一根走动的亮条。
        var stripeWidth = 64;
        var period = width + stripeWidth;
        var stripeX = (int)(frameIndex * 8 % period);

        for (var y = 0; y < height; y++)
        {
            var row = p + (long)y * stride;
            for (var x = 0; x < width; x++)
            {
                row[x] = x >= stripeX && x < stripeX + stripeWidth ? (byte)235 : (byte)32;
            }
        }

        // UV 平面：中性 128（全灰）。这样画面是灰底 + 白条，
        // 色度平面写错位置的话会立刻在屏幕上显形。
        var uvPlane = (byte*)uvPlanePtr;
        for (var i = 0; i < (long)stride * height / 2; i++) uvPlane[i] = 128;

        // ★ 标记逐个写在目标最前面那 8 个字节对应的**源**像素上（见上面的 remarks）。
        var frame = new byte[8];
        Marker.AsSpan().CopyTo(frame);
        BitConverter.TryWriteBytes(frame.AsSpan(4), (uint)frameIndex);

        for (var i = 0; i < markerPixels.Length; i++)
        {
            var (mx, my) = markerPixels[i];
            *(p + (long)my * stride + mx) = frame[i];
        }
    }

    /// <summary>
    /// 目标的 (0,0)…(7,0) 这 8 个字节各自来自源的哪个像素。
    ///
    /// 暴力扫一遍源而不手推四个角度：手推错了的失败样子是「DLL 读回来是彩条」，
    /// 和「DLL 根本没连上段」一模一样 —— 那是最费时间的一种失败。
    /// 一次扫描填 8 个目标，扫完就停。
    /// </summary>
    private static (int X, int Y)[] MarkerSourcePixels(int srcW, int srcH, int rotation, bool mirror)
    {
        const int markLen = 8;
        var found = new (int X, int Y)[markLen];
        var seen = new bool[markLen];
        var remaining = markLen;

        for (var y = 0; y < srcH && remaining > 0; y++)
        {
            for (var x = 0; x < srcW; x++)
            {
                var (X, Y) = Nv12Transform.Map(rotation, mirror, srcW, srcH, x, y);
                if (Y != 0 || X >= markLen || seen[X]) continue;

                found[X] = (x, y);
                seen[X] = true;
                remaining--;
            }
        }

        // 每个像素在目标里都有落点，所以凑不齐只可能是 Map 坏了或者目标太窄
        // —— 报出来比默默写回 (0,0)、然后以「读回来是彩条」的样子失败强得多。
        if (remaining != 0)
        {
            throw new InvalidOperationException(
                $"{srcW}x{srcH} 在 {rotation}°{(mirror ? "+翻转" : "")} 下凑不齐目标第一行的 8 个像素" +
                $"（还差 {remaining} 个）—— 目标太窄，或者 Map 坏了");
        }

        return found;
    }
}
