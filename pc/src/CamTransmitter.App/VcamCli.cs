using System.ComponentModel;
using System.Diagnostics;
using System.Globalization;
using System.Text;
using System.Text.RegularExpressions;
using Microsoft.Win32;

namespace CamTransmitter.App;

/// <summary>
/// <c>vcamctl</c> 一次调用的结果。
///
/// 不直接复用 <c>AdbResult</c>（形状一样）：那个名字说的是 adb，用来装虚拟摄像头的结果是撒谎。
/// </summary>
internal sealed record VcamResult(int ExitCode, string StdOut, string StdErr)
{
    /// <summary>用户在 UAC 弹窗上点「否」时用的伪退出码（Win32 <c>ERROR_CANCELLED</c>）。</summary>
    public const int Cancelled = 1223;

    public bool Ok => ExitCode == 0;

    /// <summary>vcamctl 输出里最后一行非空内容 —— 它的结论（<c>√</c> / <c>×</c> 那行）在这儿。</summary>
    public string Tail => StdOut
        .Split('\n')
        .Select(l => l.Trim())
        .LastOrDefault(l => l.Length > 0) ?? "";

    /// <summary>出错时的原始信息：优先 stderr，空的话退回 stdout。</summary>
    public string Err => StdErr.Trim() is { Length: > 0 } e ? e : StdOut.Trim();

    /// <summary>
    /// 翻成一句能直接进日志的话。退出码的语义来自 vcamctl 自己
    /// （<c>Main.cpp</c> 的 <c>NeedElevation</c> 返回 3，<c>stop</c> 没人接返回 4）。
    /// </summary>
    public string Describe(string verb) => ExitCode switch
    {
        0 => $"{verb}：完成",
        Cancelled => $"{verb}：UAC 被取消，什么都没改",
        2 => $"{verb}：参数不对（vcamctl 退出 2）",
        3 => $"{verb}：vcamctl 说当前进程没提权 —— 提权那一步没生效，这是个 bug",
        4 => $"{verb}：没有正在运行的实例（可能跑在别的登录会话里，停止事件是 Local 命名空间）",
        _ => $"{verb}：失败（vcamctl 退出 {ExitCode}）—— {Err}",
    };
}

/// <summary>
/// 界面上的「安装 / 卸载 / 启动 / 停止虚拟摄像头」四个动作，包的是随包发布的
/// <c>vcamctl.exe</c>。
///
/// **提权只在需要的时候发生，且只覆盖那一个子进程** —— 主程序继续是 <c>asInvoker</c>
/// （见 <c>app.manifest</c>）。把整个程序改成 <c>requireAdministrator</c> 会让双击启动
/// 直接弹 UAC，而且给所有代码都发管理员权限，只为装一个 DLL 不值这个价。
///
/// 为什么不自己写注册表 / 自己拷 DLL：DLL 的 CLSID、安装目录、ACL 那一整套是 native 侧
/// 唯一权威的定义（<c>Registration.cpp</c> / <c>dllmain.cpp</c>），在这里重写一份就是
/// 等着两边漂移 —— 而漂移的表现是「注册表看着对、相机 App 里就是没这个设备」。
/// </summary>
internal sealed class VcamCli
{
    public const string ExeName = "vcamctl.exe";

    /// <summary>
    /// Media Foundation 后端的 CLSID（<c>CamTransmitterVcamSource.dll</c>）。
    ///
    /// ★ **必须和 native 侧 <c>Guids.cpp</c> 里 <c>CLSID_CamTransmitterVcamSource</c> 保持一致**：
    /// 注册表键路径、DLL 里的注册代码、这里的读回校验三处是同一个值，抄一份就意味着它们
    /// 可以漂移 —— 漂移的表现是「注册表看着对、相机 App 里就是没这个设备」。
    /// </summary>
    private const string MfClsid = "{A3F1C8E2-7B4D-4E91-8C36-2D5A9F0B7E14}";

    /// <summary>
    /// DirectShow 后端的 CLSID（<c>CamTransmitterVcamDshow.dll</c>）。
    ///
    /// ★ **必须和 native 侧 <c>Guids.cpp</c> 里 <c>CLSID_CamTransmitterVcamDshow</c> 保持一致**：
    /// 谁改了那边、没改这里，<c>vcamctl register --backend dshow</c> 的回读校验会直接报错
    /// —— 那正是要的：宁可安装时失败，也不要装完了摄像头不出现。
    /// 而且它和 <see cref="MfClsid"/> **必须是两个值**（一个是 <c>IMFActivate</c>，一个是
    /// <c>IBaseFilter</c>，宿主完全相反），共用一个 CLSID 的话 CoCreateInstance 只能靠猜。
    /// </summary>
    private const string DshowClsid = "{8A5C3D71-2E64-4B9F-9C58-7F1D0A3E6B24}";

    /// <summary>
    /// DirectShow 的「视频输入设备」类别：<c>CLSID_VideoInputDeviceCategory</c>。
    ///
    /// 注册的**第二半**挂在这个类别下面（<c>Instance\CamTransmitter\CLSID</c>），
    /// 而**设备枚举只看这一半** —— 所以 <see cref="IsRegistered"/> 必须问它。
    /// 和 native 侧 <c>Registration.cpp</c> 的 <c>DshowCategoryKeyPath</c> 是同一个值。
    /// </summary>
    private const string DshowCategoryClsid = "{860BB310-5D01-11D0-BD3B-00A0C911CE86}";

    /// <summary>
    /// DirectShow 滤镜的**实例名** —— 设备类别下面注册表里的那一栏
    /// （<c>…\Instance\&lt;这个名字&gt;\CLSID</c>）。<b>不是</b>用户能看见的名字。
    ///
    /// 和 native 侧 <c>Guids.h</c> 的 <c>vcam::kDshowFilterName</c> 一个值。
    /// </summary>
    private const string DshowFilterName = "CamTransmitter";

    /// <summary>
    /// DirectShow 设备在**应用列表里显示的名字**（FriendlyName）—— 用户在 OBS / Chrome /
    /// 相机应用的下拉框里看到的、需要在状态行里告诉他的，都是这一个。
    ///
    /// ★ 这两个名字**不是一回事**，别拿上面那个去写界面文案：实例名只在注册表里，
    ///   只有（反）注册认它。写错的后果是用户照着一个不存在的名字去列表里找，
    ///   然后以为没装上 —— 实测 <c>ffmpeg -f dshow -i video="CamTransmitter"</c> 会直接报
    ///   「Could not find video device with name [CamTransmitter]」。
    ///
    /// 和 native 侧 <c>Guids.h</c> 的 <c>vcam::kDshowFilterFriendlyName</c> 一个值。
    /// </summary>
    public const string DshowFilterFriendlyName = "CamTransmitter Virtual Camera (DirectShow)";

    /// <summary>
    /// 后端 → 它的 CLSID。后端词只可能是 <c>mf</c> / <c>dshow</c>（界面那边已经校验过），
    /// 走不到这里才是 bug —— 所以扔出来而不是默默返回某一个，后者会让人在错误的 CLSID 上查半天。
    /// </summary>
    private static string ClsidFor(string backend) => backend switch
    {
        AppSettings.VcamBackendMf => MfClsid,
        AppSettings.VcamBackendDshow => DshowClsid,
        _ => throw new ArgumentOutOfRangeException(nameof(backend), backend, "未知的虚拟摄像头后端"),
    };

    /// <summary><c>vcamctl.exe</c> 的绝对路径。</summary>
    public string Path { get; }

    private VcamCli(string path) => Path = path;

    /// <summary>
    /// 找 <c>CamTransmitter.exe</c> 旁边的 <c>vcamctl.exe</c>。
    /// 找不到返回 null —— 本机没跑过原生构建时就是这样（csproj 里那几条拷贝是条件项），
    /// 界面要能说「这个构建没带它」而不是崩掉。
    ///
    /// DLL 必须在同一个目录：<c>vcamctl register</c> 不带 <c>--dll</c> 时就在自己旁边按后端
    /// 找对应 DLL（<c>Main.cpp</c> 用 <c>GetModuleFileName</c> 取目录），拆开放就装不上。
    /// </summary>
    public static VcamCli? Locate()
    {
        var path = System.IO.Path.Combine(AppContext.BaseDirectory, ExeName);
        return System.IO.File.Exists(path) ? new VcamCli(path) : null;
    }

    /// <summary>
    /// 装没装：读 HKLM 里那个后端 CLSID 的 <c>InprocServer32</c>，而且它指向的 DLL 得真的存在。
    ///
    /// **纯注册表读**，不开进程、不提权，所以每秒问一次也不心疼。
    /// 为什么还看文件在不在：键在、DLL 被删了的话 Frame Server 一样加载不起来，
    /// 那时候显示「已安装」比显示「没装」更误导人（它会让人以为该去查别的地方）。
    ///
    /// ★ <b>DirectShow 要看两半</b>（见 <see cref="IsDshowDeviceRegistered"/>）：它的注册
    /// 是「CLSID 树」+「设备类别下的一条实例」，**设备列表里出不出现只看后半截**。
    /// 只问前半截的话，半截注册（DLL 写进去了、<c>RegisterDeviceCategory</c> 失败了）
    /// 会被报成「已安装」—— 而用户看到的是「明明装了，OBS 里没有这个摄像头」。
    /// 这个判据只有一处定义：native 侧返回 1 的那种失败，这里也必须是「没装」。
    ///
    /// 反过来，半截状态下按钮会显示「安装虚拟摄像头」——<b>点下去正好是修复动作</b>
    /// （<c>vcamctl register</c> 会把两半都重写一遍）。所以这里不用为「半截」单独给一个
    /// 状态：能让用户一键弄好的事，不要让他先去理解一个中间态。
    /// </summary>
    /// <param name="backend"><c>mf</c> / <c>dshow</c>（<see cref="AppSettings.VcamBackendMf"/> /
    /// <see cref="AppSettings.VcamBackendDshow"/>）。</param>
    public static bool IsRegistered(string backend)
    {
        try
        {
            using var key = OpenHklm64($@"SOFTWARE\Classes\CLSID\{ClsidFor(backend)}\InprocServer32");

            if (key?.GetValue(null) is not string dll || !System.IO.File.Exists(dll)) return false;

            return backend != AppSettings.VcamBackendDshow || IsDshowDeviceRegistered();
        }
        catch (Exception e) when (e is System.Security.SecurityException
                                       or UnauthorizedAccessException
                                       or System.IO.IOException)
        {
            // 读不到就按「没装」显示。这个判据只决定按钮文案，不值得为它把界面卡住 ——
            // 真要看真相还有「启动」按钮和状态行，它们走的是别的路。
            return false;
        }
    }

    /// <summary>
    /// DirectShow 注册的**第二半**在不在：<c>…\CLSID_VideoInputDeviceCategory\Instance\CamTransmitter\CLSID</c>
    /// 这个字符串值，且等于我们自己的 CLSID。
    ///
    /// 两侧都读同一个键，所以这段注释只在一边写全 —— native 侧是
    /// <c>Registration.cpp</c> 的 <c>ReadDshowDeviceInstance</c>（<c>vcamctl register</c>
    /// 的第 4 步会用它读回校验，失败就直接退出 1）。
    ///
    /// **比较时去掉花括号、不区分大小写**：注册表里那个值是 <c>IFilterMapper2</c> 写进去的
    /// 字符串，而枚举方（quartz 的设备枚举、<c>CoCreateInstance</c>）两种写法都认。
    /// native 侧比得严一点（带花括号的 <c>_wcsicmp</c>），这里松一点不构成漂移：
    /// 它管的是「装得对不对」，这里管的是「设备会不会出现」。
    /// </summary>
    private static bool IsDshowDeviceRegistered()
    {
        using var key = OpenHklm64(
            $@"SOFTWARE\Classes\CLSID\{DshowCategoryClsid}\Instance\{DshowFilterName}");

        return key?.GetValue("CLSID") is string clsid && SameClsid(clsid, DshowClsid);
    }

    /// <summary>
    /// 按 **64 位视图**读 HKLM。
    ///
    /// 为什么要显式指视图而不是 <c>Registry.LocalMachine</c> 图省事：注册是 64 位的
    /// <c>vcamctl.exe</c> / x64 DLL 写进去的，落在 <c>HKLM\SOFTWARE\…</c>；
    /// 而一个 32 位进程看到的 <c>HKLM\SOFTWARE</c> 会被重定向到 <c>Wow6432Node</c> ——
    /// 那里什么都没有。于是表现是**装成功了、界面一直说「没装」**，点「安装」又重装一遍，
    /// 如此循环而每一侧都「没报错」。本程序现在跑在 x64 上（csproj 那边只发 x64），
    /// 但这条判据不该依赖「进程恰好是 64 位」这件事。
    /// </summary>
    private static RegistryKey? OpenHklm64(string subKey)
    {
        // `using` 不能省：这条判据每秒被问一次，漏掉基键的句柄就是每秒漏一个内核句柄。
        // （OpenSubKey 返回的是**独立**的子键句柄，父键在这里放掉不影响它。）
        using var hklm = RegistryKey.OpenBaseKey(RegistryHive.LocalMachine, RegistryView.Registry64);
        return hklm.OpenSubKey(subKey);
    }

    /// <summary>两个 CLSID 字面量是不是同一个 GUID（忽略大小写和花括号）。</summary>
    private static bool SameClsid(string a, string b)
    {
        static string Norm(string s) => s.Trim().Trim('{', '}');
        return string.Equals(Norm(a), Norm(b), StringComparison.OrdinalIgnoreCase);
    }

    /// <summary>
    /// 装 <paramref name="backend"/>：拷对应的 DLL 到 <c>%ProgramFiles%\CamTransmitter\</c> + 写 HKLM。
    /// <b>会弹 UAC。</b>
    /// </summary>
    /// <param name="backend"><c>mf</c> / <c>dshow</c> —— 传给 <c>vcamctl register --backend</c>。</param>
    public Task<VcamResult> RegisterAsync(string backend, CancellationToken ct = default)
        => RunElevatedAsync(["register", "--backend", backend], ct);

    /// <summary>
    /// 卸 <paramref name="backend"/>：删那个 CLSID 树。**不删 <c>%ProgramFiles%</c> 里的 DLL 文件**
    /// （vcamctl 的语义：文件留着，下次装就不用重拷）。<b>会弹 UAC。</b>
    /// </summary>
    /// <param name="backend"><c>mf</c> / <c>dshow</c> —— 传给 <c>vcamctl unregister --backend</c>。</param>
    public Task<VcamResult> UnregisterAsync(string backend, CancellationToken ct = default)
        => RunElevatedAsync(["unregister", "--backend", backend], ct);

    /// <summary>
    /// 停：给正在跑的 <c>start</c> 发停止事件。**不用提权**（事件是 Local 命名空间的）。
    /// 退出码 4 = 没人在等 —— 是信息，不是错误。
    /// </summary>
    public Task<VcamResult> StopAsync(CancellationToken ct = default)
        => RunAsync(["stop"], ct);

    /// <summary>
    /// 改虚拟摄像头对外声明的几何。**不用提权**（写的只是
    /// <c>%ProgramData%\CamTransmitter\vcamrc</c>）。
    ///
    /// ⚠️ <b>改完必须读回校验</b>，见 <see cref="SetGeometryCheckedAsync"/> ——
    /// 这个动词在被夹到上限时**照样返回 0 并打印 √**。
    /// </summary>
    public Task<VcamResult> SetGeometryAsync(int width, int height, int fps, CancellationToken ct = default)
        => RunAsync(["geometry", $"{width}x{height}", "--fps", $"{fps}"], ct);

    /// <summary>
    /// 读回当前生效的几何（<c>vcamctl geometry</c> 不带参数）。读不到返回 <c>null</c>。
    /// </summary>
    public async Task<(int Width, int Height, int Fps)?> ReadGeometryAsync(CancellationToken ct = default)
    {
        var r = await RunAsync(["geometry"], ct).ConfigureAwait(false);
        return r.Ok ? ParseGeometry(r.StdOut) : null;
    }

    /// <summary>
    /// 写几何，然后**读回来对一遍**，对不上当失败。
    ///
    /// 这一步存在的理由很具体：随包发布的若是旧的 <c>vcamctl</c>（上限还停在 1920×1080），
    /// <c>geometry 2160x2880</c> 会被**静默夹成** 1920×1080，然后回一句「√ 配置已写入」。
    /// 不校验的话，我们就会拿一个写不进去的值当权威往下走，最后的表现是
    /// 「虚拟摄像头还是小的」，而日志里一片祥和。
    ///
    /// 返回 <c>null</c> = 没验成（写失败 / 读失败 / 被夹），<b>原因已经写进 <paramref name="log"/></b>。
    /// 成功时返回<b>读回来的</b>值 —— 不是我们请求的值。
    /// </summary>
    public async Task<(int Width, int Height, int Fps)?> SetGeometryCheckedAsync(
        int width, int height, int fps, Action<string>? log, CancellationToken ct = default)
    {
        var write = await SetGeometryAsync(width, height, fps, ct).ConfigureAwait(false);
        if (!write.Ok)
        {
            log?.Invoke($"改虚拟摄像头几何失败：{write.Describe("geometry")} {write.Err}".TrimEnd());
            return null;
        }

        var after = await ReadGeometryAsync(ct).ConfigureAwait(false);
        if (after is not { } got)
        {
            log?.Invoke(
                $"几何写完却读不回来 —— 没法知道虚拟摄像头实际声明的是多大（请求的是 " +
                $"{width}x{height}@{fps}）。");
            return null;
        }

        if (got.Width != width || got.Height != height || got.Fps != fps)
        {
            log?.Invoke(
                $"⚠ vcamctl 把几何改成了 {got.Width}x{got.Height}@{got.Fps}，" +
                $"我们请求的是 {width}x{height}@{fps} —— 打包的 vcamctl 是旧的" +
                "（上限还没放开），得重新编译原生侧（pc\\native\\build-native.cmd）。" +
                "这一轮先按它夹过的值走。");
            return null;
        }

        return got;
    }

    /// <summary>
    /// 从 vcamctl 的输出里挑出几何。写和读两种输出都含 <c>&lt;宽&gt;x&lt;高&gt; @ &lt;帧率&gt; fps</c>，
    /// 所以一条正则两边通用。
    ///
    /// 前面的「合法范围：宽高 64~4096 x 64~4096 …，帧率 1~60」看起来也像尺寸，
    /// 但后面没有 <c>@ N fps</c>，所以匹配不上 —— 尾部那个 <c>@ … fps</c> 就是这个判据。
    /// </summary>
    private static (int Width, int Height, int Fps)? ParseGeometry(string stdout)
    {
        var m = GeometryLine.Match(stdout);
        if (!m.Success) return null;

        return (int.Parse(m.Groups[1].Value, CultureInfo.InvariantCulture),
                int.Parse(m.Groups[2].Value, CultureInfo.InvariantCulture),
                int.Parse(m.Groups[3].Value, CultureInfo.InvariantCulture));
    }

    private static readonly Regex GeometryLine =
        new(@"(\d+)\s*x\s*(\d+)\s*@\s*(\d+)\s*fps", RegexOptions.Compiled);

    /// <summary>
    /// 起 <c>vcamctl start</c>：它 <c>MFCreateVirtualCamera</c> 之后**阻塞到被 stop（或 Ctrl+C）**，
    /// 所以这里把 <see cref="Process"/> 交出去由调用方接输出、并在「停止」时等它退，
    /// 而不是在这里 await 到天荒地老。**不用提权**（默认 <c>--access user</c>）。
    /// </summary>
    public Process StartCamera()
    {
        var psi = NewPsi();
        psi.ArgumentList.Add("start");
        return Process.Start(psi)!;
    }

    private ProcessStartInfo NewPsi() => new()
    {
        FileName = Path,
        UseShellExecute = false,
        CreateNoWindow = true,
        RedirectStandardOutput = true,
        RedirectStandardError = true,
        // vcamctl 的输出是 UTF-8 且无缓冲的（Main.cpp 里 setlocale + setvbuf 过的），
        // 不按 UTF-8 读会把 √ / × 读成乱码 —— 而那正是它的结论行。
        StandardOutputEncoding = Encoding.UTF8,
        StandardErrorEncoding = Encoding.UTF8,
        WorkingDirectory = System.IO.Path.GetDirectoryName(Path)!,
    };

    /// <summary>不提权跑一个动词，等它结束。照搬 AdbClient.RunAsync 那套（含 UTF-8 与读流顺序）。</summary>
    private async Task<VcamResult> RunAsync(IReadOnlyList<string> args, CancellationToken ct)
    {
        var psi = NewPsi();
        foreach (var a in args) psi.ArgumentList.Add(a);

        using var process = Process.Start(psi)!;

        // 先挂上读流再等退出：vcamctl 的输出很短，但顺序反了仍然可能在小管道上双方互等。
        var stdout = process.StandardOutput.ReadToEndAsync(ct);
        var stderr = process.StandardError.ReadToEndAsync(ct);

        await process.WaitForExitAsync(ct).ConfigureAwait(false);

        return new VcamResult(
            process.ExitCode,
            await stdout.ConfigureAwait(false),
            await stderr.ConfigureAwait(false));
    }

    /// <summary>
    /// 提权跑一条命令（动词 + 参数）。
    ///
    /// ⚠️ <c>UseShellExecute = true</c> 是弹 UAC 的前提（<c>Verb = "runas"</c> 只在它之下生效），
    /// 而它**不允许重定向 stdout** —— 所以让 <c>cmd.exe</c> 把输出写进一个临时文件再读回来。
    /// （提权只发生在 register / unregister：<c>start</c> / <c>stop</c> 都用不上。）
    ///
    /// ⚠️ 两层引号是必须的：exe 路径和临时文件路径都可能带空格（装到
    /// <c>C:\Program Files\</c> 下就是），少一层引号的表现是**什么都没发生，连报错都没有** ——
    /// cmd 会把带空格的路径当成两个参数，然后一声不吭地失败。
    /// （<paramref name="args"/> 这里只用空格 join：现在传的只有 <c>--backend mf|dshow</c>，
    /// 没有带空格的参数；将来要加 <c>--dll &lt;路径&gt;</c> 得在这里按 cmd 的规则补引号。）
    /// </summary>
    private async Task<VcamResult> RunElevatedAsync(IReadOnlyList<string> args, CancellationToken ct)
    {
        var log = System.IO.Path.Combine(
            System.IO.Path.GetTempPath(), $"camtransmitter-vcamctl-{Guid.NewGuid():N}.txt");

        var psi = new ProcessStartInfo
        {
            FileName = Environment.GetEnvironmentVariable("ComSpec") ?? "cmd.exe",
            Arguments = "/s /c \"\"" + Path + "\" " + string.Join(" ", args) + " > \"" + log + "\" 2>&1\"",
            UseShellExecute = true,
            Verb = "runas",
            // 会闪一下控制台窗口。为了能弹 UAC 只能走 ShellExecute，认了。
            WindowStyle = ProcessWindowStyle.Hidden,
            WorkingDirectory = System.IO.Path.GetDirectoryName(Path)!,
        };

        try
        {
            using var process = Process.Start(psi)!;
            await process.WaitForExitAsync(ct).ConfigureAwait(false);

            // 提权进程和我们是同一个用户的身份，只是一部分令牌不同 —— %TEMP% 是同一个目录。
            // 提权是 UAC 弹窗之后才发生的，所以这个文件最多在我们 await 期间出现，读之前不用等。
            var text = System.IO.File.Exists(log) ? System.IO.File.ReadAllText(log) : "";

            // cmd /c 会把子进程的退出码原样带回来，所以 3 / 2 / 1 这些语义都还在。
            return new VcamResult(process.ExitCode, text, "");
        }
        catch (Win32Exception e) when (e.NativeErrorCode == VcamResult.Cancelled)
        {
            // 用户在 UAC 弹窗上点了「否」。不是错误，是「什么都没做」—— 有别于失败要说清楚。
            return new VcamResult(VcamResult.Cancelled, "", "");
        }
        finally
        {
            // 删不掉就算了：系统临时目录迟早会清，为此打扰用户不值得。
            try { System.IO.File.Delete(log); }
            catch (Exception e) when (e is System.IO.IOException or UnauthorizedAccessException) { }
        }
    }
}
