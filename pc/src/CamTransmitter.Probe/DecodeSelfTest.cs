using CamTransmitter.Core;
using CamTransmitter.Decode;

namespace CamTransmitter.Probe;

/// <summary>
/// <c>ctprobe decode</c>：连上手机，把真流解出来，报数字、并可选导出一帧原始 BGRA。
///
/// 存在的理由和协议探针一样 —— **把「解码对不对」和「WPF 显示对不对」分开验**。
/// 这里绿了，界面还是黑的话，问题一定在渲染那一侧，不用两头猜。
/// 导出原始帧是为了让「解出来的是画面而不是花屏」这件事可以被眼睛确认，
/// 而不是靠「没有异常」推断。
/// </summary>
internal static class DecodeSelfTest
{
    public static int Run(string[] args)
    {
        var target = "127.0.0.1:27183";
        var seconds = 6.0;
        string? rawPath = null;
        string? ffmpegPath = null;

        for (var i = 0; i < args.Length; i++)
        {
            switch (args[i])
            {
                case "--seconds" when i + 1 < args.Length: seconds = double.Parse(args[++i]); break;
                case "--raw" when i + 1 < args.Length: rawPath = args[++i]; break;
                case "--ffmpeg" when i + 1 < args.Length: ffmpegPath = args[++i]; break;
                default:
                    if (!args[i].StartsWith("--")) target = args[i];
                    break;
            }
        }

        var colon = target.LastIndexOf(':');
        var host = colon > 0 ? target[..colon] : "127.0.0.1";
        var port = colon > 0 ? int.Parse(target[(colon + 1)..]) : 27183;

        using var decoder = new FFmpegDecoder();
        using var converter = new PixelConverter();
        using var receiver = new TcpReceiver();

        var frames = 0;
        var packets = 0;
        var configureCount = 0;
        var codecChain = new List<VideoCodec>();
        long? firstPts = null;
        long? lastPts = null;
        DecodedFrame? last = null;
        byte[]? lastBgra = null;
        var lastStride = 0;
        var mismatchedStride = 0;

        receiver.FrameReceived += pkt =>
        {
            if (pkt.Type == PacketType.Config)
            {
                // 每收到配置包就重建解码器。HDR 开关会让编码格式在 H.264 ↔ HEVC 之间跳，
                // 不重建就是拿旧解码器啃新码流 —— 症状是黑屏，而手机日志一切正常。
                var codec = pkt.IsHevc ? VideoCodec.Hevc : VideoCodec.H264;
                if (codecChain.Count == 0 || codecChain[^1] != codec) codecChain.Add(codec);
                decoder.Configure(codec, pkt.Payload);
                configureCount++;
                return;
            }

            packets++;
            decoder.Decode(pkt.Payload, pkt.PtsUs, frame =>
            {
                frames++;
                firstPts ??= frame.PtsUs;
                lastPts = frame.PtsUs;
                last = frame;

                if (rawPath is null) return;

                // **必须在这里就转走。** frame 只在回调期间有效，出了这个 lambda
                // 底下的 AVFrame 就被下一帧覆盖了 —— 这正是接口设计成这样的原因。
                var stride = frame.Width * 4;
                if (lastBgra is null || lastBgra.Length != stride * frame.Height)
                {
                    lastBgra = new byte[stride * frame.Height];
                }

                unsafe
                {
                    fixed (byte* dst = lastBgra)
                    {
                        converter.Convert(frame, PixelFormat.Bgra, (nint)dst, stride);
                    }
                }

                lastStride = stride;
            });
        };

        receiver.Disconnected += reason => Console.WriteLine($"!! 断开：{reason}");

        try
        {
            receiver.Connect(host, port, TimeSpan.FromSeconds(5));
        }
        catch (Exception e)
        {
            Console.Error.WriteLine($"连接失败：{e.Message}");
            return 1;
        }

        Thread.Sleep(TimeSpan.FromSeconds(seconds));
        receiver.Dispose();

        Console.WriteLine();
        Console.WriteLine("== 解码统计 ==");
        Console.WriteLine($"  配置包 × {configureCount}（解码器重建 {configureCount} 次）");
        Console.WriteLine($"  视频包 × {packets}  →  解出帧 × {frames}");

        if (codecChain.Count > 0)
        {
            Console.WriteLine($"  编码格式链：{string.Join(" → ", codecChain)}");
        }

        if (last is not null)
        {
            Console.WriteLine($"  最后一帧：{last.Width}×{last.Height} {last.Format} " +
                              $"{(last.IsTenBit ? "10-bit" : "8-bit")} {last.Planes.Count} 个平面");
            foreach (var (plane, index) in last.Planes.Select((p, i) => (p, i)))
            {
                Console.WriteLine($"    平面{index}：跨距 {plane.Stride} 行数 {plane.Rows}");
            }
        }

        Console.WriteLine();
        Console.WriteLine("== 判读 ==");
        var problems = new List<string>();

        if (configureCount == 0) problems.Add("一个配置包都没收到 —— 解码器从没被初始化");
        if (frames == 0) problems.Add("一帧都没解出来 —— 码流、CSD 或解码器有一处不对");

        if (firstPts is not null && lastPts is not null && lastPts > firstPts)
        {
            var span = (lastPts.Value - firstPts.Value) / 1e6;
            Console.WriteLine($"  pts 跨度 {span:0.00} 秒，实际解码 {frames / span:0.0} fps");
        }

        if (last is not null && lastStride > 0 && last.Planes[0].Stride != last.Width)
        {
            mismatchedStride++;
        }

        foreach (var p in problems) Console.WriteLine($"  ✗ {p}");

        if (problems.Count == 0)
        {
            Console.WriteLine($"  ✓ 解码正常：{frames} 帧，最后一帧 {last!.Width}×{last.Height} {last.Format}");
        }

        if (rawPath is not null && lastBgra is not null && last is not null)
        {
            File.WriteAllBytes(rawPath, lastBgra);
            Console.WriteLine($"  已导出最后一帧原始 BGRA：{rawPath}（{last.Width}×{last.Height}）");
            Console.WriteLine($"  转成能看的样子：");
            Console.WriteLine($"    \"{ffmpegPath ?? "ffmpeg"}\" -f rawvideo -pix_fmt bgra -s {last.Width}x{last.Height} " +
                              $"-i \"{rawPath}\" -frames:v 1 -y frame.png");
        }

        return problems.Count == 0 ? 0 : 1;
    }
}
