using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using System.Windows;

namespace CamTransmitter.App;

public partial class App : Application
{
    private Mutex? _headlessMutex;

    protected override void OnStartup(StartupEventArgs e)
    {
        // 无头宿主只允许一个实例。多个实例会同时去抢手机端 27183：
        // 一边刚握手完，另一边一上来就把前者挤掉 —— 表现就是
        // 「握手成功 → 对端断开 → 又握手」每 500ms 一次。
        if (e.Args.Contains("--headless"))
        {
            _headlessMutex = new Mutex(initiallyOwned: true,
                @"Local\CamTransmitter.Headless.v1", out var createdNew);
            if (!createdNew)
            {
                Shutdown();
                return;
            }
        }

        PrepareConsole();

        // 后台线程（接收循环、隧道监视）上抛的异常默认会直接杀进程。
        // 这是个长时间跑的采集工具，一条意外的 SocketException 不该让整个窗口消失。
        AppDomain.CurrentDomain.UnhandledException += (_, args) =>
            Console.Error.WriteLine($"[ct] 未处理异常：{args.ExceptionObject}");

        TaskScheduler.UnobservedTaskException += (_, args) =>
        {
            Console.Error.WriteLine($"[ct] 未观察的任务异常：{args.Exception}");
            args.SetObserved();
        };

        base.OnStartup(e);
    }

    /// <summary>
    /// 让 <see cref="Console"/> 在这个 WinExe 里变得可用。
    ///
    /// **不能无条件写 <c>Console.OutputEncoding = UTF8</c>。** WPF 应用是 WinExe，
    /// 双击启动时根本没有控制台，那行会在 <c>SetConsoleOutputCP</c> 上抛
    /// <c>IOException: The handle is invalid</c> —— 而且是在 OnStartup 里抛的，
    /// 表现为「双击没反应」。探针 <c>ctprobe</c> 是控制台程序，同一行在那里没问题，
    /// 照搬过来就踩了。
    /// </summary>
    private static void PrepareConsole()
    {
        if (GetConsoleWindow() != IntPtr.Zero)
        {
            // 有控制台：切成 UTF-8，否则 Core 里那些中文诊断全是乱码
            try
            {
                Console.OutputEncoding = Encoding.UTF8;
            }
            catch (IOException)
            {
                // 控制台正好在这时候被关掉了。不值得为它挂掉整个程序。
            }

            return;
        }

        // 有人接着我们的输出（重定向到文件、或者被别的程序当管道拉起）。
        // **这种时候 .NET 用的还是系统的 OEM 码页（中文机器上是 936）**，
        // 而 Console.OutputEncoding 的 setter 又需要真控制台、设不了。
        // 只能把标准流自己包一层 —— 否则日志里凡是中文都是乱码。
        //
        // ⚠️ **不能用 `Console.IsOutputRedirected` 判断这件事。** 它的实现是
        // `GetFileType(句柄) != FILE_TYPE_CHAR`，而「句柄根本不存在」返回的
        // FILE_TYPE_UNKNOWN 也 != FILE_TYPE_CHAR —— 于是**一个没有控制台、也没有人接管的
        // GUI 进程会被判定成「重定向了」**，然后我们高高兴兴地往一个无效句柄里写日志，
        // 一行都落不下来，还永远走不到下面那个写文件的分支。
        // 真机上就是这个症状：双击启动的程序跑得好好的，`app.log` 根本不生成。
        // 得直接问句柄本身是不是个真东西。
        if (HasRealStdHandle(StdOutputHandle))
        {
            var utf8 = new UTF8Encoding(encoderShouldEmitUTF8Identifier: false);
            try
            {
                Console.SetOut(new StreamWriter(Console.OpenStandardOutput(), utf8) { AutoFlush = true });
                Console.SetError(new StreamWriter(Console.OpenStandardError(), utf8) { AutoFlush = true });
            }
            catch (IOException)
            {
                // 拿不到标准流就算了
            }

            return;
        }

        // 双击启动：既没有控制台也没有人接管输出，写进 Console 的东西直接进黑洞。
        // 这个工具要长时间跑，「出了问题日志在哪」比什么都重要，所以落到文件里。
        try
        {
            var dir = Path.Combine(
                Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
                "CamTransmitter");
            Directory.CreateDirectory(dir);

            var path = Path.Combine(dir, "app.log");

            // 追加模式 + 长时间运行 = 无限长大的文件。超过阈值就从零开始 ——
            // 这是个诊断日志不是审计记录，旧的那几兆没人会去翻。
            var info = new FileInfo(path);
            if (info.Exists && info.Length > MaxLogBytes) File.Delete(path);

            var writer = new StreamWriter(path, append: true) { AutoFlush = true };
            writer.WriteLine($"--- {DateTime.Now:yyyy-MM-dd HH:mm:ss} 启动 ---");
            Console.SetOut(writer);
            Console.SetError(writer);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            // 连日志都写不出来的话就算了 —— 界面本身还能用，不该为了日志挂掉
        }
    }

    private const int MaxLogBytes = 2 * 1024 * 1024;
    private const int StdOutputHandle = -11;
    private const uint FileTypeUnknown = 0;

    /// <summary>这个标准句柄背后是不是真有个能写的东西（控制台/管道/文件）。</summary>
    private static bool HasRealStdHandle(int which)
    {
        var h = GetStdHandle(which);

        // INVALID_HANDLE_VALUE 是 -1，NULL 是 0，两个都表示「没有」
        if (h == IntPtr.Zero || h == new IntPtr(-1)) return false;

        return GetFileType(h) != FileTypeUnknown;
    }

    [DllImport("kernel32.dll")]
    private static extern IntPtr GetConsoleWindow();

    [DllImport("kernel32.dll")]
    private static extern IntPtr GetStdHandle(int nStdHandle);

    [DllImport("kernel32.dll")]
    private static extern uint GetFileType(IntPtr hFile);
}
