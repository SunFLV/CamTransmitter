// WPF 那个 SDK 的隐式 using 集合里**没有** System.IO（`Path` 会和
// System.Windows.Shapes.Path 撞），所以这个工程里用 IO 得自己写。别的工程不用。
using System.IO;
using System.Runtime.InteropServices;
using System.Text.Json;

namespace CamTransmitter.App;

/// <summary>
/// 客户端自己的设置：上次用的设备，以及本机画面的方向。
///
/// 落在 <c>%LOCALAPPDATA%\CamTransmitter\</c> —— 和 adb 自动下载的目录同一个地方
/// （见 <c>AdbClient.Locate</c> 最后一段），不往 Program Files 或注册表里塞东西。
///
/// 用 <c>System.Text.Json</c>：BCL 自带，不用为这一个小文件引包。这个工程从第一天
/// 就在压缩构建失败面（见 README 里不引第三方主题包的那段理由），这里照办。
///
/// **读写都不许往外抛。** 这是个便利功能：配置被手改烂了、目录没权限、
/// 磁盘满了，都只该表现为「这次没记住」，而不是「双击打不开」。
///
/// ⚠️ <see cref="Rotation"/> / <see cref="Mirror"/> 是**这台电脑的显示偏好**，
/// 不是手机设置 —— 它们不进控制通道、不随 <c>evt:state</c> 回灌。
/// 但「仅本机」不等于「只影响屏幕上那个预览」：同一份方向同时决定
/// **发进虚拟摄像头共享内存的像素**，也就是说相机 App / 会议软件里看到的也是它。
/// 手机屏幕上那个预览的朝向是另一回事，实机上两边本来就不一样
/// （MIX Flip 折叠态尤其明显），一个值修不了两边。
/// </summary>
internal sealed class AppSettings
{
    private static string FilePath => Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
        "CamTransmitter", "device.json");

    /// <summary>
    /// 上次用的设备序列号。null = 没选过（也就是「自动」）。
    ///
    /// 序列号是 <c>adb devices</c> 里那串（Wi-Fi 调试下形如 <c>192.168.1.88:33813</c>，
    /// 端口每次重连都会变）。所以它**不是**一个稳定的设备标识 ——
    /// 换一种连法之后就对不上了，界面会显示成「不在 adb 列表里」，用户重选一次即可。
    /// </summary>
    public string? PreferredSerial { get; set; }

    /// <summary>
    /// 上次填进「连接」输入框的地址（<c>主机:端口</c>），用来回填那个框，
    /// 以及**下次启动时自动重连一次**。
    ///
    /// 和 <see cref="PreferredSerial"/> 分开是必要的：那个端口每次开关无线调试都会变，
    /// 所以「上次连的地址」和「上次选的设备」会不一样 —— 地址连不上时，
    /// 那个序列号早就从设备列表里消失了。
    ///
    /// 「用的是哪台」始终由 <see cref="PreferredSerial"/> 说了算，这里只管「往哪儿连」。
    /// </summary>
    public string? ConnectTarget { get; set; }

    /// <summary>
    /// 画面顺时针旋转的角度：0 / 90 / 180 / 270。0 = 不转（默认，也就是这个开关出现之前的行为）。
    ///
    /// 读进来之后**要再校验一次**：这是个 JSON 文件，手改一个 45 进去，
    /// 单看这里不拦就会得到一个歪着的画面。校验在 <c>MainWindow</c> 建下拉框那一步做
    /// （只有那里知道合法集合是哪四个）。
    /// </summary>
    public int Rotation { get; set; }

    /// <summary>画面左右对调。作用在**转完之后**看到的画面上，见 <c>MainWindow.BuildViewTransform</c>。</summary>
    public bool Mirror { get; set; }

    /// <summary>后端「Media Foundation」在设置里的存值。**必须和 vcamctl 的 <c>--backend mf</c> 是同一个词**。</summary>
    public const string VcamBackendMf = "mf";

    /// <summary>后端「DirectShow」在设置里的存值。**必须和 vcamctl 的 <c>--backend dshow</c> 是同一个词**。</summary>
    public const string VcamBackendDshow = "dshow";

    /// <summary>
    /// 虚拟摄像头后端：<see cref="VcamBackendMf"/>（Media Foundation，Win11 原生）或
    /// <see cref="VcamBackendDshow"/>（DirectShow，Win10 及老应用）。
    ///
    /// null = 还没选过（首次运行、或老版本升级上来的 settings 里没有这一项）。
    /// 这种时候界面按 <see cref="ResolvedVcamBackend"/> 用系统默认，用户一旦点过下拉框
    /// 这里就存下他的选择，之后**不再跟着系统走**。
    /// </summary>
    public string? VcamBackend { get; set; }

    /// <summary>
    /// PC 端抠像开关。手机端抠像是另一回事（走协议字段 <c>mattingEnabled</c>）；
    /// 这里只决定「PC 解码出来那一帧要不要再抠一次」。两端可以同时开以便 A/B 对比，
    /// 同时开时 PC 看到的是手机已经抠好的画面，再抠一次只是空转。
    /// </summary>
    public bool MattingEnabled { get; set; }

    /// <summary>PC 端背景模式：blur / solid / image / green / transparent。</summary>
    public string? MattingBackground { get; set; }

    /// <summary>PC 端纯色背景 ARGB。默认深灰，和手机端一致。</summary>
    public int MattingSolidArgb { get; set; } = unchecked((int)0xFF202124);

    /// <summary>PC 端背景图片路径。留空 = 没选过，image 模式退回深灰。</summary>
    public string? MattingImagePath { get; set; }

    /// <summary>
    /// PC 抠像用哪块显卡。**DXGI 枚举序号**，对应 DirectML 的 device_id；
    /// -1 = 自动（启动时实测各卡，选最快的）。
    /// </summary>
    public int MattingGpuDevice { get; set; } = -1;

    /// <summary>是否把抠像后的帧写进 OBS 插件共享内存。</summary>
    public bool ObsPluginEnabled { get; set; }

    /// <summary>把背景模式收敛到已知集合，手改 JSON 也不会让合成器拿到怪值。</summary>
    public string ResolvedMattingBackground()
    {
        var b = MattingBackground?.ToLowerInvariant();
        return b is "blur" or "solid" or "image" or "green" or "transparent" ? b : "blur";
    }

    /// <summary>
    /// 这台机器默认该用哪个后端：Windows 11（build ≥ 22000）→ MF，Windows 10 → DirectShow。
    ///
    /// 为什么以 Win11 为界：<c>MFCreateVirtualCamera</c> 的软件摄像头源是 Win11 才有的，
    /// Win10 上 MF 根本没有这条路，只能走 DirectShow。这只是**默认值**，用户可以在界面上改
    /// （在 Win11 上选 DirectShow 是合法的 —— 有些老应用只按 DirectShow 枚举摄像头）。
    /// </summary>
    public static string DefaultVcamBackend() => IsWindows11OrGreater() ? VcamBackendMf : VcamBackendDshow;

    /// <summary>
    /// 现在生效的后端：存过就用存过的，没存过按系统默认。
    ///
    /// 顺带把「手改成别的东西」的值也拦掉 —— 这是个 JSON 文件，<c>VcamBackend</c> 被手改成
    /// <c>"banana"</c> 是必然会发生的。不拦的话，下游 <c>VcamCli.IsRegistered</c> 会拿一个
    /// 不存在的后端去查 CLSID，症状是一个 <c>ArgumentOutOfRangeException</c> 而界面说不清为什么。
    /// </summary>
    public string ResolvedVcamBackend()
    {
        if (VcamBackend == VcamBackendMf || VcamBackend == VcamBackendDshow) return VcamBackend;
        return DefaultVcamBackend();
    }

    /// <summary>
    /// 这台机器是不是 Windows 11（build ≥ 22000）。
    ///
    /// ★ 用 <c>RtlGetVersion</c> 而不是 <see cref="Environment.OSVersion"/>：
    /// 后者在**没声明对应 supportedOS 的进程**里会把版本报成 6.2，判 Windows 11 永远 false。
    /// 这个 App 有 manifest，但 manifest 里的 Win10/11 GUID 只有一条，而且一旦有人把 manifest
    /// 改没了、这里就跟着静默失效 —— 症状是「在 Win11 上默认选成了 DirectShow」。
    /// <c>RtlGetVersion</c> 不参与那套兼容性说谎，和 native 侧 <c>Backend.cpp</c> 同一个口径。
    /// </summary>
    public static bool IsWindows11OrGreater()
    {
        var info = new OsVersionInfo { Size = (uint)Marshal.SizeOf<OsVersionInfo>() };
        // RtlGetVersion 返回 NTSTATUS：0 = 成功，非 0 = 失败。失败时 build 就是 0，走下面的保守分支。
        var build = RtlGetVersion(ref info) == 0 ? info.BuildNumber : 0u;

        // build 拿不到时**保守地当 Win11**。理由不是乐观而是失败方向（和 native 侧一致）：
        // 判成 Win11 → 默认选 MF → 万一真是 Win10，用户会在安装那一步看到「系统不支持
        // MFVirtualCameraType_SoftwareCameraSource」；反过来判成 Win10 → 默认选 DirectShow，
        // 在 Win11 上照样能用，只是不是原生那条路。两个都不是灾难，但前者会**说出来**。
        if (build == 0) return true;
        return build >= 22000;
    }

    /// <summary><c>RTL_OSVERSIONINFOW</c> 的前几个字段。这是该结构唯一稳定的一部分。</summary>
    /// <remarks>后面的 <c>szCSDVersion</c> 是 128 个宽字符，这里照抄、别只截前几项 ——
    /// <c>RtlGetVersion</c> 拿 <c>dwOSVersionInfoSize</c> 判断结构多大，短了会拒绝写。</remarks>
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct OsVersionInfo
    {
        public uint Size;
        public uint MajorVersion;
        public uint MinorVersion;
        public uint BuildNumber;
        public uint PlatformId;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)]
        public string ServicePack;
    }

    [DllImport("ntdll.dll")]
    private static extern int RtlGetVersion(ref OsVersionInfo info);

    public static AppSettings Load()
    {
        try
        {
            if (!File.Exists(FilePath)) return new AppSettings();

            return JsonSerializer.Deserialize<AppSettings>(File.ReadAllText(FilePath))
                   ?? new AppSettings();
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or JsonException)
        {
            Console.Error.WriteLine($"[ct] 读设置失败，按「没记住」处理：{e.Message}");
            return new AppSettings();
        }
    }

    public void Save()
    {
        try
        {
            Directory.CreateDirectory(Path.GetDirectoryName(FilePath)!);
            File.WriteAllText(FilePath, JsonSerializer.Serialize(this));
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException)
        {
            Console.Error.WriteLine($"[ct] 写设置失败，这次选择不会被记住：{e.Message}");
        }
    }
}
