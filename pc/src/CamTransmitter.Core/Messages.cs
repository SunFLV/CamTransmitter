using System.Text.Json;
using System.Text.Json.Nodes;

namespace CamTransmitter.Core;

/// <summary>
/// 一路流的完整设置。字段与 <c>docs/protocol.md</c> §3.1 一一对应。
///
/// 从 <c>evt:state</c> 解出来的永远是**真实生效值** —— 被设备钳制过的（要 24fps 而设备只有 25）
/// 在这里就是 25。界面只渲染它，从不乐观更新，双向同步由此结构性成立。
/// </summary>
public sealed record StreamSettings(
    string CameraId,
    string? PhysicalId,
    int Width,
    int Height,
    int Fps,
    int Bitrate,
    float Zoom,
    int Stabilization,
    int AfMode,
    int ExposureCompensation,
    bool Hdr,
    bool MattingEnabled = false,
    string MattingBackground = "blur")
{
    /// <summary>
    /// 手机端抠像的背景模式字符串。PC 端**只读**它来显示状态；
    /// 真要改手机端抠像去手机面板改，或从 PC 的设置补丁发 <c>mattingEnabled</c> / <c>mattingBackground</c>。
    /// </summary>
    public string MattingBackgroundWire => string.IsNullOrEmpty(MattingBackground) ? "blur" : MattingBackground;

    /// <summary>变焦显示成 <c>1.0×</c>。</summary>
    public string ZoomLabel => $"{Zoom:0.0}×";

    internal static StreamSettings? TryParse(JsonElement e)
    {
        if (e.ValueKind != JsonValueKind.Object) return null;

        // cameraId 是必填：缺了它整份设置没法用（拿哪颗相机都不知道）。
        // 其余字段给保守默认值 —— 一份「大致对」的面板好过整个界面拿不到初值。
        var cameraId = e.TryGetProperty("cameraId", out var c) && c.ValueKind == JsonValueKind.String
            ? c.GetString()!
            : null;
        if (cameraId is null) return null;

        string? physicalId = null;
        if (e.TryGetProperty("physicalId", out var p) && p.ValueKind == JsonValueKind.String)
        {
            physicalId = p.GetString();
        }

        return new StreamSettings(
            CameraId: cameraId,
            PhysicalId: physicalId,
            Width: GetInt(e, "width"),
            Height: GetInt(e, "height"),
            Fps: GetInt(e, "fps"),
            Bitrate: GetInt(e, "bitrate"),
            Zoom: GetFloat(e, "zoom"),
            Stabilization: GetInt(e, "stabilization", -1),
            AfMode: GetInt(e, "afMode", -1),
            ExposureCompensation: GetInt(e, "exposureCompensation"),
            Hdr: e.TryGetProperty("hdr", out var h) && h.ValueKind == JsonValueKind.True,
            MattingEnabled: e.TryGetProperty("mattingEnabled", out var me) && me.ValueKind == JsonValueKind.True,
            MattingBackground: e.TryGetProperty("mattingBackground", out var mb) && mb.ValueKind == JsonValueKind.String
                ? mb.GetString()!
                : "blur");
    }

    private static int GetInt(JsonElement e, string name, int fallback = 0) =>
        e.TryGetProperty(name, out var v) && v.ValueKind == JsonValueKind.Number ? v.GetInt32() : fallback;

    private static float GetFloat(JsonElement e, string name) =>
        e.TryGetProperty(name, out var v) && v.ValueKind == JsonValueKind.Number ? v.GetSingle() : 0f;
}

/// <summary>A camera-declared frame size. Deliberately not <see cref="System.Drawing.Size"/>.</summary>
public readonly record struct FrameSize(int W, int H);

/// <summary>帧率区间。设备声明的，不是我们编的。</summary>
public readonly record struct FpsRange(int Lower, int Upper);

/// <summary>变焦范围。<c>ViaZoomRatio=false</c> 表示只能靠数字裁切，PC 端可以据此降级显示。</summary>
public readonly record struct ZoomRange(double Min, double Max, bool ViaZoomRatio);

/// <summary>曝光补偿范围。单位是 EV，但命令里传的是**档位索引**。</summary>
public readonly record struct ExposureRange(int Min, int Max, double StepEv);

/// <summary>
/// 一颗物理镜头。<see cref="Label"/> 和 <see cref="ZoomVsMain"/> 都是**手机算好报上来的** ——
/// 要用焦距和传感器尺寸才推得出来，PC 端手上没有这些原始数据。
/// </summary>
public sealed record LensInfo(
    string Id,
    string Label,
    string Display,
    double? FocalMm,
    double? Focal35mm,
    double? ZoomVsMain)
{
    /// <summary>拼进日志的一行，比如 <c>超广角 0.8×（17.8mm）</c>。</summary>
    public string Detail => Focal35mm is { } f ? $"{Display}（{f:0.#}mm）" : Display;
}

/// <summary>相机能力表。PC 端**只能**拿这里列出的值去填下拉框 —— 见 <c>docs/protocol.md</c> §3.2。</summary>
public sealed record CameraCapabilities(
    string CameraId,
    IReadOnlyList<FrameSize> Sizes,
    IReadOnlyList<FpsRange> FpsRanges,
    ZoomRange Zoom,
    IReadOnlyList<int> StabilizationModes,
    IReadOnlyList<int> AfModes,
    ExposureRange Exposure,
    IReadOnlyList<LensInfo> Lenses,
    bool Hdr,
    IReadOnlyList<long> DynamicRangeProfiles)
{
    /// <summary>能锁哪些物理镜头。空集 = 只能靠变焦近似。</summary>
    public IReadOnlyList<string> PhysicalIds => [.. Lenses.Select(l => l.Id)];

    internal static CameraCapabilities? TryParse(JsonElement e)
    {
        if (e.ValueKind != JsonValueKind.Object) return null;

        var cameraId = e.TryGetProperty("cameraId", out var c) && c.ValueKind == JsonValueKind.String
            ? c.GetString()!
            : null;
        if (cameraId is null) return null;

        var sizes = new List<FrameSize>();
        if (e.TryGetProperty("sizes", out var sz) && sz.ValueKind == JsonValueKind.Array)
        {
            foreach (var s in sz.EnumerateArray())
            {
                sizes.Add(new FrameSize(
                    s.TryGetProperty("w", out var w) ? w.GetInt32() : 0,
                    s.TryGetProperty("h", out var h) ? h.GetInt32() : 0));
            }
        }

        var fpsRanges = new List<FpsRange>();
        if (e.TryGetProperty("fpsRanges", out var fr) && fr.ValueKind == JsonValueKind.Array)
        {
            foreach (var f in fr.EnumerateArray())
            {
                fpsRanges.Add(new FpsRange(
                    f.TryGetProperty("lower", out var lo) ? lo.GetInt32() : 0,
                    f.TryGetProperty("upper", out var hi) ? hi.GetInt32() : 0));
            }
        }

        var zoom = new ZoomRange(1, 1, false);
        if (e.TryGetProperty("zoom", out var z) && z.ValueKind == JsonValueKind.Object)
        {
            zoom = new ZoomRange(
                z.TryGetProperty("min", out var zmin) ? zmin.GetDouble() : 1,
                z.TryGetProperty("max", out var zmax) ? zmax.GetDouble() : 1,
                z.TryGetProperty("viaZoomRatio", out var vz) && vz.ValueKind == JsonValueKind.True);
        }

        var exposure = new ExposureRange(0, 0, 0);
        if (e.TryGetProperty("exposure", out var ex) && ex.ValueKind == JsonValueKind.Object)
        {
            exposure = new ExposureRange(
                ex.TryGetProperty("min", out var emin) ? emin.GetInt32() : 0,
                ex.TryGetProperty("max", out var emax) ? emax.GetInt32() : 0,
                ex.TryGetProperty("stepEv", out var st) ? st.GetDouble() : 0);
        }

        return new CameraCapabilities(
            CameraId: cameraId,
            Sizes: sizes,
            FpsRanges: fpsRanges,
            Zoom: zoom,
            StabilizationModes: IntArray(e, "stabilizationModes"),
            AfModes: IntArray(e, "afModes"),
            Exposure: exposure,
            Lenses: LensArray(e),
            // false 时 PC 端**不该显示 HDR 开关** —— 一个打开就自动弹回去的开关比没有开关更糟。
            // 但 true 也不代表一定能成：编码器那一半只能运行时才知道，
            // 所以「真的生效了吗」永远以 evt:state 里的 hdr 为准。
            Hdr: e.TryGetProperty("hdr", out var hdrEl) && hdrEl.ValueKind == JsonValueKind.True,
            DynamicRangeProfiles: LongArray(e, "dynamicRangeProfiles"));
    }

    private static List<LensInfo> LensArray(JsonElement e)
    {
        var list = new List<LensInfo>();
        if (!e.TryGetProperty("lenses", out var v) || v.ValueKind != JsonValueKind.Array) return list;

        foreach (var item in v.EnumerateArray())
        {
            if (item.ValueKind != JsonValueKind.Object) continue;

            var id = item.TryGetProperty("id", out var i) && i.ValueKind == JsonValueKind.String
                ? i.GetString()!
                : null;
            if (id is null) continue;

            var label = item.TryGetProperty("label", out var l) && l.ValueKind == JsonValueKind.String
                ? l.GetString()!
                : $"物理镜头 {id}";

            // display 是手机端拼好的那串（「超广角 0.8×」）。老版本手机不发这个字段，
            // 那就用 label 顶上 —— 缺一个字段不该让整个镜头列表消失。
            var display = item.TryGetProperty("display", out var d) && d.ValueKind == JsonValueKind.String
                ? d.GetString()!
                : label;

            list.Add(new LensInfo(
                Id: id,
                Label: label,
                Display: display,
                FocalMm: OptDouble(item, "focalMm"),
                Focal35mm: OptDouble(item, "focal35mm"),
                ZoomVsMain: OptDouble(item, "zoomVsMain")));
        }

        return list;
    }

    /// <summary>可空数字。JSON 的 null 也是一个合法的「没这个值」，和字段缺失一样处理。</summary>
    private static double? OptDouble(JsonElement e, string name) =>
        e.TryGetProperty(name, out var v) && v.ValueKind == JsonValueKind.Number ? v.GetDouble() : null;

    private static List<int> IntArray(JsonElement e, string name)
    {
        var list = new List<int>();
        if (e.TryGetProperty(name, out var v) && v.ValueKind == JsonValueKind.Array)
        {
            foreach (var item in v.EnumerateArray())
            {
                if (item.ValueKind == JsonValueKind.Number) list.Add(item.GetInt32());
            }
        }

        return list;
    }

    private static List<long> LongArray(JsonElement e, string name)
    {
        var list = new List<long>();
        if (e.TryGetProperty(name, out var v) && v.ValueKind == JsonValueKind.Array)
        {
            foreach (var item in v.EnumerateArray())
            {
                if (item.ValueKind == JsonValueKind.Number) list.Add(item.GetInt64());
            }
        }

        return list;
    }

}

/// <summary>握手的 JSON 载荷（<c>docs/protocol.md</c> §1.2）。</summary>
public sealed record HandshakeInfo(
    string? DeviceName,
    int? AndroidSdk,
    string? CodecLabel,
    StreamSettings? Current,
    CameraCapabilities? Caps)
{
    internal static HandshakeInfo? TryParse(string json)
    {
        try
        {
            using var doc = JsonDocument.Parse(json);
            var root = doc.RootElement;
            return new HandshakeInfo(
                DeviceName: root.TryGetProperty("deviceName", out var d) ? d.GetString() : null,
                AndroidSdk: root.TryGetProperty("androidSdk", out var a) && a.ValueKind == JsonValueKind.Number
                    ? a.GetInt32()
                    : null,
                CodecLabel: root.TryGetProperty("codec", out var c) ? c.GetString() : null,
                Current: root.TryGetProperty("current", out var cur) ? StreamSettings.TryParse(cur) : null,
                Caps: root.TryGetProperty("caps", out var caps) ? CameraCapabilities.TryParse(caps) : null);
        }
        catch (JsonException)
        {
            return null;
        }
    }
}

/// <summary>唯一的状态广播 <c>evt:state</c>（<c>docs/protocol.md</c> §3.2）。</summary>
public sealed record StateEvent(
    long? Seq,
    bool Ok,
    string? Reason,
    bool Running,
    StreamSettings Settings);

/// <summary>一条控制事件，按 <c>evt</c> 分派后落到具体类型。</summary>
public abstract record ControlEvent
{
    public sealed record State(StateEvent Value) : ControlEvent;

    public sealed record Caps(CameraCapabilities Value) : ControlEvent;

    public sealed record Error(long? Seq, string? Code, string? Msg) : ControlEvent;

    /// <summary>认不出来的 <c>evt</c>。**不静默** —— 手机加了新事件而 PC 还没跟上，得看得见。</summary>
    public sealed record Unknown(string Name) : ControlEvent;

    internal static ControlEvent? TryParse(string json)
    {
        try
        {
            using var doc = JsonDocument.Parse(json);
            var root = doc.RootElement;
            if (!root.TryGetProperty("evt", out var evtEl) || evtEl.ValueKind != JsonValueKind.String)
            {
                return null;
            }

            switch (evtEl.GetString())
            {
                case "state":
                    var settings = root.TryGetProperty("settings", out var s)
                        ? StreamSettings.TryParse(s)
                        : null;
                    // 没有 settings 的 state 是坏的：设置是这条消息的全部内容。
                    if (settings is null) return null;

                    return new State(new StateEvent(
                        Seq: root.TryGetProperty("seq", out var q) && q.ValueKind == JsonValueKind.Number
                            ? q.GetInt64()
                            : null,
                        Ok: root.TryGetProperty("ok", out var ok) && ok.ValueKind == JsonValueKind.True,
                        Reason: root.TryGetProperty("reason", out var r) && r.ValueKind == JsonValueKind.String
                            ? r.GetString()
                            : null,
                        Running: root.TryGetProperty("running", out var run) && run.ValueKind == JsonValueKind.True,
                        Settings: settings));

                case "caps":
                    var caps = root.TryGetProperty("caps", out var ce)
                        ? CameraCapabilities.TryParse(ce)
                        : null;
                    return caps is null ? null : new Caps(caps);

                case "error":
                    return new Error(
                        Seq: root.TryGetProperty("seq", out var es) && es.ValueKind == JsonValueKind.Number
                            ? es.GetInt64()
                            : null,
                        Code: root.TryGetProperty("code", out var ec) ? ec.GetString() : null,
                        Msg: root.TryGetProperty("msg", out var em) ? em.GetString() : null);

                default:
                    return new Unknown(evtEl.GetString()!);
            }
        }
        catch (JsonException)
        {
            return null;
        }
    }
}

/// <summary>
/// <c>set</c> 命令的补丁。
///
/// 做成「一堆键值」而不是一堆可空属性，是因为协议里补丁的语义就是「只带要改的字段」，
/// 而 <c>physicalId</c> 的 <c>null</c> 和「没给」含义不同（前者要回逻辑摄像头）。
/// 可空属性分不开这两者，<see cref="JsonNode"/> 里「键在不在」天然分得开。
/// </summary>
public sealed class SettingsPatch
{
    private readonly JsonObject _values = new();

    /// <summary>泛用写入。值按 JSON 能表达的类型给（int / float / string / bool / null）。</summary>
    public SettingsPatch Set(string key, object? value)
    {
        _values[key] = value switch
        {
            null => null,
            bool b => JsonValue.Create(b),
            int i => JsonValue.Create(i),
            long l => JsonValue.Create(l),
            float f => JsonValue.Create(f),
            double d => JsonValue.Create(d),
            string s => JsonValue.Create(s),
            _ => throw new ArgumentException($"补丁值类型不支持：{value.GetType()}", nameof(value)),
        };
        return this;
    }

    /// <summary>回逻辑摄像头（<c>physicalId: null</c>，和「不改这一项」不同）。</summary>
    public SettingsPatch ClearPhysicalId() => Set("physicalId", null);

    public bool IsEmpty => _values.Count == 0;

    internal string ToJson() => _values.ToJsonString();
}
