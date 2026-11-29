namespace CamTransmitter.Core;

/// <summary>
/// H.264 字节流转换：Annex-B ↔ AVCC，以及 AVCDecoderConfigurationRecord 的构造。
///
/// 手机发来的视频包和 `csd` 都是 MediaCodec 原样的 Annex-B；FLV 的 AVC 载荷要求
/// AVCC（每个 NAL 前面 4 字节大端长度）。这段只在 PC 的 OBS 出口写线程上跑，
/// 不碰解码线程。
/// </summary>
public static class H264Util
{
    private const int NalSps = 7;
    private const int NalPps = 8;
    private const int NalAud = 9;
    private const int MaxSpsPps = 31;

    /// <summary>
    /// 从手机发来的配置包（SPS/PPS Annex-B，或已经是 AVCC record）构造 FLV 用的
    /// AVCDecoderConfigurationRecord。认不出来返回 null。
    /// </summary>
    public static byte[]? BuildConfigRecord(ReadOnlySpan<byte> csd)
    {
        if (csd.Length == 0) return null;

        // 已经是 AVCDecoderConfigurationRecord：解析后重建，保证 lengthSizeMinusOne=3。
        if (csd.Length >= 7 && csd[0] == 1 && (csd[5] & 0x03) == 3)
        {
            var parsed = ParseRecord(csd);
            if (parsed is { } record && record.Sps.Count > 0 && record.Pps.Count > 0)
            {
                return BuildRecord(record.Sps, record.Pps);
            }
        }

        var nals = SplitAnnexB(csd) ?? SplitAvcc(csd);
        if (nals is null) return null;

        var sps = nals.Where(n => NalType(n) == NalSps).ToList();
        var pps = nals.Where(n => NalType(n) == NalPps).ToList();
        if (sps.Count == 0 || pps.Count == 0) return null;
        return BuildRecord(sps, pps);
    }

    /// <summary>Annex-B 视频帧 → AVCC；AUD 丢掉。输入不是合法 H.264 时返回 null。</summary>
    public static byte[]? AnnexBToAvcc(ReadOnlySpan<byte> data)
    {
        if (data.Length == 0) return null;

        var nals = SplitAnnexB(data) ?? SplitAvcc(data);
        if (nals is null) return null;

        var kept = new List<byte[]>(nals.Count);
        var total = 0;
        foreach (var nal in nals)
        {
            if (nal.Length == 0 || NalType(nal) == NalAud) continue;
            kept.Add(nal);
            total += 4 + nal.Length;
        }
        if (kept.Count == 0) return null;

        var output = new byte[total];
        var pos = 0;
        foreach (var nal in kept)
        {
            output[pos] = (byte)((nal.Length >> 24) & 0xFF);
            output[pos + 1] = (byte)((nal.Length >> 16) & 0xFF);
            output[pos + 2] = (byte)((nal.Length >> 8) & 0xFF);
            output[pos + 3] = (byte)(nal.Length & 0xFF);
            pos += 4;
            nal.CopyTo(output, pos);
            pos += nal.Length;
        }
        return output;
    }

    private static byte[]? BuildRecord(List<byte[]> sps, List<byte[]> pps)
    {
        var first = sps.FirstOrDefault(n => n.Length >= 4 && NalType(n) == NalSps);
        if (first is null) return null;

        var numSps = Math.Min(sps.Count, MaxSpsPps);
        var numPps = Math.Min(pps.Count, MaxSpsPps);

        using var output = new MemoryStream(64);
        output.WriteByte(0x01);                 // configurationVersion
        output.WriteByte(first[1]);             // AVCProfileIndication
        output.WriteByte(first[2]);             // profile_compatibility
        output.WriteByte(first[3]);             // AVCLevelIndication
        output.WriteByte(0xFF);                 // 6 位保留 + lengthSizeMinusOne=3
        output.WriteByte((byte)(0xE0 | numSps)); // 3 位保留 + SPS 数量

        for (var i = 0; i < numSps; i++)
        {
            WriteU16(output, sps[i].Length);
            output.Write(sps[i]);
        }

        // PPS 数量是完整 1 字节，没有 3 位保留位。
        output.WriteByte((byte)numPps);
        for (var i = 0; i < numPps; i++)
        {
            WriteU16(output, pps[i].Length);
            output.Write(pps[i]);
        }

        // High profile 的扩展：4:2:0 8-bit，无 SPS extension。
        var profile = first[1];
        if (profile is 100 or 110 or 122 or 144)
        {
            output.WriteByte(0xFD);
            output.WriteByte(0xF8);
            output.WriteByte(0xF8);
            output.WriteByte(0x00);
        }

        return output.ToArray();
    }

    private static (List<byte[]> Sps, List<byte[]> Pps)? ParseRecord(ReadOnlySpan<byte> csd)
    {
        var pos = 6;
        var numSps = csd[5] & 0x1F;
        if (numSps <= 0) return null;

        var sps = new List<byte[]>(numSps);
        for (var i = 0; i < numSps; i++)
        {
            if (pos + 2 > csd.Length) return null;
            var len = (csd[pos] << 8) | csd[pos + 1];
            pos += 2;
            if (len <= 0 || pos + len > csd.Length) return null;
            sps.Add(csd.Slice(pos, len).ToArray());
            pos += len;
        }

        if (pos >= csd.Length) return null;
        var numPps = csd[pos++];
        if (numPps <= 0) return null;

        var pps = new List<byte[]>(numPps);
        for (var i = 0; i < numPps; i++)
        {
            if (pos + 2 > csd.Length) return null;
            var len = (csd[pos] << 8) | csd[pos + 1];
            pos += 2;
            if (len <= 0 || pos + len > csd.Length) return null;
            pps.Add(csd.Slice(pos, len).ToArray());
            pos += len;
        }

        return (sps, pps);
    }

    private static int NalType(byte[] nal) => nal.Length == 0 ? -1 : nal[0] & 0x1F;

    /// <summary>按 00 00 01 切 Annex-B；4 字节起始码会在第二个字节处命中，不需要偏移修正。</summary>
    private static List<byte[]>? SplitAnnexB(ReadOnlySpan<byte> data)
    {
        var found = false;
        for (var i = 0; i + 2 < data.Length; i++)
        {
            if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1)
            {
                found = true;
                break;
            }
        }
        if (!found) return null;

        var output = new List<byte[]>();
        var start = -1;
        var p = 0;
        while (p + 2 < data.Length)
        {
            if (data[p] == 0 && data[p + 1] == 0 && data[p + 2] == 1)
            {
                if (start >= 0) AddTrimmed(data, start, p, output);
                p += 3;
                start = p;
            }
            else
            {
                p++;
            }
        }
        if (start >= 0) AddTrimmed(data, start, data.Length, output);
        return output;
    }

    private static void AddTrimmed(ReadOnlySpan<byte> data, int start, int end, List<byte[]> output)
    {
        var e = end;
        while (e > start && data[e - 1] == 0) e--;
        if (e > start) output.Add(data.Slice(start, e - start).ToArray());
    }

    private static List<byte[]>? SplitAvcc(ReadOnlySpan<byte> data)
    {
        var pos = 0;
        var output = new List<byte[]>();
        while (pos + 4 <= data.Length)
        {
            var len = (data[pos] << 24) | (data[pos + 1] << 16) | (data[pos + 2] << 8) | data[pos + 3];
            pos += 4;
            if (len <= 0 || pos + len > data.Length) return null;
            output.Add(data.Slice(pos, len).ToArray());
            pos += len;
        }
        return pos == data.Length ? output : null;
    }

    private static void WriteU16(Stream output, int value)
    {
        output.WriteByte((byte)((value >> 8) & 0xFF));
        output.WriteByte((byte)(value & 0xFF));
    }
}
