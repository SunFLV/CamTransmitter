namespace CamTransmitter.Core;

/// <summary>
/// 虚拟摄像头「该声明成多大、多少帧」这件事的算法。
/// </summary>
/// <remarks>
/// <para>
/// 用户定的规矩：<b>尺寸跟着旋转之后的画面走</b>（不缩放、不加黑边）、
/// <b>帧率完全跟着手机流</b>（不封顶）。所以这里只做两件事：把角度算进宽高、
/// 把宽高抹成偶数。别的判断（上限、默认值）都在原生侧，见下。
/// </para>
/// <para>
/// <b>为什么抹偶数。</b> NV12 的色度是 2×2 下采样，奇数宽高根本表示不了。原生侧
/// <c>VcamConfig::NormalizeGeometry</c> 也会抹一遍 —— 这里先抹是为了让「我写进去的值」
/// 和「对面读回来的值」天然一致，否则读回校验会天天报假警。
/// </para>
/// <para>
/// <b>这里不做上限判断。</b> 上限在原生侧（<c>Common.h</c> 的 kMaxWidth/kMaxHeight/kMaxFps），
/// 而且**上限就是共享段的字节数**。这里悄悄夹一下的话，就会变成「写进去 2160×2880、
/// 读回来 1920×1080、谁都不吭声」—— 那正是这个项目一路上最防的谎。
/// 夹是原生侧的事，发现被夹是调用方读回校验的事。
/// </para>
/// </remarks>
public static class VcamGeometry
{
    /// <summary>
    /// 手机推 <paramref name="streamWidth"/>×<paramref name="streamHeight"/>@<paramref name="fps"/>，
    /// 画面方向是 <paramref name="rotation"/> / <paramref name="mirror"/> 时，
    /// 虚拟摄像头该声明成多大。
    /// </summary>
    /// <remarks>
    /// <paramref name="mirror"/> 换不了尺寸，放在参数里只是为了让调用点看起来完整
    /// （方向那一路要一起想到，漏了就会出现「预览翻了、相机没翻」）。它不参与计算。
    /// </remarks>
    /// <param name="fps">
    /// 手机流当前的帧率，原样透传。<b>调用方要保证它是正的</b> —— 0 在这里没有意义，
    /// 原生侧会把 0 当成「没配置」用默认值，而这里没法替它猜。
    /// </param>
    public static (int Width, int Height, int Fps) For(
        int streamWidth, int streamHeight, int fps, int rotation, bool mirror = false)
    {
        _ = mirror;

        var (width, height) = Nv12Transform.RotatedSize(streamWidth, streamHeight, rotation);

        // 抹成偶数，和 VcamConfig::NormalizeGeometry 同一条规则。
        width &= ~1;
        height &= ~1;

        return (width, height, fps);
    }
}
