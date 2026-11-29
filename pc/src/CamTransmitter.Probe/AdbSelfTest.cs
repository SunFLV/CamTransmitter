using CamTransmitter.Adb;

namespace CamTransmitter.Probe;

/// <summary>
/// <c>ctprobe adb</c> 的自检：找 adb → 列设备 → 起隧道监视线程观察几秒。
///
/// 存在的理由是「隧道真的会自己回来」这件事**没法靠读代码确认** ——
/// 得真拔一下线才算数。这里至少把「规则不在就重发」这条跑一遍。
/// </summary>
internal static class AdbSelfTest
{
    public static async Task<int> RunAsync(string[] args)
    {
        if (CheckParser() > 0) return 1;

        var preferred = args.FirstOrDefault(a => !a.StartsWith("--"));
        var seconds = 8.0;
        for (var i = 0; i < args.Length; i++)
        {
            if (args[i] == "--seconds" && i + 1 < args.Length) seconds = double.Parse(args[i + 1]);
        }

        var adb = AdbClient.Locate();
        if (adb is null)
        {
            Console.Error.WriteLine("找不到 adb（PATH 里没有，%LOCALAPPDATA%\\CamTransmitter\\platform-tools 里也没有）");
            return 1;
        }

        Console.WriteLine($"adb 路径：{adb.Path}");

        var version = await adb.VersionAsync();
        Console.WriteLine(version.Output.Replace('\n', ' '));

        var devices = await adb.DevicesAsync();
        Console.WriteLine($"检测到 {devices.Count} 台设备：");
        foreach (var d in devices)
        {
            var usable = d.IsUsable ? "可用" : "不可用";
            Console.WriteLine($"  {d.Serial,-24} {d.State,-14} {usable}  {d.Model}");
        }

        var picked = AdbClient.Pick(devices, preferred);
        Console.WriteLine(picked is null
            ? $"挑不出设备（指定={preferred ?? "无"}；有多台可用时必须指定一台）"
            : $"选用：{picked}");

        Console.WriteLine();
        Console.WriteLine($"启动隧道监视（{seconds:0.#} 秒）—— 这期间拔插线或 kill adb server 都能看到它自己恢复：");

        await using var tunnel = new AdbTunnel(adb, preferred, 27183, 27183, TimeSpan.FromSeconds(1));
        var started = DateTime.UtcNow;
        tunnel.StatusChanged += status =>
        {
            Console.WriteLine($"  [+{(DateTime.UtcNow - started).TotalSeconds,5:0.0}s] {status.State,-16} {status.Message}");
        };
        tunnel.Start();

        await Task.Delay(TimeSpan.FromSeconds(seconds));
        Console.WriteLine($"最终状态：{tunnel.Status.State} —— {tunnel.Status.Message}");
        return tunnel.Status.IsReady ? 0 : 1;
    }

    /// <summary>
    /// 纯解析断言 —— **不碰 adb**，喂 canned 文本。
    ///
    /// 立在这里是因为「序列号带空格」那种行（mDNS 重名，adb 给服务实例名加了 <c> (2)</c>）
    /// 得碰巧才在真机上出现，而复现不出来的时候恰好是最需要能验证修复的时候。
    /// 返回失败条数。
    /// </summary>
    private static int CheckParser()
    {
        var devices = AdbClient.ParseDevices(string.Join('\n', new[]
        {
            "List of devices attached",
            "192.168.1.64:42961          device product:x model:25098PN5AC device:x transport_id:1",
            "adb-d049f3a7-b84bLJ (2)._adb-tls-connect._tcp device product:ruyi model:2405CPX3DC device:ruyi transport_id:8849",
            "emulator-5562          offline transport_id:10",
            "",
            "some-device  unauthorized",
        }));

        // 同一台手机的两条 transport（一条 ip:端口、一条 mDNS）：mDNS 那条要被并掉。
        var deduped = AdbClient.ParseDevices(string.Join('\n', new[]
        {
            "List of devices attached",
            "192.168.1.88:33813 device product:ruyi model:2405CPX3DC device:ruyi transport_id:1",
            "adb-d049f3a7-b84bLJ (2)._adb-tls-connect._tcp device product:ruyi model:2405CPX3DC device:ruyi transport_id:2",
        }));

        var failures = 0;

        void Expect(string what, bool ok)
        {
            Console.WriteLine($"  {(ok ? "√" : "×")} {what}");
            if (!ok) failures++;
        }

        Console.WriteLine("解析自检（canned 文本，不碰 adb）：");
        Expect("表头 / 空行不进列表", devices.Count == 4);
        Expect("ip:端口 形式的序列号 + device",
            devices.Any(d => d.Serial == "192.168.1.64:42961" && d.State == "device" && d.IsUsable));
        Expect("序列号带空格（mDNS 重名）要整条取出、状态是 device、可用",
            devices.Any(d => d.Serial == "adb-d049f3a7-b84bLJ (2)._adb-tls-connect._tcp"
                             && d.State == "device" && d.IsUsable && d.Model == "2405CPX3DC"));
        Expect("offline 不可用",
            devices.Any(d => d.Serial == "emulator-5562" && d.State == "offline" && !d.IsUsable));
        Expect("没有 product/model/device 的行也照收",
            devices.Any(d => d.Serial == "some-device" && d.State == "unauthorized"));
        Expect("同一台机的 mDNS 重复条目被并掉（序列号带空格时也要认得出）",
            deduped.Count == 1 && deduped[0].Serial == "192.168.1.88:33813");
        Console.WriteLine();
        return failures;
    }
}
