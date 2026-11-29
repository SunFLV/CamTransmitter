using System.Runtime.InteropServices;
using Microsoft.ML.OnnxRuntime;
using Microsoft.ML.OnnxRuntime.Tensors;

namespace CamTransmitter.Decode;

/// <summary>
/// PC 端抠像的运行期选项。UI 线程构造，解码线程只读 —— 所以做成不可变 record。
/// </summary>
/// <param name="Enabled">PC 端抠像开关。</param>
/// <param name="Background">blur / solid / image / green / transparent。</param>
/// <param name="SolidArgb">纯色背景，C# 的 ARGB int（0xAARRGGBB）。</param>
/// <param name="ImageBgra">背景图，BGRA 字节，可为 null。</param>
/// <param name="ImageW">背景图宽。</param>
/// <param name="ImageH">背景图高。</param>
public sealed record MattingOptions(
    bool Enabled,
    string Background,
    int SolidArgb,
    byte[]? ImageBgra,
    int ImageW,
    int ImageH);

/// <summary>
/// PC 端人像分割 + 背景合成。
///
/// 插在 <c>解码之后、共享内存之前</c>：输出还是普通 NV12，
/// 所以 SharedMemoryWriter 和两种虚拟摄像头后端**一行都不用改**。
///
/// ## 硬件
///
/// ONNX Runtime 先试 DirectML（N 卡 / A 卡 / Intel 核显都吃，不用装 CUDA），
/// 失败退回 CPU。Windows 上 DML 的 `DirectML.dll` 由 `Microsoft.AI.DirectML`
/// 包的 build target 负责复制；App 工程必须显式 `PlatformTarget=x64`，
/// 否则那份 target 不生效，运行时会因为找不到 DML 而静默落 CPU。
///
/// ## 性能
///
/// **合成在 NV12 域做，不再全分辨率转 BGRA。**
/// 旧实现先把整帧 2880×2160 转 BGRA、逐像素合成、再转回 NV12，
/// 一帧要搬两遍 33MB；现在只把缩略图转 BGRA 喂模型，主帧走
/// `NV12 → 原地混色 → 输出 NV12`，虚拟摄像头那条路还能直接零拷贝发布。
///
/// 模型：
/// - 输入 <c>pixel_values</c>：float32 <c>[1,3,144,256]</c>，RGB，0..1（只 rescale）
/// - 输出 <c>alphas</c>：float32 <c>[1,1,144,256]</c>，人像置信度
/// </summary>
public sealed unsafe class PersonMatting : IDisposable
{
    private const int MaskW = 256;
    private const int MaskH = 144;

    private readonly InferenceSession _session;

    /// <summary>主帧 → 小 BGRA（喂模型 + 背景虚化）。</summary>
    private readonly PixelConverter _toSmallBgra = new();

    /// <summary>主帧 → 全尺寸 NV12（合成基底）。</summary>
    private readonly PixelConverter _toFullNv12 = new();

    /// <summary>小 BGRA（虚化后）→ 小 NV12。</summary>
    private readonly PixelConverter _smallBgToNv12 = new();

    private readonly float[] _input = new float[MaskW * MaskH * 3];
    private readonly float[] _smoothed = new float[MaskW * MaskH];
    private readonly DenseTensor<float> _tensor;

    private IntPtr _smallBgra = IntPtr.Zero;
    private IntPtr _smallBlurBgra = IntPtr.Zero;
    private IntPtr _smallBgNv12 = IntPtr.Zero;

    private IntPtr _fullNv12 = IntPtr.Zero;
    private int _fullW, _fullH;

    private bool _disposed;

    /// <summary>实际用的执行后端，写进日志用。</summary>
    public string Provider { get; }

    private PersonMatting(InferenceSession session, string provider)
    {
        _session = session;
        Provider = provider;
        _tensor = new DenseTensor<float>(_input, new[] { 1, 3, MaskH, MaskW });
        _smallBgra = Marshal.AllocHGlobal(MaskW * MaskH * 4);
        _smallBlurBgra = Marshal.AllocHGlobal(MaskW * MaskH * 4);
        _smallBgNv12 = Marshal.AllocHGlobal(MaskW * MaskH * 3 / 2);
    }

    /// <summary>
    /// 建分割器并自动选卡。
    ///
    /// DirectML 的 `device_id` 就是 DXGI 适配器序号；`0` 通常是**主显示 GPU**，
    /// 笔记本/带核显的台式机上经常是核显，而独显排在 1/2。这里先测 0：
    /// 单次推理 ≤3ms 就直接用（已经是独显级别）；否则继续测 1..3，选最快的那块。
    /// 这样 A 卡独显、N 卡、Intel Arc 都能落到实际最快的那块，不需要厂商分支。
    /// </summary>
    public static PersonMatting Create(string modelPath, int preferredDeviceId = -1)
    {
        if (!File.Exists(modelPath))
        {
            throw new FileNotFoundException("抠像模型缺失", modelPath);
        }

        // 用户在界面上明确选了一块卡：先按他的选择建，失败再回退到自动。
        if (preferredDeviceId >= 0)
        {
            try
            {
                var session = CreateDmlSession(modelPath, preferredDeviceId);
                var ms = Benchmark(session);
                return new PersonMatting(
                    session,
                    $"DirectML GPU#{preferredDeviceId} {GpuName(preferredDeviceId)} ({ms:0.0} ms)");
            }
            catch (Exception e)
            {
                Console.Error.WriteLine(
                    $"[ct] 用户选择的 DML GPU#{preferredDeviceId} 不可用，改自动选卡：{e.Message.Split('\n')[0]}");
            }
        }

        var candidates = new List<(int Id, InferenceSession Session, double Ms)>();

        for (var id = 0; id < 4; id++)
        {
            try
            {
                var session = CreateDmlSession(modelPath, id);
                var ms = Benchmark(session);
                candidates.Add((id, session, ms));
                Console.Error.WriteLine($"[ct] 抠像 DML GPU#{id}: {ms:0.00} ms/infer");

                // 已经够快，不用再折腾后面的适配器。
                if (ms <= 3.0) break;
            }
            catch (Exception e)
            {
                Console.Error.WriteLine($"[ct] 抠像 DML GPU#{id} 不可用：{e.Message.Split('\n')[0]}");
            }
        }

        if (candidates.Count > 0)
        {
            var best = candidates.OrderBy(c => c.Ms).First();
            foreach (var c in candidates)
            {
                if (c.Session != best.Session) c.Session.Dispose();
            }
            return new PersonMatting(
                best.Session,
                $"DirectML GPU#{best.Id} {GpuName(best.Id)} ({best.Ms:0.0} ms)");
        }

        Console.Error.WriteLine("[ct] DirectML 没有可用设备，抠像退回 CPU");
        return new PersonMatting(new InferenceSession(modelPath), "CPU");
    }

    private static string GpuName(int deviceId) =>
        GpuAdapters.Enumerate().FirstOrDefault(a => a.Index == deviceId)?.Name ?? "";

    private static InferenceSession CreateDmlSession(string modelPath, int deviceId)
    {
        using var options = new SessionOptions
        {
            GraphOptimizationLevel = GraphOptimizationLevel.ORT_ENABLE_ALL,
        };
        options.AppendExecutionProvider_DML(deviceId);
        return new InferenceSession(modelPath, options);
    }

    /// <summary>用固定输入跑一小组推理，返回单次耗时。只用于启动时选卡。</summary>
    private static double Benchmark(InferenceSession session)
    {
        var input = new float[1 * 3 * MaskH * MaskW];
        Array.Fill(input, 0.5f);
        var tensor = new DenseTensor<float>(input, new[] { 1, 3, MaskH, MaskW });
        var named = NamedOnnxValue.CreateFromTensor("pixel_values", tensor);

        using (session.Run(new[] { named })) { } // 触发 DML 编译/上传
        var sw = System.Diagnostics.Stopwatch.StartNew();
        const int n = 3;
        for (var i = 0; i < n; i++)
        {
            using (session.Run(new[] { named })) { }
        }
        sw.Stop();
        return sw.Elapsed.TotalMilliseconds / n;
    }

    /// <summary>
    /// 把一帧抠像并合成好，返回一个**新的 NV12 DecodedFrame**。
    ///
    /// ⚠️ 返回帧底下的内存归本类所有，下一次调用就会覆盖 —— 只许在本次回调里用。
    /// </summary>
    public DecodedFrame Apply(DecodedFrame frame, MattingOptions options)
    {
        ObjectDisposedException.ThrowIf(_disposed, this);

        var w = frame.Width;
        var h = frame.Height;
        EnsureFullBuffer(w, h);

        // 1. 缩略图：喂模型，也用来做背景虚化。256×144 上做模糊再放大，
        //    比在全分辨率上跑两趟高斯便宜一个数量级。
        _toSmallBgra.Convert(frame, PixelFormat.Bgra, _smallBgra, MaskW * 4, MaskW, MaskH);
        BuildInput();
        RunInference();

        var mode = options.Background ?? "blur";
        if (mode is "blur" or "")
        {
            BoxBlurSmall();
            ConvertSmallBgToNv12();
        }

        // 2. 主帧只转一次 NV12，之后原地混色。
        _toFullNv12.Convert(frame, PixelFormat.Nv12, _fullNv12, w, w, h);

        CompositeNv12(w, h, options, mode);

        return new DecodedFrame
        {
            Width = w,
            Height = h,
            Format = PixelFormat.Nv12,
            PtsUs = frame.PtsUs,
            Planes = new[]
            {
                new Plane(_fullNv12, w, h),
                new Plane(_fullNv12 + (nint)((long)w * h), w, h / 2),
            },
        };
    }

    private void BuildInput()
    {
        var p = (byte*)_smallBgra;
        var o = 0;
        // pixel_values 是 NCHW：[R 平面][G 平面][B 平面]。
        for (var c = 0; c < 3; c++)
        {
            for (var i = 0; i < MaskW * MaskH; i++)
            {
                _input[o++] = p[i * 4 + (2 - c)] / 255f;
            }
        }
    }

    private void RunInference()
    {
        var input = NamedOnnxValue.CreateFromTensor("pixel_values", _tensor);
        using var outputs = _session.Run(new[] { input });
        var raw = outputs[0].AsTensor<float>().ToArray();

        const float a = 0.6f;
        const float b = 1f - a;
        var n = Math.Min(_smoothed.Length, raw.Length);
        for (var i = 0; i < n; i++)
        {
            var v = raw[i];
            if (v < 0f) v = 0f;
            else if (v > 1f) v = 1f;
            _smoothed[i] = _smoothed[i] * a + v * b;
        }
    }

    /// <summary>256×144 上的两趟盒式模糊，只动 B/G/R。</summary>
    private void BoxBlurSmall()
    {
        const int r = 3;
        var src = (byte*)_smallBgra;
        var dst = (byte*)_smallBlurBgra;

        for (var y = 0; y < MaskH; y++)
        {
            var row = src + y * MaskW * 4;
            for (var x = 0; x < MaskW; x++)
            {
                var sumB = 0;
                var sumG = 0;
                var sumR = 0;
                var count = 0;
                for (var k = -r; k <= r; k++)
                {
                    var xx = x + k;
                    if (xx < 0 || xx >= MaskW) continue;
                    var q = row + xx * 4;
                    sumB += q[0];
                    sumG += q[1];
                    sumR += q[2];
                    count++;
                }
                var o = dst + y * MaskW * 4 + x * 4;
                o[0] = (byte)(sumB / count);
                o[1] = (byte)(sumG / count);
                o[2] = (byte)(sumR / count);
                o[3] = 255;
            }
        }

        for (var x = 0; x < MaskW; x++)
        {
            for (var y = 0; y < MaskH; y++)
            {
                var sumB = 0;
                var sumG = 0;
                var sumR = 0;
                var count = 0;
                for (var k = -r; k <= r; k++)
                {
                    var yy = y + k;
                    if (yy < 0 || yy >= MaskH) continue;
                    var q = dst + yy * MaskW * 4 + x * 4;
                    sumB += q[0];
                    sumG += q[1];
                    sumR += q[2];
                    count++;
                }
                var o = src + y * MaskW * 4 + x * 4;
                o[0] = (byte)(sumB / count);
                o[1] = (byte)(sumG / count);
                o[2] = (byte)(sumR / count);
                o[3] = 255;
            }
        }
    }

    private void ConvertSmallBgToNv12()
    {
        var tiny = new DecodedFrame
        {
            Width = MaskW,
            Height = MaskH,
            Format = PixelFormat.Bgra,
            PtsUs = 0,
            Planes = new[] { new Plane(_smallBgra, MaskW * 4, MaskH) },
        };
        _smallBgToNv12.Convert(tiny, PixelFormat.Nv12, _smallBgNv12, MaskW, MaskW, MaskH);
    }

    /// <summary>
    /// NV12 原地混色：Y 逐像素，UV 逐 2×2 块。
    ///
    /// 前景是刚转好的主帧，背景按模式取：虚化用小 NV12 放大、纯色/绿幕用固定 YUV、
    /// 图片按 cover 采样后现算 YUV。**不再为背景和前景各转一遍全尺寸 BGRA。**
    /// </summary>
    private void CompositeNv12(int w, int h, MattingOptions options, string mode)
    {
        var dstY = (byte*)_fullNv12;
        var dstUV = dstY + (long)w * h;

        byte* bgY = null;
        byte* bgUV = null;
        byte solidY = 0, solidU = 0, solidV = 0;

        if (mode is "blur" or "")
        {
            bgY = (byte*)_smallBgNv12;
            bgUV = bgY + MaskW * MaskH;
        }
        else if (mode is "green" or "transparent")
        {
            // BT.709 limited range 的纯绿。和 swscale 出来的前景同一套矩阵。
            solidY = 172; solidU = 41; solidV = 26;
        }
        else if (mode == "solid")
        {
            BgraToYuv(
                (byte)(options.SolidArgb & 0xFF),
                (byte)((options.SolidArgb >> 8) & 0xFF),
                (byte)((options.SolidArgb >> 16) & 0xFF),
                out solidY, out solidU, out solidV);
        }

        var image = options.ImageBgra;
        var useImage = mode == "image" && image is { Length: > 0 } && options.ImageW > 0 && options.ImageH > 0;
        var iw = options.ImageW;
        var ih = options.ImageH;
        var imageAspect = useImage ? (float)iw / ih : 0f;
        var viewAspect = (float)w / h;
        var coverX = imageAspect > viewAspect ? viewAspect / imageAspect : 1f;
        var coverY = imageAspect > viewAspect ? 1f : imageAspect / viewAspect;

        // ---- Y ----
        for (var y = 0; y < h; y++)
        {
            var my = Math.Min(MaskH - 1, y * MaskH / h);
            var maskRow = my * MaskW;
            var fgRow = dstY + (long)y * w;
            for (var x = 0; x < w; x++)
            {
                var mx = Math.Min(MaskW - 1, x * MaskW / w);
                var a = AlphaAt(_smoothed[maskRow + mx]);
                var fg = fgRow[x];
                byte bg;
                if (bgY != null)
                {
                    bg = bgY[maskRow + mx];
                }
                else if (useImage)
                {
                    var u = (x / (float)Math.Max(1, w - 1) - 0.5f) * coverX + 0.5f;
                    var v = (y / (float)Math.Max(1, h - 1) - 0.5f) * coverY + 0.5f;
                    var ix = Math.Clamp((int)(u * iw), 0, iw - 1);
                    var iy = Math.Clamp((int)(v * ih), 0, ih - 1);
                    var off = (iy * iw + ix) * 4;
                    BgraToYuv(image![off], image[off + 1], image[off + 2], out bg, out _, out _);
                }
                else
                {
                    bg = solidY;
                }
                fgRow[x] = (byte)(bg + (fg - bg) * a);
            }
        }

        // ---- UV（4:2:0，每 2×2 块一个色度）----
        var cw = w / 2;
        var ch = h / 2;
        for (var y = 0; y < ch; y++)
        {
            var my = Math.Min(MaskH - 1, (y * 2) * MaskH / h);
            var maskRow = my * MaskW;
            var fgRow = dstUV + (long)y * w;
            for (var x = 0; x < cw; x++)
            {
                var mx = Math.Min(MaskW - 1, (x * 2) * MaskW / w);
                var a = AlphaAt(_smoothed[maskRow + mx]);
                var off = x * 2;
                byte bu, bv;
                if (bgUV != null)
                {
                    var uvRow = (Math.Min(MaskH / 2 - 1, my / 2)) * MaskW;
                    var ux = mx & ~1;   // UV 是按 2 像素一组的，必须落在偶数位
                    bu = bgUV[uvRow + ux];
                    bv = bgUV[uvRow + ux + 1];
                }
                else if (useImage)
                {
                    var cx = x * 2 + 1;
                    var cy = y * 2 + 1;
                    var u = (cx / (float)Math.Max(1, w - 1) - 0.5f) * coverX + 0.5f;
                    var v = (cy / (float)Math.Max(1, h - 1) - 0.5f) * coverY + 0.5f;
                    var ix = Math.Clamp((int)(u * iw), 0, iw - 1);
                    var iy = Math.Clamp((int)(v * ih), 0, ih - 1);
                    var p = (iy * iw + ix) * 4;
                    BgraToYuv(image![p], image[p + 1], image[p + 2], out _, out bu, out bv);
                }
                else
                {
                    bu = solidU;
                    bv = solidV;
                }
                fgRow[off] = (byte)(bu + (fgRow[off] - bu) * a);
                fgRow[off + 1] = (byte)(bv + (fgRow[off + 1] - bv) * a);
            }
        }
    }

    private static float AlphaAt(float alpha)
    {
        // 羽化：硬阈值会让发丝像锯齿贴纸。
        var t = (alpha - 0.42f) / 0.16f;
        if (t <= 0f) return 0f;
        if (t >= 1f) return 1f;
        return t * t * (3f - 2f * t);
    }

    /// <summary>BGRA（小端字节序 B,G,R,A）→ BT.709 limited-range YUV。</summary>
    private static void BgraToYuv(byte b, byte g, byte r, out byte y, out byte u, out byte v)
    {
        y = (byte)(((47 * r + 157 * g + 16 * b + 128) >> 8) + 16);
        u = (byte)(((-26 * r - 87 * g + 112 * b + 128) >> 8) + 128);
        v = (byte)(((112 * r - 102 * g - 10 * b + 128) >> 8) + 128);
    }

    private void EnsureFullBuffer(int w, int h)
    {
        if (_fullNv12 != IntPtr.Zero && _fullW == w && _fullH == h) return;
        if (_fullNv12 != IntPtr.Zero) Marshal.FreeHGlobal(_fullNv12);
        _fullNv12 = Marshal.AllocHGlobal((int)((long)w * h * 3 / 2));
        _fullW = w;
        _fullH = h;
    }

    public void Dispose()
    {
        if (_disposed) return;
        _disposed = true;
        _session.Dispose();
        _toSmallBgra.Dispose();
        _toFullNv12.Dispose();
        _smallBgToNv12.Dispose();
        if (_smallBgra != IntPtr.Zero) Marshal.FreeHGlobal(_smallBgra);
        if (_smallBlurBgra != IntPtr.Zero) Marshal.FreeHGlobal(_smallBlurBgra);
        if (_smallBgNv12 != IntPtr.Zero) Marshal.FreeHGlobal(_smallBgNv12);
        if (_fullNv12 != IntPtr.Zero) Marshal.FreeHGlobal(_fullNv12);
        _smallBgra = _smallBlurBgra = _smallBgNv12 = _fullNv12 = IntPtr.Zero;
    }
}
