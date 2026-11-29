using System.Diagnostics;
using System.Text;
using CamTransmitter.Core;

// Windows 控制台默认是 GBK（936），中文和 ✓/✗ 会变成乱码或 '?'。
// 和 Android 侧 ctxtest.py 显式 reconfigure 成 UTF-8 是同一件事。
Console.OutputEncoding = Encoding.UTF8;

// 子命令：协议探针是默认行为，adb 隧道自检走 `ctprobe adb`，解码自检走 `ctprobe decode`
if (args.Length > 0 && args[0] == "adb")
{
    return await CamTransmitter.Probe.AdbSelfTest.RunAsync(args[1..]);
}

if (args.Length > 0 && args[0] == "decode")
{
    return CamTransmitter.Probe.DecodeSelfTest.Run(args[1..]);
}

// 旋转自检：NV12 逐像素断言 + 和预览那侧矩阵对账 + 计时。见 RotateSelfTest 的类注释。
if (args.Length > 0 && args[0] == "rotate")
{
    return CamTransmitter.Probe.RotateSelfTest.Run(args[1..]);
}

// 共享内存契约自检：自己写、让虚拟摄像头 DLL 自己读回来比对。见 VcamSelfTest 的类注释。
if (args.Length > 0 && args[0] == "vcam")
{
    return CamTransmitter.Probe.VcamSelfTest.Run(args[1..]);
}

// 协议层的命令行探针。和 tools/dev/ctxtest.py 是同一件事的 C# 版 ——
// 存在的理由是把「协议搬的字节对不对」和「解码/界面」分开验：
// 这里绿了，后面 WPF 出问题就一定不在协议层。
//
//   dotnet run --project pc/src/CamTransmitter.Probe -- 127.0.0.1:27183 --seconds 5
//   dotnet run --project pc/src/CamTransmitter.Probe -- 127.0.0.1:27183 --set fps=60 --dump out.h265

var target = "127.0.0.1:27183";
double seconds = 5;
string? dumpPath = null;
var sets = new List<string>();

for (var i = 0; i < args.Length; i++)
{
    switch (args[i])
    {
        case "--seconds" when i + 1 < args.Length:
            seconds = double.Parse(args[++i]);
            break;
        case "--dump" when i + 1 < args.Length:
            dumpPath = args[++i];
            break;
        case "--set" when i + 1 < args.Length:
            sets.Add(args[++i]);
            break;
        default:
            if (!args[i].StartsWith("--")) target = args[i];
            break;
    }
}

var colon = target.LastIndexOf(':');
var host = colon > 0 ? target[..colon] : "127.0.0.1";
var port = colon > 0 ? int.Parse(target[(colon + 1)..]) : 27183;

using var receiver = new TcpReceiver();

var counts = new Dictionary<PacketType, int>();
var keyFrames = 0;
var videoBytes = 0L;
long? firstPts = null;
long? lastPts = null;
var sawConfig = false;
bool? firstVideoOk = null;
var configCodecs = new List<VideoCodec>();
var states = new List<StateEvent>();
var problems = new List<string>();
FileStream? dump = dumpPath is null ? null : File.Create(dumpPath);

receiver.HandshakeReceived += hs =>
{
    Console.WriteLine($"== 握手成功 ==  设备={hs.DeviceName}  Android {hs.AndroidSdk}  codec={hs.CodecLabel}");
    if (hs.Caps is { } caps)
    {
        Console.WriteLine(
            $"   能力：{caps.Sizes.Count} 种尺寸，{caps.FpsRanges.Count} 个帧率区间，" +
            $"变焦 {caps.Zoom.Min:0.0}–{caps.Zoom.Max:0.0}，" +
            $"镜头 [{string.Join(", ", caps.Lenses.Select(l => $"{l.Id}={l.Detail}"))}]，" +
            $"HDR={caps.Hdr}");

        // 没有镜头名单是**能锁镜头**这件事的反面信号，值得单独说一句：
        // 单摄机型会走变焦近似，行为不一样。
        if (caps.Lenses.Count == 0) Console.WriteLine("   （这颗相机没有物理镜头 —— 只能靠变焦近似换镜头）");
    }

    if (hs.Current is { } cur)
    {
        Console.WriteLine(
            $"   当前：{cur.Width}x{cur.Height}@{cur.Fps} {cur.Bitrate / 1000}kbps " +
            $"hdr={cur.Hdr} 防抖={cur.Stabilization}");
    }
};

receiver.ControlReceived += evt =>
{
    switch (evt)
    {
        case ControlEvent.State s:
            states.Add(s.Value);
            Console.WriteLine(
                $"  [状态] seq={s.Value.Seq?.ToString() ?? "null"} " +
                $"{(s.Value.Ok ? "ok" : $"REJECT({s.Value.Reason})")} " +
                $"{s.Value.Settings.Width}x{s.Value.Settings.Height}@{s.Value.Settings.Fps} " +
                $"{s.Value.Settings.Bitrate / 1000}kbps " +
                $"zoom={s.Value.Settings.ZoomLabel} stabilized={s.Value.Settings.Stabilization} " +
                $"{(s.Value.Settings.Hdr ? "HDR" : "SDR")}");
            break;

        case ControlEvent.Caps c:
            Console.WriteLine($"  [能力] 已更新：{c.Value.Sizes.Count} 种尺寸");
            break;

        case ControlEvent.Error e:
            Console.WriteLine($"  [错误] seq={e.Seq} {e.Code}: {e.Msg}");
            break;

        case ControlEvent.Unknown u:
            Console.WriteLine($"  [未知事件] {u.Name} —— PC 端还没跟上手机的新事件");
            break;
    }
};

receiver.FrameReceived += pkt =>
{
    counts[pkt.Type] = counts.GetValueOrDefault(pkt.Type) + 1;

    if (pkt.Type == PacketType.Config)
    {
        sawConfig = true;
        var codec = pkt.IsHevc ? VideoCodec.Hevc : VideoCodec.H264;
        if (configCodecs.Count == 0 || configCodecs[^1] != codec) configCodecs.Add(codec);
        dump?.Write(pkt.Payload);
    }
    else
    {
        // 协议不变式：PC 端在收到配置包之前不该看到任何视频帧
        firstVideoOk ??= sawConfig && pkt.IsKeyFrame;
        if (pkt.IsKeyFrame) keyFrames++;
        videoBytes += pkt.Payload.Length;
        firstPts ??= pkt.PtsUs;
        lastPts = pkt.PtsUs;
        dump?.Write(pkt.Payload);
    }
};

receiver.Disconnected += reason => Console.WriteLine($"!! 断开：{reason}");

var sw = Stopwatch.StartNew();
try
{
    receiver.Connect(host, port, TimeSpan.FromSeconds(5));
}
catch (Exception e)
{
    Console.Error.WriteLine($"连接失败：{e.Message}");
    return 1;
}

foreach (var pair in sets)
{
    var kv = pair.Split('=', 2);
    if (kv.Length != 2)
    {
        Console.Error.WriteLine($"--set 要写成 key=value，收到：{pair}");
        return 1;
    }

    Console.WriteLine($"→ set {kv[0]}={kv[1]}");
    receiver.SendSet(BuildPatch(kv[0], kv[1]));
}

// 控制命令在收流开始之后发，这样能同时验「改动不断流」
Thread.Sleep(TimeSpan.FromSeconds(seconds));
receiver.Dispose();
dump?.Dispose();
sw.Stop();

Console.WriteLine();
Console.WriteLine("== 统计 ==");
foreach (var (type, n) in counts.OrderBy(k => k.Key))
{
    Console.WriteLine($"  {type,-8} × {n}");
}

if (firstPts is not null && lastPts is not null)
{
    Console.WriteLine($"  pts 跨度 {(lastPts - firstPts) / 1e6:0.00} 秒，视频 {videoBytes} 字节");
}

Console.WriteLine();
Console.WriteLine("== 判读 ==");
if (configCodecs.Count > 0)
{
    Console.WriteLine($"  配置包上的编码格式：{string.Join(" → ", configCodecs)}");
}

if (states.Count > 0)
{
    foreach (var s in states)
    {
        if (!s.Ok) Console.WriteLine($"  ⚠ 手机拒绝了 seq={s.Seq} 的改动：{s.Reason}");
    }
}

if (counts.GetValueOrDefault(PacketType.Video) == 0) problems.Add("一个视频包都没收到 —— 手机端可能没在推流");
if (counts.GetValueOrDefault(PacketType.Config) == 0) problems.Add("没收到配置包（type=1）—— PC 端无从初始化解码器");
if (firstVideoOk == false) problems.Add("第一个视频包不是「配置包之后的关键帧」—— 违反协议不变式");
if (sets.Count > 0 && states.Count == 0) problems.Add("发了 set 但一条 evt:state 都没回来 —— 控制通道没接上");

foreach (var p in problems)
{
    Console.WriteLine($"  ✗ {p}");
}

if (problems.Count == 0)
{
    Console.WriteLine($"  ✓ 协议正常：{counts.GetValueOrDefault(PacketType.Video)} 个视频包，其中 {keyFrames} 个关键帧");
    if (firstVideoOk == true) Console.WriteLine("  ✓ 首个视频包前面有配置包且是关键帧 —— 协议不变式成立");
}

return problems.Count == 0 ? 0 : 1;

static SettingsPatch BuildPatch(string key, string raw)
{
    var patch = new SettingsPatch();
    return key switch
    {
        "cameraId" => patch.Set(key, raw),
        "physicalId" => raw.Length == 0 ? patch.ClearPhysicalId() : patch.Set(key, raw),
        "width" or "height" or "fps" or "bitrate"
            or "stabilization" or "afMode" or "exposureCompensation" => patch.Set(key, int.Parse(raw)),
        "zoom" => patch.Set(key, float.Parse(raw)),
        "hdr" or "mattingEnabled" => patch.Set(key, bool.Parse(raw)),
        "mattingBackground" => patch.Set(key, raw),
        _ => throw new ArgumentException($"不认识的设置项：{key}"),
    };
}
