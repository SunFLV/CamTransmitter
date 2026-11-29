using System.Diagnostics;
using System.Runtime.InteropServices;
using CamTransmitter.Core;

namespace CamTransmitter.Probe;

/// <summary>
/// <see cref="Nv12Transform"/> 的自检：旋转/翻转的<b>方向</b>对不对、UV 有没有被拆散、
/// 以及一帧要花多少毫秒。
/// </summary>
/// <remarks>
/// <para>
/// 这个自检存在的唯一理由：<b>旋转错了是看不出来的</b>。转 90° 还是 270° 在相机 App 里
/// 都「转了一下」，只有拿一段认识的画面才分得出；而 UV 被拆散（U/V 对调）表现出来像
/// 白平衡坏了，更容易往别处查。所以方向必须在这里钉死，不能靠眼睛。
/// </para>
/// <para>
/// 三个层次，缺一不可：
/// <list type="number">
/// <item><b>角标落点</b> —— 手写的期望值（「顺时针 90°，源左上角应该跑到目标右上角」），
///   完全不看实现。它能抓住整体方向反了这种错。</item>
/// <item><b>逐像素对账</b> —— 拿 <see cref="Nv12Transform.Map"/> 算出期望的整幅图，
///   和 <see cref="Nv12Transform.Copy"/> 实际写出来的逐字节比。它能抓住实现里的下标错。</item>
/// <item><b>UV 单体</b> —— U 和 V 用不同的值，转完每一对必须还是「先 U 后 V、绑在同一个
///   像素上」。这条专治「列反转按单字节做」那个错。</item>
/// </list>
/// 前两条缺一不可：单独任何一条都可能被同一个错误同时满足（Map 和 Copy 一起写错的话，
/// 第 2 条是绿的；而只查角标又盯不住整幅图里的一块）。
/// </para>
/// <para>
/// <b>刻意用非方阵（6×4）。</b> 方阵会把「宽高互换写反了」整片盖住 —— 那正是最容易错的一处。
/// </para>
/// </remarks>
internal static class RotateSelfTest
{
    /// <summary>8 种组合：0/90/180/270 × 翻转/不翻转。</summary>
    private static readonly (int Rotation, bool Mirror)[] Combos =
    [
        (0, false), (0, true),
        (90, false), (90, true),
        (180, false), (180, true),
        (270, false), (270, true),
    ];

    public static int Run(string[] args)
    {
        var problems = new List<string>();

        foreach (var (rotation, mirror) in Combos) CheckFrame(rotation, mirror, problems);
        foreach (var (rotation, mirror) in Combos) CheckUvPairs(rotation, mirror, problems);

        Console.WriteLine();
        if (problems.Count > 0)
        {
            foreach (var p in problems) Console.WriteLine($"  ✗ {p}");
            Console.WriteLine($"  ✗ 旋转自检失败：{problems.Count} 项");
            return 1;
        }

        Console.WriteLine("  ✓ 8 种组合：角标落点（手写期望）、逐像素对账、UV 单体都对");
        Console.WriteLine("  ✓ 逐像素映射和预览那侧用的矩阵是同一个方向");
        CheckVcamGeometry(problems);
        if (problems.Count > 0)
        {
            foreach (var p in problems) Console.WriteLine($"  ✗ {p}");
            Console.WriteLine($"  ✗ 旋转自检失败：{problems.Count} 项");
            return 1;
        }

        Console.WriteLine("  ✓ 虚拟摄像头该声明的几何跟着旋转后的尺寸走（和发帧那边是同一个算法）");
        Benchmark();
        return 0;
    }

    /// <summary>
    /// <see cref="VcamGeometry.For"/> 的断言，外加一条<b>跨模块的不变量</b>。
    /// </summary>
    /// <remarks>
    /// <para>
    /// 这条不变量才是这个自检真正的价值所在：界面那侧把 <c>VcamGeometry.For</c> 的结果
    /// 写进 <c>vcamrc</c>（虚拟摄像头按它声明媒体类型），而发帧那侧
    /// （<c>SharedMemoryWriter.Publish</c>）拿 <c>Nv12Transform.RotatedSize</c> 去要求
    /// 段头必须是这个尺寸。<b>两者必须相等</b> —— 差一个像素，表现就是
    /// 「整帧丢、相机 App 里停在上一帧」，而两边各自单看都是对的。
    /// </para>
    /// <para>
    /// 抹偶数那条同理：NV12 的色度是 2×2 下采样，奇数宽高根本表示不了。
    /// 原生侧的 <c>VcamConfig::NormalizeGeometry</c> 也会抹一遍，
    /// 所以这里先抹是为了让「写进去的值」和「读回来的值」天然一致
    /// —— 不然 <c>SetGeometryCheckedAsync</c> 的读回校验会天天报假警。
    /// </para>
    /// </remarks>
    private static void CheckVcamGeometry(List<string> problems)
    {
        // 覆盖真实会遇到的几档：横屏 4K、竖屏 4K（旋转之后才是它）、手机常见的 4:3。
        var streams = new[] { (1920, 1080), (2880, 2160), (1080, 1920), (1440, 1080), (1280, 720) };

        foreach (var (sw, sh) in streams)
        {
            foreach (var (rotation, mirror) in Combos)
            {
                var (w, h, fps) = VcamGeometry.For(sw, sh, 60, rotation, mirror);
                var (rw, rh) = Nv12Transform.RotatedSize(sw, sh, rotation);

                // ★ 跨模块不变量：写进 vcamrc 的宽高必须和发帧那边要求段头的宽高一致
                //   （先各自抹偶数，再比）。见 <see cref="VcamGeometry"/> 的类注释。
                if (w != rw || h != rh)
                {
                    problems.Add(
                        $"VcamGeometry.For({sw}x{sh}, {rotation}°, 翻转={mirror}) 给出 {w}x{h}，" +
                        $"而发帧那侧要求段头是 {rw}x{rh} —— 两边对不上就是整帧丢");
                }

                if ((w & 1) != 0 || (h & 1) != 0)
                {
                    problems.Add(
                        $"VcamGeometry.For({sw}x{sh}, {rotation}°) 给出 {w}x{h} —— 有奇数边。" +
                        "原生侧会把它规整掉，然后读回校验报假警");
                }

                if (fps != 60)
                {
                    problems.Add($"VcamGeometry.For 把帧率改成了 {fps} —— 几何那一路不该碰帧率");
                }

                if (mirror && VcamGeometry.For(sw, sh, 60, rotation, false) != (w, h, fps))
                {
                    problems.Add($"翻转改变了 {sw}x{sh}@{rotation}° 的尺寸 —— 翻转换不了尺寸");
                }
            }
        }
    }

    // ---- 方向 + 逐像素 ----

    private static void CheckFrame(int rotation, bool mirror, List<string> problems)
    {
        // 6×4 的源：每个像素一个不重复的值（1 起 —— 0 留作「没写到」的标记）。
        const int srcW = 6, srcH = 4;
        var srcBytes = srcW * srcH * 3 / 2;
        var src = new byte[srcBytes];

        for (var y = 0; y < srcH; y++)
            for (var x = 0; x < srcW; x++)
                src[y * srcW + x] = (byte)(1 + y * srcW + x);

        // UV：每一对都是「先 U 后 V」，两个字节不同，好认。
        for (var i = 0; i < srcW * srcH / 2 / 2; i++)
        {
            src[srcW * srcH + i * 2] = (byte)(0x10 + i);
            src[srcW * srcH + i * 2 + 1] = (byte)(0x80 + i);
        }

        var (dstW, dstH) = Nv12Transform.RotatedSize(srcW, srcH, rotation);
        var dst = new byte[dstW * dstH * 3 / 2];

        Copy(src, srcW, srcH, dst, dstW, dstH, rotation, mirror);

        var label = Label(rotation, mirror);

        // ---- 第 1 条：两个角。手写的期望，不看 Map。 ----
        //
        // 「顺时针 90°」的判据就是这两条：源左上角去目标右上角、源左下角去目标左上角。
        // 只查一个角的话，方向整个反了也可能碰巧满足。
        var (tlX, tlY) = ExpectedCorner(rotation, mirror, dstW, dstH, 0, 0);
        var (blX, blY) = ExpectedCorner(rotation, mirror, dstW, dstH, 0, 1);

        Expect(label + "源左上角", src[0], dst[tlY * dstW + tlX], tlX, tlY, problems);
        Expect(label + "源左下角", src[(srcH - 1) * srcW], dst[blY * dstW + blX], blX, blY, problems);

        // ---- 第 2 条：整幅逐像素对账 ----
        var (m11, m12, m21, m22) = Nv12Transform.Matrix(rotation, mirror);
        var (minX, minY) = BoundingOffset(srcW, srcH, m11, m12, m21, m22);

        for (var y = 0; y < srcH; y++)
        {
            for (var x = 0; x < srcW; x++)
            {
                var (X, Y) = Nv12Transform.Map(rotation, mirror, srcW, srcH, x, y);
                var want = src[y * srcW + x];
                var got = dst[Y * dstW + X];

                if (got != want)
                {
                    problems.Add($"{label}：源 ({x},{y}) 的值 {want} 该在目标 ({X},{Y})，那里是 {got}");
                    return;
                }

                // ---- 和预览那侧的矩阵对账 ----
                //
                // ★ 按**像素中心**映射。矩阵那套是连续坐标（把框 [0,w]×[0,h] 送到
                //   [0,dstW]×[0,dstH]），所以源像素 (x,y) 的中心在 (x+0.5, y+0.5)，
                //   映射过去再退半格才是目标像素的下标。用左上角去对会差一格 ——
                //   这正是「像素这边的 -1」的来历，也是两边最容易漂开的地方。
                var mx = (x + 0.5) * m11 + (y + 0.5) * m21 - minX;
                var my = (x + 0.5) * m12 + (y + 0.5) * m22 - minY;

                if ((int)Math.Round(mx - 0.5) != X || (int)Math.Round(my - 0.5) != Y)
                {
                    problems.Add(
                        $"{label}：源 ({x},{y}) 在矩阵下落到 ({mx:0.##},{my:0.##})、" +
                        $"像素下标 ({(int)Math.Round(mx - 0.5)},{(int)Math.Round(my - 0.5)})，" +
                        $"Map 却说 ({X},{Y}) —— 预览和发帧不是同一个方向");
                    return;
                }
            }
        }
    }

    /// <summary>
    /// 源的一个角在目标里应该在哪儿 —— <b>手写</b>的，不查 <see cref="Nv12Transform.Map"/>。
    /// <paramref name="cornerX"/> 0 = 源左边、1 = 源右边；<paramref name="cornerY"/> 0 = 上、1 = 下。
    /// </summary>
    private static (int X, int Y) ExpectedCorner(int rotation, bool mirror,
                                                 int dstW, int dstH, int cornerX, int cornerY)
    {
        // 源的四条边各自落到目标的哪条边（0 = 左/上 那一侧，1 = 右/下 那一侧）：
        //   0°  ：左→左、上→上     （原样）
        //   90° ：左→上、上→右     （顺时针，左边成了上边）
        //   180°：左→右、上→下     （全反）
        //   270°：左→下、上→左     （逆时针）
        // 落成两个「边号」就够定位一个角了。
        //
        // ★ 90/270 是转置：目标的 X 由源的「上下」定、Y 由源的「左右」定。
        //   轴这么一换，在方阵上看不出来 —— 这也是这个自检非用非方阵不可的原因之一。
        var (xSide, ySide) = rotation switch
        {
            90 => (1 - cornerY, cornerX),   // 左→上 ⇒ 目标的 X 侧来自源的上下
            270 => (cornerY, 1 - cornerX),  // 上→左 ⇒ 目标的 Y 侧来自源的左右
            180 => (1 - cornerX, 1 - cornerY),
            _ => (cornerX, cornerY),
        };

        var X = xSide == 0 ? 0 : dstW - 1;
        var Y = ySide == 0 ? 0 : dstH - 1;

        // 翻转是**最后**一步：在目标空间里左右对调。
        return (mirror ? dstW - 1 - X : X, Y);
    }

    private static void Expect(string what, byte want, byte got, int X, int Y, List<string> problems)
    {
        if (got != want)
        {
            problems.Add($"{what}（值 {want}）没落到目标 ({X},{Y})，那里是 {got}");
        }
    }

    /// <summary>镜像会把坐标压到负半轴，平移量 = 外接矩形的负最小值。
    /// 和预览那侧 <c>MainWindow.BuildViewTransform</c> 用的是同一个算法。</summary>
    private static (double MinX, double MinY) BoundingOffset(double w, double h,
                                                             double m11, double m12,
                                                             double m21, double m22)
    {
        double minX = 0, minY = 0;
        foreach (var (x, y) in new[] { (0.0, 0.0), (w, 0.0), (0.0, h), (w, h) })
        {
            minX = Math.Min(minX, x * m11 + y * m21);
            minY = Math.Min(minY, x * m12 + y * m22);
        }

        return (minX, minY);
    }

    // ---- UV 不能拆散 ----

    /// <summary>
    /// 任何「列反转」如果按单字节做，U 和 V 就会对调。这里 U 全填 0x11、V 全填 0x22
    /// （位置无关，只看谁在前），转完只要有一对的顺序反了就是那个错。
    /// </summary>
    private static void CheckUvPairs(int rotation, bool mirror, List<string> problems)
    {
        const int w = 6, h = 4;
        var frame = new byte[w * h * 3 / 2];

        // Y 填个非零值，好让「目标里出现 0」这件事真的等于「这里没写到」。
        for (var i = 0; i < w * h; i++) frame[i] = 0x33;

        for (var i = 0; i < w * h / 4; i++)
        {
            frame[w * h + i * 2] = 0x11;      // U
            frame[w * h + i * 2 + 1] = 0x22;  // V
        }

        var (dstW, dstH) = Nv12Transform.RotatedSize(w, h, rotation);
        var dst = new byte[dstW * dstH * 3 / 2];

        Copy(frame, w, h, dst, dstW, dstH, rotation, mirror);

        var label = Label(rotation, mirror);

        // Y 平面写满了没？（源 Y 全是 0x33，目标里出现 0 只可能是「这儿没写到」）
        for (var i = 0; i < dstW * dstH; i++)
        {
            if (dst[i] == 0)
            {
                problems.Add($"{label}：目标 Y 的第 {i} 个字节没被写到（Copy 漏了一块）");
                return;
            }
        }

        var uv = dstW * dstH;
        for (var i = 0; i < dstW * dstH / 2; i += 2)
        {
            if (dst[uv + i] != 0x11 || dst[uv + i + 1] != 0x22)
            {
                problems.Add(
                    $"{label}：目标 UV 的第 {i / 2} 对被拆散了 —— " +
                    $"(0x{dst[uv + i]:X2},0x{dst[uv + i + 1]:X2})，应该是 (0x11,0x22)（U 在前）");
                return;
            }
        }
    }

    // ---- 计时 ----

    /// <summary>
    /// 一帧要多少毫秒。这是<b>接进解码线程之前必须先看</b>的数：那条线程每帧已经背着软解
    /// （4K60 的 HEVC Main10 是几个核的活），旋转再吃掉十几毫秒就是把预览帧率直接拖下来。
    /// </summary>
    private static void Benchmark()
    {
        // ★ 计时必须在 Release 下看。分块转置那条路在 Debug 下没法内联，
        //   同一段代码在 Debug 里量出来能到 30ms，Release 是 2.7ms —— 差十倍，
        //   照 Debug 的数去否决算法会得出完全相反的结论。
#if DEBUG
        Console.WriteLine();
        Console.WriteLine("  ⚠ 这是 Debug 版，下面的毫秒数没有参考价值（Release 下快十倍）");
        Console.WriteLine("    要真看数就用： dotnet run -c Release --project pc/src/CamTransmitter.Probe -- rotate");
#endif

        const int w = 2880, h = 2160;   // 手机常见的 4:3 4K 档
        var (dstW, dstH) = Nv12Transform.RotatedSize(w, h, 90);

        var src = new byte[w * h * 3 / 2];
        var dst = new byte[dstW * dstH * 3 / 2];
        var same = new byte[w * h * 3 / 2];

        // 计时那几帧用带填充的行跨距更接近真机（解码器给的是 16/32/64 对齐的），
        // 但这里先用紧密排布 —— 差的是 memcpy 的长度，不是算法。
        Console.WriteLine();
        Console.WriteLine($"  计时（{w}×{h} NV12，10 帧取平均；30fps 的预算是 33ms）:");

        Time("不转（整帧 memcpy 基线）", 10, () => Copy(src, w, h, same, w, h, 0, false));
        Time("180°", 10, () => Copy(src, w, h, same, w, h, 180, false));
        Time("90°", 10, () => Copy(src, w, h, dst, dstW, dstH, 90, false));
        Time("90° + 翻转", 10, () => Copy(src, w, h, dst, dstW, dstH, 90, true));
    }

    private static void Time(string label, int iterations, Action action)
    {
        action();   // 先跑一次让页和 JIT 就位
        var sw = Stopwatch.StartNew();
        for (var i = 0; i < iterations; i++) action();
        sw.Stop();

        Console.WriteLine($"    {label,-24} {sw.Elapsed.TotalMilliseconds / iterations:0.00} ms/帧");
    }

    private static void Copy(byte[] src, int srcW, int srcH, byte[] dst, int dstW, int dstH,
                             int rotation, bool mirror)
    {
        using var s = new Pinned(src, srcW * srcH);
        using var d = new Pinned(dst, dstW * dstH);

        Nv12Transform.Copy(s.Y, srcW, s.Uv, srcW, srcW, srcH,
                           d.Y, d.Uv, dstW, rotation, mirror);
    }

    private static string Label(int rotation, bool mirror) => $"{rotation}°{(mirror ? "+翻转" : "")}";

    /// <summary>钉住一块托管数组，给出 Y / UV 两个平面的指针（紧密 NV12：UV 紧跟 Y）。</summary>
    private sealed class Pinned : IDisposable
    {
        private readonly GCHandle _handle;
        private readonly int _yPlaneBytes;

        public Pinned(byte[] data, int yPlaneBytes)
        {
            _handle = GCHandle.Alloc(data, GCHandleType.Pinned);
            _yPlaneBytes = yPlaneBytes;
            Y = _handle.AddrOfPinnedObject();
        }

        public nint Y { get; }

        public nint Uv => Y + _yPlaneBytes;

        public void Dispose() => _handle.Free();
    }
}
