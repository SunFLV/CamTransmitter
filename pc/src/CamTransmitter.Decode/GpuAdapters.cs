using System.Runtime.InteropServices;

namespace CamTransmitter.Decode;

/// <summary>一块能被 DirectML 选中的 DXGI 适配器。</summary>
/// <param name="Index">DXGI 枚举序号，也是 ONNX Runtime 的 DML <c>device_id</c>。</param>
/// <param name="Name">显卡名，例如 <c>AMD Radeon RX 9070 XT</c>。</param>
/// <param name="VendorId">0x1002 = AMD，0x10DE = NVIDIA，0x8086 = Intel。</param>
/// <param name="DedicatedVideoMemory">专用显存，字节。</param>
public sealed record GpuAdapter(
    int Index,
    string Name,
    uint VendorId,
    ulong DedicatedVideoMemory,
    long Luid)
{
    public bool IsAmd => VendorId == 0x1002;

    public string Label => $"{Index} · {Name}";
}

/// <summary>
/// 枚举 DXGI 适配器，给用户选卡用。
///
/// **索引必须来自 DXGI 的 <c>EnumAdapters1</c> 顺序**：ONNX Runtime 文档明确说
/// DML 的 <c>device_id</c> 就是 <c>IDXGIFactory::EnumAdapters</c> 的序号。
/// 用 WMI 的显卡列表去猜序号会错位，尤其是插了采集卡/虚拟显示器的时候。
///
/// 这里不引 SharpDX/Vortice：只读两个 vtable 槽（EnumAdapters1 / GetDesc1），
/// 用 P/Invoke + 函数指针就够了，少一个第三方依赖。
/// </summary>
public static class GpuAdapters
{
    private static readonly Guid IID_IDXGIFactory1 = new("770aae78-f26f-4dba-a829-253c83d1b387");

    /// <summary>DXGI_ADAPTER_FLAG_SOFTWARE。软件渲染器不列出来，选它没有意义。</summary>
    private const uint AdapterFlagSoftware = 2;

    [DllImport("dxgi.dll", ExactSpelling = true, PreserveSig = true)]
    private static extern int CreateDXGIFactory1(ref Guid riid, out IntPtr factory);

    [UnmanagedFunctionPointer(CallingConvention.StdCall)]
    private delegate int EnumAdapters1Delegate(IntPtr self, uint index, out IntPtr adapter);

    [UnmanagedFunctionPointer(CallingConvention.StdCall)]
    private delegate int GetDesc1Delegate(IntPtr self, out DxgiAdapterDesc1 desc);

    [UnmanagedFunctionPointer(CallingConvention.StdCall)]
    private delegate uint ReleaseDelegate(IntPtr self);

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct DxgiAdapterDesc1
    {
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)]
        public string Description;

        public uint VendorId;
        public uint DeviceId;
        public uint SubSysId;
        public uint Revision;
        public nuint DedicatedVideoMemory;
        public nuint DedicatedSystemMemory;
        public nuint SharedSystemMemory;
        public long AdapterLuid;
        public uint Flags;
    }

    /// <summary>按 DXGI 顺序返回硬件适配器；失败时返回空列表，界面退回「自动」。</summary>
    public static IReadOnlyList<GpuAdapter> Enumerate()
    {
        var result = new List<GpuAdapter>();
        var iid = IID_IDXGIFactory1;
        var createHr = CreateDXGIFactory1(ref iid, out var factory);
        if (createHr != 0 || factory == IntPtr.Zero)
        {
            Console.Error.WriteLine($"[ct] CreateDXGIFactory1 失败 hr=0x{createHr:X8}");
            return result;
        }

        try
        {
            var factoryVtbl = Marshal.ReadIntPtr(factory);
            // IDXGIFactory1::EnumAdapters1 的 vtable 槽：
            // IUnknown 3 + IDXGIObject 4 + IDXGIFactory 5 = 12。
            var enumAdapters = Marshal.GetDelegateForFunctionPointer<EnumAdapters1Delegate>(
                Marshal.ReadIntPtr(factoryVtbl, 12 * IntPtr.Size));

            for (uint i = 0; ; i++)
            {
                var hr = enumAdapters(factory, i, out var adapter);
                if (hr != 0 || adapter == IntPtr.Zero)
                {
                    if (i == 0) Console.Error.WriteLine($"[ct] DXGI EnumAdapters1(0) hr=0x{hr:X8}");
                    break;
                }

                try
                {
                    var adapterVtbl = Marshal.ReadIntPtr(adapter);
                    // IDXGIAdapter1::GetDesc1：IUnknown 3 + IDXGIObject 4 + IDXGIAdapter 3 = 10。
                    var getDesc = Marshal.GetDelegateForFunctionPointer<GetDesc1Delegate>(
                        Marshal.ReadIntPtr(adapterVtbl, 10 * IntPtr.Size));
                    if (getDesc(adapter, out var desc) != 0) continue;
                    if ((desc.Flags & AdapterFlagSoftware) != 0) continue;

                    var name = string.IsNullOrWhiteSpace(desc.Description)
                        ? $"GPU {i}"
                        : desc.Description.TrimEnd('\0');
                    var vram = (ulong)desc.DedicatedVideoMemory;

                    // 同一块 GPU 有时会以多个 DXGI 适配器出现（linked display adapter，
                    // LUID 还不一样）。列表里按「名字 + 显存」去重，否则用户会看到两个
                    // 一模一样的「RX 9070 XT」不知道选哪个。同型号双卡会少列一张，
                    // 但两张卡性能一样，自动/第一个都能用。
                    if (result.Any(a => a.Name == name && a.DedicatedVideoMemory == vram)) continue;

                    result.Add(new GpuAdapter(
                        (int)i, name, desc.VendorId, vram, desc.AdapterLuid));
                }
                finally
                {
                    Release(adapter);
                }
            }
        }
        finally
        {
            Release(factory);
        }

        return result;
    }

    private static void Release(IntPtr comObject)
    {
        if (comObject == IntPtr.Zero) return;
        var vtbl = Marshal.ReadIntPtr(comObject);
        var release = Marshal.GetDelegateForFunctionPointer<ReleaseDelegate>(
            Marshal.ReadIntPtr(vtbl, 2 * IntPtr.Size));
        release(comObject);
    }
}
