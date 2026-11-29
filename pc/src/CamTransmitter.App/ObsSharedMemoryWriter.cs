using System.Runtime.InteropServices;
using CamTransmitter.Decode;

namespace CamTransmitter.App;

/// <summary>
/// 给 OBS 插件用的最新帧共享内存。
///
/// 和虚拟摄像头的 shmem 契约**不是同一个段**：那个段由 vcam DLL 创建，OBS 插件不能假设
/// 用户一定装了 DirectShow 虚拟摄像头。这里由 PC 软件自己建
/// <c>Local\CamTransmitter.Obs.v1</c>，OBS 插件只读。
///
/// 布局（和 pc/obs-plugin/CamTransmitterObs.cpp 一致）：
/// header 72 字节 + 3 个 slot；每个 slot 40 字节前缀 + stride*height 的 BGRA。
/// </summary>
public sealed unsafe class ObsSharedMemoryWriter : IDisposable
{
    public const string MapName = @"Local\CamTransmitter.Obs.v1";
    public const uint Magic = 0x424F5443; // 'CTOB'
    public const uint Version = 1;

    private const int HeaderSize = 72;
    private const int SlotPrefix = 40;
    private const int SlotCount = 3;
    private const int MaxWidth = 3840;
    private const int MaxHeight = 2160;

    [StructLayout(LayoutKind.Sequential, Pack = 1)]
    private struct Header
    {
        public uint magic;
        public uint version;
        public uint width;
        public uint height;
        public uint stride;
        public uint format;
        public uint fps;
        public uint reserved0;
        public long frame_index;
        public long latest_slot;
        public long writer_alive_ms;
        public fixed byte reserved[16];
    }

    [StructLayout(LayoutKind.Sequential, Pack = 1)]
    private struct Slot
    {
        public long seqlock;
        public long frame_index;
        public long pts_us;
        public uint width;
        public uint height;
        public uint stride;
        public uint reserved;
    }

    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    private static extern IntPtr CreateFileMappingW(
        IntPtr hFile, IntPtr lpAttributes, uint flProtect, uint dwMaximumSizeHigh,
        uint dwMaximumSizeLow, string lpName);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern IntPtr MapViewOfFile(
        IntPtr hFileMappingObject, uint dwDesiredAccess, uint dwFileOffsetHigh,
        uint dwFileOffsetLow, UIntPtr dwNumberOfBytesToMap);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool UnmapViewOfFile(IntPtr lpBaseAddress);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool CloseHandle(IntPtr hObject);

    private readonly PixelConverter _toBgra = new();
    private IntPtr _mapping;
    private IntPtr _view;
    private long _writeIndex;
    private bool _disposed;

    public bool IsStarted => _view != IntPtr.Zero;

    /// <summary>建段。OBS 插件可以晚于这里启动；它自己会 OpenFileMapping。</summary>
    public void Start()
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
        if (_view != IntPtr.Zero) return;

        var bytes = (ulong)(HeaderSize + SlotCount * (SlotPrefix + MaxWidth * MaxHeight * 4));
        _mapping = CreateFileMappingW(
            new IntPtr(-1), IntPtr.Zero, 0x04 /* PAGE_READWRITE */,
            (uint)(bytes >> 32), (uint)(bytes & 0xFFFFFFFF), MapName);
        if (_mapping == IntPtr.Zero)
        {
            throw new InvalidOperationException(
                $"CreateFileMapping({MapName}) 失败：{Marshal.GetLastWin32Error()}");
        }

        _view = MapViewOfFile(_mapping, 0x0002 /* FILE_MAP_WRITE */, 0, 0, UIntPtr.Zero);
        if (_view == IntPtr.Zero)
        {
            CloseHandle(_mapping);
            _mapping = IntPtr.Zero;
            throw new InvalidOperationException(
                $"MapViewOfFile({MapName}) 失败：{Marshal.GetLastWin32Error()}");
        }

        var header = (Header*)_view;
        header->magic = Magic;
        header->version = Version;
        header->format = 0; // BGRA
        header->latest_slot = -1;
        header->frame_index = 0;
        header->writer_alive_ms = 0;
    }

    /// <summary>解码线程调用。只在用户启用 OBS 插件输出时才会走到这里。</summary>
    public void Publish(DecodedFrame frame)
    {
        if (_view == IntPtr.Zero || _disposed) return;
        var w = frame.Width;
        var h = frame.Height;
        if (w < 2 || h < 2 || w > MaxWidth || h > MaxHeight) return;

        var stride = w * 4;
        var slotBytes = (long)stride * h;
        var slotIndex = (int)((_writeIndex + 1) % SlotCount);
        var slotOffset = HeaderSize + slotIndex * (SlotPrefix + slotBytes);

        var header = (Header*)_view;
        header->width = (uint)w;
        header->height = (uint)h;
        header->stride = (uint)stride;

        var slot = (Slot*)((byte*)_view + slotOffset);
        slot->seqlock++;
        slot->frame_index = _writeIndex + 1;
        slot->pts_us = frame.PtsUs;
        slot->width = (uint)w;
        slot->height = (uint)h;
        slot->stride = (uint)stride;

        _toBgra.Convert(
            frame, CamTransmitter.Decode.PixelFormat.Bgra,
            (nint)((byte*)_view + slotOffset + SlotPrefix), stride, w, h);

        slot->seqlock++;
        _writeIndex++;
        header->latest_slot = slotIndex;
        header->frame_index = _writeIndex;
        header->writer_alive_ms = Environment.TickCount64;
    }

    public void Stop()
    {
        if (_view != IntPtr.Zero)
        {
            UnmapViewOfFile(_view);
            _view = IntPtr.Zero;
        }
        if (_mapping != IntPtr.Zero)
        {
            CloseHandle(_mapping);
            _mapping = IntPtr.Zero;
        }
    }

    public void Dispose()
    {
        if (_disposed) return;
        _disposed = true;
        Stop();
        _toBgra.Dispose();
    }
}
