using System.Diagnostics;
using System.Text;

namespace CamTransmitter.Adb;

/// <summary>adb devices 里的一行。</summary>
public sealed record AdbDevice(string Serial, string State, string? Model)
{
    /// <summary><c>device</c> 才可用；<c>offline</c> / <c>unauthorized</c> 都不行。</summary>
    public bool IsUsable => State == "device";

    public override string ToString() => Model is null ? $"{Serial} ({State})" : $"{Model} ({State})";
}

/// <summary><c>adb forward --list</c> 里的一条转发规则。</summary>
public sealed record AdbForward(string Serial, int LocalPort, int RemotePort);

/// <summary>adb 调用的结果。</summary>
public sealed record AdbResult(int ExitCode, string StdOut, string StdErr)
{
    public bool Ok => ExitCode == 0;

    public string Output => StdOut.Trim();

    /// <summary>失败时把两路输出拼起来当原因，成功时给空串。</summary>
    public string Error => Ok ? "" : (StdErr.Trim() is { Length: > 0 } e ? e : StdOut.Trim());
}

/// <summary>
/// <c>adb.exe</c> 的薄封装。
///
/// **所有针对设备的命令都必须带 `-s &lt;serial&gt;`。** 这条不是洁癖：
/// 开发机上常年挂着一个 `offline` 的模拟器，不带 `-s` 的 adb 会直接
/// "more than one device/emulator" 失败 —— 而失败信息看起来像「手机没连上」，
/// 排查方向整个跑偏。
/// </summary>
public sealed class AdbClient
{
    /// <summary>adb 可执行文件的绝对路径。</summary>
    public string Path { get; }

    private AdbClient(string path) => Path = path;

    /// <summary>
    /// 找一个可用的 adb。
    ///
    /// 顺序：显式给的 → PATH 里已有的 → <c>ANDROID_HOME</c>/<c>ANDROID_SDK_ROOT</c> → 我们自己的下载目录。
    /// **刻意不做自动下载** —— 那是引导向导第 1 步的事，要不要下得用户说了算
    /// （见计划的「风险 3」：Google 的预编译二进制不许二次分发，所以只能运行时下）。
    /// </summary>
    public static AdbClient? Locate(string? explicitPath = null)
    {
        if (!string.IsNullOrWhiteSpace(explicitPath) && File.Exists(explicitPath))
        {
            return new AdbClient(explicitPath);
        }

        // PATH 排第一，但**不能只靠它**：装了 Android SDK 的机器上 PATH 里有没有
        // platform-tools 取决于用户装 SDK 时勾没勾；而我们是靠这个吃饭的，
        // 找不到 adb 就整个功能不可用。SDK 根目录那两个环境变量是标准位置，顺手看一眼。
        var onPath = FindOnPath("adb.exe");
        if (onPath is not null) return new AdbClient(onPath);

        foreach (var root in new[] { "ANDROID_HOME", "ANDROID_SDK_ROOT" })
        {
            var sdk = ReadEnvVar(root);
            if (string.IsNullOrWhiteSpace(sdk)) continue;

            var candidate = System.IO.Path.Combine(sdk.Trim(), "platform-tools", "adb.exe");
            if (File.Exists(candidate)) return new AdbClient(candidate);
        }

        // Android Studio 的默认安装位置。用 Studio 的人不一定设过那两个变量。
        foreach (var candidate in WellKnownLocations())
        {
            if (File.Exists(candidate)) return new AdbClient(candidate);
        }

        var local = System.IO.Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
            "CamTransmitter", "platform-tools", "adb.exe");
        if (File.Exists(local)) return new AdbClient(local);

        return null;
    }

    /// <summary>
    /// 读一个 SDK 环境变量，**进程里没有就去注册表里找**。
    ///
    /// 这不是多此一举。进程的环境块是**启动那一刻的快照**：用户在系统设置里
    /// 加好 `ANDROID_HOME` 之后，已经跑起来的资源管理器不会自动更新，
    /// 从它双击起来的我们就拿到一份空的 —— 而「设了变量但还没重启」太常见了。
    /// <c>EnvironmentVariableTarget.User/Machine</c> 直接读注册表，绕开这份快照。
    ///
    /// 用它而不是 <c>Microsoft.Win32.Registry</c>：BCL 自带，不用为这一件事
    /// 给一个刻意保持零依赖的工程加包。
    /// </summary>
    private static string? ReadEnvVar(string name)
    {
        var value = Environment.GetEnvironmentVariable(name);
        if (!string.IsNullOrWhiteSpace(value)) return value;

        if (!OperatingSystem.IsWindows()) return null;

        foreach (var target in new[] { EnvironmentVariableTarget.User, EnvironmentVariableTarget.Machine })
        {
            try
            {
                var fromRegistry = Environment.GetEnvironmentVariable(name, target);
                if (!string.IsNullOrWhiteSpace(fromRegistry)) return fromRegistry;
            }
            catch (Exception e) when (e is System.Security.SecurityException or PlatformNotSupportedException)
            {
                // 读注册表被策略挡了。本来就是个兜底，跳过就好。
            }
        }

        return null;
    }

    private static IEnumerable<string> WellKnownLocations()
    {
        var local = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
        yield return System.IO.Path.Combine(local, "Android", "Sdk", "platform-tools", "adb.exe");
        yield return System.IO.Path.Combine(local, "Android", "Sdk", "platform-tools", "adb");
    }

    private static string? FindOnPath(string exe)
    {
        var pathVar = Environment.GetEnvironmentVariable("PATH");
        if (pathVar is null) return null;

        foreach (var dir in pathVar.Split(System.IO.Path.PathSeparator))
        {
            if (string.IsNullOrWhiteSpace(dir)) continue;
            try
            {
                var candidate = System.IO.Path.Combine(dir.Trim(), exe);
                if (File.Exists(candidate)) return candidate;
            }
            catch (ArgumentException)
            {
                // PATH 里偶尔有非法字符的条目，跳过就好
            }
        }

        return null;
    }

    // ---- 查询 ----

    public Task<AdbResult> VersionAsync(CancellationToken ct = default)
        => RunAsync(["version"], ct);

    /// <summary>列出所有设备。<c>-l</c> 是为了拿到 model，好在界面上显示人认得出的名字。</summary>
    public async Task<IReadOnlyList<AdbDevice>> DevicesAsync(CancellationToken ct = default)
    {
        var result = await RunAsync(["devices", "-l"], ct).ConfigureAwait(false);
        return result.Ok ? ParseDevices(result.StdOut) : [];
    }

    /// <summary>
    /// 把 <c>adb devices -l</c> 的整段输出解析成设备列表。
    ///
    /// 从 <see cref="DevicesAsync"/> 里单独拎出来是为了能**离线断言**：序列号带空格那种行
    /// 得把无线调试折腾成「mDNS 重名」才复现，而那恰恰是最容易写错的一处
    /// （见 <see cref="ParseDeviceLine"/>）。<c>ctprobe adb</c> 直接喂几行 canned 文本进来。
    /// </summary>
    public static IReadOnlyList<AdbDevice> ParseDevices(string stdout)
    {
        var parsed = new List<(AdbDevice Device, string? Identity, bool ViaMdns)>();
        foreach (var raw in stdout.Split('\n'))
        {
            var one = ParseDeviceLine(raw);
            if (one is not null) parsed.Add(one.Value);
        }

        // 同一台手机可以有**两条 transport**：无线调试开着 mDNS 自动发现时，它会同时以
        // `192.168.1.88:33813` 和 `adb-xxxx._adb-tls-connect._tcp` 出现。实测（MIX Flip）两者
        // `getprop ro.serialno` 相同，是同一台机器。
        //
        // 不去重的话不只是列表里多一行 —— **单台手机也会被算成「有 2 台可用」**，
        // Pick 于是拒绝自动挑，整个客户端直接卡在 Ambiguous 上，明明只插了一台。
        //
        // 规则：丢掉 mDNS 形式的那些，且只在**同一个 product/model/device 已经有非 mDNS 条目**时丢。
        // 代价：两台一模一样的手机、其中一台只通过 mDNS 连上时会被合并掉。
        // 这个取舍认了 —— adb devices -l 里没有哪个信号能区分「同型号的两台」和「同一台的两条通道」。
        var identified = parsed
            .Where(p => !p.ViaMdns && p.Identity is not null)
            .Select(p => p.Identity!)
            .ToHashSet(StringComparer.Ordinal);

        return parsed
            .Where(p => !p.ViaMdns || p.Identity is null || !identified.Contains(p.Identity))
            .Select(p => p.Device)
            .ToList();
    }

    /// <summary>
    /// <c>adb devices</c> 的状态列可能出现哪些值。
    ///
    /// **必须是白名单，不能改成「第二个 token 就是状态」** —— 理由见
    /// <see cref="ParseDeviceLine"/>：序列号自己可以带空格。
    /// </summary>
    private static readonly HashSet<string> KnownStates = new(StringComparer.Ordinal)
    {
        "device", "offline", "unauthorized", "bootloader", "recovery",
        "rescue", "sideload", "host", "authorizing", "connecting", "unknown",
    };

    /// <summary>
    /// 解析 <c>adb devices -l</c> 的一行。空行 / 表头 / 字段不够返回 null。
    ///
    /// ⚠️ **序列号里可以有空格**，所以「第一个 token 是序列号、第二个是状态」这个直觉是错的。
    /// mDNS 自动发现的设备在重名（同一实例名被广播两次）时，adb 会给服务实例名加一个
    /// <c> (2)</c> 后缀，整行于是变成：
    /// <code>
    /// adb-d049f3a7-b84bLJ (2)._adb-tls-connect._tcp device product:ruyi model:2405CPX3DC …
    /// </code>
    /// 按空格切开后 <c>parts[1]</c> 是 <c>(2)._adb-tls-connect._tcp</c>，**不是任何合法状态**。
    /// 后果是整条链路静默失效：<see cref="AdbDevice.IsUsable"/> 要求状态正好是 <c>device</c>，
    /// 于是这台手机在界面上永远「不可用」—— 自动挑不出它（可用设备数算成 0），
    /// 手动选它报「状态是 (2)._adb-tls-connect._tcp」，而拿截断的序列号去 <c>adb -s</c>
    /// 也只会得到 "device not found"。同一行的 mDNS 判定（<see cref="IsMdnsSerial"/>）也一起失效，
    /// 于是「同一台机的两条 transport」那种去重跟着不工作了。
    ///
    /// 所以改成：**从第二个 token 起找第一个已知状态词**，它前面那些（拼回一个空格）才是序列号。
    /// 状态不可能是第一个 token —— 那一位一定是非空的序列号。
    /// </summary>
    private static (AdbDevice Device, string? Identity, bool ViaMdns)? ParseDeviceLine(string raw)
    {
        var line = raw.Trim();
        // 跳过空行、以及 "List of devices attached" 那个表头
        if (line.Length == 0 || line.StartsWith("List of", StringComparison.Ordinal)) return null;

        // 形如：192.168.1.64:42961   device product:x model:25098PN5AC device:x transport_id:1
        var parts = line.Split((char[])[' ', '\t'], StringSplitOptions.RemoveEmptyEntries);
        if (parts.Length < 2) return null;

        var stateIndex = -1;
        for (var i = 1; i < parts.Length; i++)
        {
            if (KnownStates.Contains(parts[i]))
            {
                stateIndex = i;
                break;
            }
        }

        // 一个已知状态词都没有时退回老写法。认不出的新状态（比如
        // `no permissions (user in plugdev group…)` 那种多词的）至少不会比改之前更差 ——
        // 反正 IsUsable 本来就只认 `device`，不会因为这里猜错而多出一个「可用」的假象。
        var serial = stateIndex < 0 ? parts[0] : string.Join(' ', parts, 0, stateIndex);
        var state = stateIndex < 0 ? parts[1] : parts[stateIndex];

        string? model = null;
        string? product = null;
        string? deviceName = null;
        foreach (var p in parts)
        {
            if (p.StartsWith("model:", StringComparison.Ordinal)) model = p["model:".Length..];
            else if (p.StartsWith("product:", StringComparison.Ordinal)) product = p["product:".Length..];
            else if (p.StartsWith("device:", StringComparison.Ordinal)) deviceName = p["device:".Length..];
        }

        // 三个属性全缺时拿不出可比对的身份，宁可不去重也不要误合并
        var identity = model is null && product is null && deviceName is null
            ? null
            : $"{product}|{model}|{deviceName}";

        return (new AdbDevice(serial, state, model), identity, IsMdnsSerial(serial));
    }

    /// <summary>
    /// adb 通过 mDNS 自动发现的设备，序列号是服务实例名（<c>adb-xxxx-xxxx._adb-tls-connect._tcp</c>），
    /// **每次配对都不一样** —— 记住它没有意义，拿去 <c>adb -s</c> 也只是能用而已。
    ///
    /// 传进来的必须是**完整序列号**：重名时上面那段 <c> (2)</c> 后缀在序列号中间，
    /// 拿被切断的前半截来比对会漏判（见 <see cref="ParseDeviceLine"/>）。
    /// </summary>
    private static bool IsMdnsSerial(string serial) =>
        serial.Contains("_adb-tls-", StringComparison.Ordinal);

    /// <summary>
    /// 从列表里挑一台能用的。
    ///
    /// 优先 [preferred]（用户在下拉框里选的，或命令行指定的），否则挑**唯一**一台可用的。
    /// 有多台可用又没指定时不猜 —— 静默挑了错的那台会表现为「连上了但画面不对」。
    ///
    /// **指定了却找不到时也不退回自动挑**，直接给 null。有了下拉框之后这不是洁癖：
    /// 用户选了 A、A 恰好掉线，退回会让画面悄悄变成 B 的，而界面上还写着 A。
    /// 宁可报「选定的设备不在列表里」，让用户自己决定要不要改选。
    /// </summary>
    public static AdbDevice? Pick(IReadOnlyList<AdbDevice> devices, string? preferred = null)
    {
        if (preferred is not null)
        {
            foreach (var d in devices)
            {
                if (d.Serial == preferred) return d;
            }

            return null;
        }

        var usable = devices.Where(d => d.IsUsable).ToList();
        return usable.Count == 1 ? usable[0] : null;
    }

    // ---- 隧道 ----

    /// <summary>
    /// 建立 <c>adb forward tcp:local tcp:remote</c>。
    ///
    /// ⚠️ **是 forward，不是 reverse。** reverse 是「手机监听 → 转发到 PC」，
    /// 会让 adbd 先占住手机上的端口，App 再去 bind 就是 EADDRINUSE 启动失败（真机撞过）。
    /// 我们的 App 是服务端，所以要用 forward（PC 监听 → 转发到手机）。scrcpy 用的也是 forward。
    /// </summary>
    public Task<AdbResult> ForwardAsync(string serial, int localPort, int remotePort, CancellationToken ct = default)
        => RunAsync(["-s", serial, "forward", $"tcp:{localPort}", $"tcp:{remotePort}"], ct);

    public Task<AdbResult> RemoveForwardAsync(string serial, int localPort, CancellationToken ct = default)
        => RunAsync(["-s", serial, "forward", "--remove", $"tcp:{localPort}"], ct);

    public Task<AdbResult> RemoveAllForwardsAsync(string serial, CancellationToken ct = default)
        => RunAsync(["-s", serial, "forward", "--remove-all"], ct);

    public Task<AdbResult> ForwardListAsync(CancellationToken ct = default)
        => RunAsync(["forward", "--list"], ct);

    /// <summary>
    /// 全部转发规则，**所有设备一起**（<c>adb forward --list</c> 本身就不按设备分开）。
    ///
    /// 取代了原来的 <c>HasForwardAsync</c>：问「目标设备这条在不在」和问
    /// 「有没有别的设备占着我这个本地端口」用的是同一份数据，解析两次没有意义 ——
    /// 而后者是选设备功能必须回答的（见 <see cref="AdbTunnel"/>）。
    ///
    /// 只收 <c>tcp:</c> ↔ <c>tcp:</c> 的规则。别的形式（<c>localabstract:</c>、
    /// <c>jdwp:</c>）在「哪个设备占着 PC 上的这个 TCP 端口」这个问题上没有意义，
    /// 收进来只会让调用方多写一层判断。
    /// </summary>
    public async Task<IReadOnlyList<AdbForward>> ForwardsAsync(CancellationToken ct = default)
    {
        var result = await ForwardListAsync(ct).ConfigureAwait(false);
        if (!result.Ok) return [];

        var forwards = new List<AdbForward>();
        foreach (var raw in result.StdOut.Split('\n'))
        {
            // 形如：192.168.1.64:42961 tcp:27183 tcp:27183
            var parts = raw.Trim().Split(' ', StringSplitOptions.RemoveEmptyEntries);
            if (parts.Length != 3) continue;
            if (!TryParseTcpPort(parts[1], out var local)) continue;
            if (!TryParseTcpPort(parts[2], out var remote)) continue;

            forwards.Add(new AdbForward(parts[0], local, remote));
        }

        return forwards;
    }

    private static bool TryParseTcpPort(string spec, out int port)
    {
        port = 0;
        if (!spec.StartsWith("tcp:", StringComparison.Ordinal)) return false;
        return int.TryParse(spec["tcp:".Length..], out port);
    }

    // ---- 连接 ----

    /// <summary>
    /// <c>adb connect &lt;主机&gt;:&lt;端口&gt;</c>：无线调试这条路。手机「无线调试」界面上
    /// 显示的那个地址就是它的参数（形如 <c>192.168.1.88:44597</c>）。
    ///
    /// ⚠️ <b>这里刻意不加 <c>-s</c>。</b> 这条命令连的是**一台新设备**，
    /// 命令行上那个 <c>-s</c> 指的是「连上之后往谁那儿发后续命令」，和连接本身无关
    /// （实测加了也会被忽略）。而且它不依赖当前设备列表 —— 手机上啥都还没连上时也要能用，
    /// 这也正是它存在的意义。
    ///
    /// ⚠️ <b>退出码在这里不是判据。</b> 实测（本机 adb）：连不上的时候
    /// <b>照样返回 0</b>，只在 stdout 里写一句 <c>cannot connect to …</c>。
    /// 所以调用方要按输出内容判，<b>不要</b>看 <see cref="AdbResult.Ok"/>。
    ///
    /// 幂等：已经连上时回 <c>already connected to …</c>，重复调用无害
    /// —— 启动时的自动重连就靠这一点。
    /// </summary>
    public Task<AdbResult> ConnectAsync(string target, CancellationToken ct = default)
        => RunAsync(["connect", target], ct);

    // ---- 进程 ----

    private async Task<AdbResult> RunAsync(string[] args, CancellationToken ct)
    {
        var psi = new ProcessStartInfo(Path)
        {
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            UseShellExecute = false,
            // adb 是控制台程序。不设这个的话，每次调用都会闪一个黑框 ——
            // 而隧道监视线程每 2 秒调一次，用户会看到屏幕上不停闪。
            CreateNoWindow = true,
            StandardOutputEncoding = Encoding.UTF8,
            StandardErrorEncoding = Encoding.UTF8,
        };
        foreach (var a in args) psi.ArgumentList.Add(a);

        using var proc = Process.Start(psi)
            ?? throw new InvalidOperationException($"起不来 adb：{Path}");

        // 先读输出再等退出，否则输出超过管道缓冲时双方互等 —— 经典死锁。
        var stdoutTask = proc.StandardOutput.ReadToEndAsync(ct);
        var stderrTask = proc.StandardError.ReadToEndAsync(ct);

        try
        {
            await proc.WaitForExitAsync(ct).ConfigureAwait(false);
        }
        catch (OperationCanceledException)
        {
            TryKill(proc);
            throw;
        }

        return new AdbResult(proc.ExitCode, await stdoutTask.ConfigureAwait(false),
            await stderrTask.ConfigureAwait(false));
    }

    private static void TryKill(Process p)
    {
        try
        {
            if (!p.HasExited) p.Kill(entireProcessTree: true);
        }
        catch (Exception)
        {
            // 杀不掉就算了，进程自己会退
        }
    }
}
