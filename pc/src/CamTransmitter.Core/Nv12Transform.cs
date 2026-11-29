using System.Numerics;
using System.Runtime.CompilerServices;

namespace CamTransmitter.Core;

/// <summary>
/// 画面方向（顺时针旋转 + 水平翻转）在 NV12 像素上的实现。
/// </summary>
/// <remarks>
/// <para>
/// <b>这是方向定义的唯一一份。</b> 界面上那个预览走的是 WPF 的 <c>LayoutTransform</c>
/// （GPU 合成、每帧零成本，见 <c>MainWindow.ApplyViewTransform</c>），发给虚拟摄像头的那一路
/// 走这里 —— 两边必须算出同一个角度，否则就会出现这个项目最防的那种谎：
/// <b>预览是正的、发出去的流是歪的</b>。所以 <see cref="Matrix"/> 供预览那侧取，
/// <see cref="Copy"/> 供发帧那侧用，两者的对应关系由 <c>ctprobe rotate</c> 逐像素断言。
/// </para>
/// <para>
/// <b><see cref="Map"/> 是那份定义的正式表述</b>，<see cref="Copy"/> 只是它的快速实现
/// （内层循环里不能再做方向判断）。改方向语义就改 <see cref="Map"/>，
/// <see cref="Copy"/> 里那两处「按 y 定目标列、按 x 定目标行」的推导跟着它对。
/// </para>
/// <para>
/// <b>半像素。</b> 矩阵那套是连续坐标：它把 <c>[0,w]×[0,h]</c> 这个框映射到
/// <c>[0,h]×[0,w]</c>，所以整幅平移了半像素。像素数组这边必须是双射，取的是
/// <c>X = h-1-y</c> 而不是 <c>h-y</c>。两者对同一张图的效果肉眼无差，但只有后者能用来算下标。
/// </para>
/// </remarks>
public static unsafe class Nv12Transform
{
    /// <summary>把角度规整到 <c>0 / 90 / 180 / 270</c>。非法值一律当不转。</summary>
    public static int Normalize(int rotation)
    {
        var r = rotation % 360;
        return r < 0 ? r + 360 : r;
    }

    /// <summary>90°/270° 会把宽高换个个儿。</summary>
    public static bool SwapsAxes(int rotation) => Normalize(rotation) is 90 or 270;

    /// <summary>旋转之后的目标尺寸。</summary>
    public static (int Width, int Height) RotatedSize(int srcWidth, int srcHeight, int rotation) =>
        SwapsAxes(rotation) ? (srcHeight, srcWidth) : (srcWidth, srcHeight);

    /// <summary>
    /// 线性部分（不含平移）。WPF 是行向量约定：<c>x' = x*M11 + y*M21</c>、
    /// <c>y' = x*M12 + y*M22</c>。平移不在这里 —— 那是布局系统特有的
    /// （<c>LayoutTransform</c> 要一个从原点起的框，镜像会把坐标压到负半轴）。
    /// </summary>
    /// <remarks>
    /// 净变换是 <b>R×Mirror</b>：先转，再在<b>目标空间</b>里左右对调。顺序不能反 ——
    /// 「水平翻转」是给看着屏幕的人读的标签，反过来做的话转 90° 时勾上它看到的是上下翻。
    /// <see cref="Copy"/> 里 <c>mirror</c> 也是最后一步生效，两边同一件事。
    /// </remarks>
    public static (double M11, double M12, double M21, double M22) Matrix(int rotation, bool mirror)
    {
        // 只有 0/±1 这几种取值，取整是为了不留下 6e-17 —— 那个数会被喂进 WPF 的
        // 布局系统，然后以「元素边缘差了半像素」的形式表现出来。
        var rad = Normalize(rotation) * Math.PI / 180.0;
        var c = Math.Round(Math.Cos(rad));
        var s = Math.Round(Math.Sin(rad));

        return (mirror ? -c : c, s, mirror ? s : -s, c);
    }

    /// <summary>
    /// 源像素 <c>(x,y)</c> 落到目标的哪个像素 <c>(X,Y)</c>。
    /// <paramref name="srcWidth"/> / <paramref name="srcHeight"/> 是<b>源</b>的尺寸。
    /// </summary>
    public static (int X, int Y) Map(int rotation, bool mirror,
                                     int srcWidth, int srcHeight, int x, int y)
    {
        var (px, py) = Normalize(rotation) switch
        {
            90 => (srcHeight - 1 - y, x),
            180 => (srcWidth - 1 - x, srcHeight - 1 - y),
            270 => (y, srcWidth - 1 - x),
            _ => (x, y),
        };

        if (mirror)
        {
            var (dstWidth, _) = RotatedSize(srcWidth, srcHeight, rotation);
            px = dstWidth - 1 - px;
        }

        return (px, py);
    }

    /// <summary>
    /// 把一帧 NV12 按 <paramref name="rotation"/> / <paramref name="mirror"/> 写进目标平面。
    ///
    /// 目标一律是<b>紧密</b>的：<paramref name="dstStride"/> == 目标宽度，UV 紧跟 Y 之后
    /// （<c>dstUv == dstY + dstStride * 目标高</c>）—— 这正是共享内存段契约要求的排布，
    /// 也是虚拟摄像头那侧读帧的前提。
    /// </summary>
    /// <remarks>
    /// 四个前提。违反了是花屏 / 越界，不是报错，所以调用方必须先自己校验：
    /// <list type="number">
    /// <item>源按各自的 <c>stride</c> 取行，两个平面的跨距都可以大于宽度（解码器的对齐
    ///   填充，1080 常常给 1088 那种）。<b>按行跨距走，绝不按「平面总字节数」算</b> ——
    ///   后者会把填充一起转进可视区。</item>
    /// <item>目标尺寸 == <see cref="RotatedSize"/>，且宽高都是偶数（NV12 的色度是 2×2 下采样）。</item>
    /// <item><paramref name="srcUvStride"/> 是偶数 —— UV 要被当成 2 字节一个单元来搬。</item>
    /// <item>目标的三个尺寸都装得下 —— 这里不做任何边界检查。</item>
    /// </list>
    /// </remarks>
    public static void Copy(nint srcY, int srcYStride, nint srcUv, int srcUvStride,
                            int srcWidth, int srcHeight,
                            nint dstY, nint dstUv, int dstStride,
                            int rotation, bool mirror)
    {
        var (dstWidth, dstHeight) = RotatedSize(srcWidth, srcHeight, rotation);

        // Y 平面：一个单元是一个像素（1 字节）。
        CopyPlane((byte*)srcY, srcYStride, srcWidth, srcHeight,
                  (byte*)dstY, dstStride, dstWidth, dstHeight, rotation, mirror);

        // ★ UV 是**交错**平面（U0V0 U1V1…），所以以 2 字节为一个单元、按半分辨率处理。
        //
        // 不这么做的话，任何「列反转」都会把 U 和 V 对调 —— 画面会变成错的颜色，
        // 而且因为亮度是对的，看起来像「白平衡坏了」而不是像旋转写错了。
        // 按单元走，U 和 V 就永远绑在同一个像素上。
        //
        // 90°/270° 同理：半分辨率的整平面转置正好对应 2×2 色度块的搬运，不需要重采样。
        CopyPlane((ushort*)srcUv, srcUvStride / 2, srcWidth / 2, srcHeight / 2,
                  (ushort*)dstUv, dstStride / 2, dstWidth / 2, dstHeight / 2, rotation, mirror);
    }

    /// <summary>
    /// 搬一个平面。<typeparamref name="T"/> 是「一个单元」：Y 平面用 <c>byte</c>、
    /// UV 平面用 <c>ushort</c>（交错对）。跨距都以单元计。
    /// </summary>
    private static void CopyPlane<T>(T* src, int srcStride, int srcWidth, int srcHeight,
                                     T* dst, int dstStride, int dstWidth, int dstHeight,
                                     int rotation, bool mirror)
        where T : unmanaged
    {
        var rot = Normalize(rotation);

        if (rot is 90 or 270)
        {
            CopyTransposed(src, srcStride, srcWidth, srcHeight,
                           dst, dstStride, rot, mirror);
            return;
        }

        // 0°/180°：整行地搬，宽度不变，所以只可能是行序反 + 行内反。
        //
        // 行内反转要不要做，看「180°」和「镜像」是否恰好一个成立 —— 两个都成立时
        // 它们互相抵消（转了 180° 再左右对调 = 上下对调）。
        var reverse = (rot == 180) != mirror;
        var bytesPerUnit = Unsafe.SizeOf<T>();

        for (var y = 0; y < srcHeight; y++)
        {
            var row = dst + (long)(rot == 180 ? srcHeight - 1 - y : y) * dstStride;

            Buffer.MemoryCopy(src + (long)y * srcStride, row,
                              (long)dstStride * bytesPerUnit, (long)srcWidth * bytesPerUnit);

            // Reverse 是按**单元**反的，所以 UV 那一路反的是 2 字节的对，不是单个字节。
            // 泛型 Span<T> 自带的那个实现是向量化的，比自己写逐字节循环快得多。
            if (reverse) new Span<T>(row, srcWidth).Reverse();
        }
    }

    /// <summary>
    /// 90°/270°：这是个转置（目标行由源列决定、目标列由源行决定），没法整行搬。
    /// </summary>
    /// <remarks>
    /// 转置天然是「读一行、散着写一列」：每写一个单元就换一条缓存行，而且只写一个
    /// 单元宽 —— 2880×2160 的一帧是 620 万个 Y 单元 + 310 万对 UV，全靠这种单字节
    /// 散写就是每秒上 GB 无效流量，正好和软解抢同一条解码线程（实测过，比下面这个
    /// 做法慢四倍）。
    ///
    /// 所以按 <b>4×4 个单元</b>一块来：一次读 4 个单元（Y 是一个 4 字节字、UV 是
    /// 4 个交错对共 8 字节），在寄存器里用移位/掩码把 4×4 转置开，再整字写回目标。
    /// 一次搬 4 个单元，store 的数量降到 1/4，而且都是整字写。
    /// </remarks>
    private static void CopyTransposed<T>(T* src, int srcStride, int srcWidth, int srcHeight,
                                          T* dst, int dstStride, int rot, bool mirror)
        where T : unmanaged
    {
        // 整块那一路要按「字」算位掩码，而字的类型得在编译期定下来：
        // 单元 1 字节（Y 平面）→ uint，2 字节（UV 平面）→ ulong。
        switch (Unsafe.SizeOf<T>())
        {
            case 1:
                // 一个「字」= 4 个单元：1 字节的单元 → 4 字节的 uint。
                CopyTransposedBlocks<byte, uint>((byte*)src, srcStride, srcWidth, srcHeight,
                                                 (byte*)dst, dstStride, rot, mirror);
                return;
            case 2:
                // 2 字节的单元（UV 的交错对）→ 8 字节的 ulong。
                CopyTransposedBlocks<ushort, ulong>((ushort*)src, srcStride, srcWidth, srcHeight,
                                                    (ushort*)dst, dstStride, rot, mirror);
                return;
            default:
                // 没有别的单元尺寸了。真出现就退化成逐单元搬（慢，但不会算错）。
                for (var y = 0; y < srcHeight; y++)
                {
                    for (var x = 0; x < srcWidth; x++)
                    {
                        var column = (rot == 90) != mirror ? srcHeight - 1 - y : y;
                        var row = rot == 90 ? x : srcWidth - 1 - x;
                        dst[(long)row * dstStride + column] = src[(long)y * srcStride + x];
                    }
                }

                return;
        }
    }

    /// <summary>
    /// 4×4 单元分块转置的实体。<typeparamref name="U"/> 是单元（Y 是 <c>byte</c>、
    /// UV 是 <c>ushort</c>），<typeparamref name="W"/> 是「字」= 4 个单元。
    /// </summary>
    /// <remarks>
    /// ★ <b>所有下标一律是 <typeparamref name="U"/> 单位</b>（和 <see cref="Copy"/> 的
    /// 契约一致），只在真正读/写的那一下转到 <typeparamref name="W"/> 上。
    /// 混着用就是灾难：按单元算的步进 × 字的指针 = 每行多走 4 倍的行跨距，
    /// 直接写到数组外面去（这个坑踩过一次，表现是 CLR 堆损坏）。
    /// </remarks>
    private static void CopyTransposedBlocks<U, W>(U* src, int srcStride, int srcWidth, int srcHeight,
                                                   U* dst, int dstStride, int rot, bool mirror)
        where U : unmanaged
        where W : unmanaged, IBinaryInteger<W>, IShiftOperators<W, int, W>
    {
        // 从 Map() 推出来的两种情形，合并成「目标列由 y 定 / 目标行沿 x 走」：
        //
        //   90°  不翻：目标列 = srcH-1-y，目标行 = x
        //   90°  翻转：目标列 = y，      目标行 = x
        //   270° 不翻：目标列 = y，      目标行 = srcW-1-x
        //   270° 翻转：目标列 = srcH-1-y，目标行 = srcW-1-x
        //
        // 也就是：目标列按 y 走时方向是「倒的」当且仅当「90° 与镜像恰好一个成立」；
        // 目标行的方向只由 90 / 270 决定。
        var colFromTop = (rot == 90) != mirror;
        var rowAscending = rot == 90;

        var bulkWidth = srcWidth & ~3;    // 能整块走的部分
        var bulkHeight = srcHeight & ~3;

        var masks = new Masks<W>();

        // ★ 两层分块，少一层都不行：
        //
        //   外层 64×64 的 tile 是**局部性**：一个 tile 的目标正好是 64 条缓存行、
        //   每条写满 64 个单元（一条线）。少了它，下面那层 4×4 就是「每碰一条目标
        //   缓存行只写 4 个字节，等再回来时它早被挤出去了」—— 实测比逐字节写还慢近一倍。
        //
        //   内层 4×4 是**吞吐**：一次读 4 个单元、整字写回，store 数量降到 1/4。
        //   tile 已经把那些目标行捂在 L1 里，所以这层怎么跳都不会掉出去。
        const int Tile = 64;

        for (var ty = 0; ty < bulkHeight; ty += Tile)
        {
            var yLimit = Math.Min(ty + Tile, bulkHeight);

            for (var tx = 0; tx < bulkWidth; tx += Tile)
            {
                var xLimit = Math.Min(tx + Tile, bulkWidth);

                for (var y0 = ty; y0 < yLimit; y0 += 4)
                {
                    // 这一小组源行落进目标的哪几列。★ 整字写要求列是升序的，所以
                    // 「列朝上」那一档干脆把源行倒着取（下面 rowA..rowD）—— 转置出来的字
                    // 天然就成了升序，不用再在字里倒一遍（在字里倒比换个读取顺序贵得多）。
                    var column = colFromTop ? srcHeight - 4 - y0 : y0;

                    var rowA = src + (long)(colFromTop ? y0 + 3 : y0) * srcStride;
                    var rowB = src + (long)(colFromTop ? y0 + 2 : y0 + 1) * srcStride;
                    var rowC = src + (long)(colFromTop ? y0 + 1 : y0 + 2) * srcStride;
                    var rowD = src + (long)(colFromTop ? y0 : y0 + 3) * srcStride;

                    for (var x0 = tx; x0 < xLimit; x0 += 4)
                    {
                        // 一行一个字。目标行由源列定，两头的行号都从 x 换算。
                        var out0 = dst + (long)(rowAscending ? x0 : srcWidth - 1 - x0) * dstStride + column;
                        var out1 = dst + (long)(rowAscending ? x0 + 1 : srcWidth - 2 - x0) * dstStride + column;
                        var out2 = dst + (long)(rowAscending ? x0 + 2 : srcWidth - 3 - x0) * dstStride + column;
                        var out3 = dst + (long)(rowAscending ? x0 + 3 : srcWidth - 4 - x0) * dstStride + column;

                        // 4 个输出字 ↔ 源列的顺序是 0、2、1、3 —— 这是那个转置公式自带的，
                        // 不是笔误（见 Transpose4 里的推演）。
                        Transpose4((W*)(rowA + x0), (W*)(rowB + x0), (W*)(rowC + x0), (W*)(rowD + x0),
                                   (W*)out0, (W*)out2, (W*)out1, (W*)out3, in masks);
                    }
                }
            }
        }

        // 余数条：宽/高不是 4 的倍数时剩下的最右 1–3 列和最下 1–3 行。
        // 一共几千个单元，逐单元搬不影响任何东西。
        for (var y = bulkHeight; y < srcHeight; y++)
        {
            for (var x = 0; x < srcWidth; x++)
                OneUnit(src, srcStride, srcHeight, dst, dstStride, srcWidth, x, y,
                        colFromTop, rowAscending);
        }

        for (var y = 0; y < bulkHeight; y++)
        {
            for (var x = bulkWidth; x < srcWidth; x++)
                OneUnit(src, srcStride, srcHeight, dst, dstStride, srcWidth, x, y,
                        colFromTop, rowAscending);
        }
    }

    /// <summary>余数用的单单元搬运。下标换算和整块那条路是同一套。</summary>
    private static void OneUnit<T>(T* src, int srcStride, int srcHeight,
                                   T* dst, int dstStride, int srcWidth,
                                   int x, int y, bool colFromTop, bool rowAscending)
        where T : unmanaged
    {
        var column = colFromTop ? srcHeight - 1 - y : y;
        var row = rowAscending ? x : srcWidth - 1 - x;
        dst[(long)row * dstStride + column] = src[(long)y * srcStride + x];
    }

    /// <summary>
    /// 4×4 个单元的转置。<typeparamref name="W"/> 是「一个字」：Y 平面是 <c>uint</c>
    /// （4 个单元 = 4 个像素），UV 平面是 <c>ulong</c>（4 个单元 = 4 个交错对）。
    /// </summary>
    /// <remarks>
    /// 推演（以字节为例，字的 4 个字节从低到高是同一行里相邻的 4 个单元；
    /// 掩码都只写低 32 位，16 位的单元同理把位数乘 2）：
    /// <code>
    ///   a=[a0 a1 a2 a3] b=[b0 b1 b2 b3] c=[c0 c1 c2 c3] d=[d0 d1 d2 d3]
    ///   t0 = (a&amp;00FF00FF) | ((b&amp;00FF00FF)&lt;&lt;8)         = [a0 b0 a2 b2]
    ///   t1 = ((a&gt;&gt;8)&amp;00FF00FF) | (((b&gt;&gt;8)&amp;00FF00FF)&lt;&lt;8)  = [a1 b1 a3 b3]
    ///   （t2/t3 同理，换成 c/d）
    ///   o0 = (t0&amp;0000FFFF) | (t2&lt;&lt;16)        = [a0 b0 c0 d0]   ← 第 0 列，自上而下
    ///   o1 = ((t0&gt;&gt;16)&amp;FFFF) | (t2&amp;FFFF0000)   = [a2 b2 c2 d2]   ← 第 2 列
    ///   o2 = (t1&amp;0000FFFF) | (t3&lt;&lt;16)        = [a1 b1 c1 d1]   ← 第 1 列
    ///   o3 = ((t1&gt;&gt;16)&amp;FFFF) | (t3&amp;FFFF0000)   = [a3 b3 c3 d3]   ← 第 3 列
    /// </code>
    /// 三处容易踩：
    /// <list type="bullet">
    /// <item><b>o1 是第 2 列、o2 是第 1 列</b>——顺序不是 0,1,2,3。</item>
    /// <item>t1/t3 里 b、d 那一项必须<b>先 &amp; 偶数掩码再左移</b>。写成
    ///   <c>(b &gt;&gt; 8) &amp; 0xFF00FF00</c> 取到的是 <c>b2</c> 不是 <c>b1</c>，
    ///   表现是每个字里第 1、3 个单元串到隔壁列去（踩过）。</item>
    /// <item>掩码的位数随单元宽度走（字节 8 位、交错对 16 位），所以整套按字宽算出来，
    ///   不写死。</item>
    /// </list>
    /// </remarks>
    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private static void Transpose4<W>(W* a, W* b, W* c, W* d,
                                      W* o0, W* o1, W* o2, W* o3, in Masks<W> m)
        where W : unmanaged, IBinaryInteger<W>, IShiftOperators<W, int, W>
    {
        var shift = m.Shift;

        var x = Unsafe.ReadUnaligned<W>(a);
        var y = Unsafe.ReadUnaligned<W>(b);
        var z = Unsafe.ReadUnaligned<W>(c);
        var w = Unsafe.ReadUnaligned<W>(d);

        var t0 = (x & m.Even) | ((y & m.Even) << shift);
        var t1 = ((x >> shift) & m.Even) | (((y >> shift) & m.Even) << shift);
        var t2 = (z & m.Even) | ((w & m.Even) << shift);
        var t3 = ((z >> shift) & m.Even) | (((w >> shift) & m.Even) << shift);

        Unsafe.WriteUnaligned(o0, (t0 & m.Low) | (t2 << (2 * shift)));
        Unsafe.WriteUnaligned(o1, ((t0 >> (2 * shift)) & m.Low) | (t2 & m.High));
        Unsafe.WriteUnaligned(o2, (t1 & m.Low) | (t3 << (2 * shift)));
        Unsafe.WriteUnaligned(o3, ((t1 >> (2 * shift)) & m.Low) | (t3 & m.High));
    }

    /// <summary>
    /// <see cref="Transpose4"/> 用的位掩码，按字的类型算一次、循环里复用
    /// （每个块都重算一遍泛型移位是实打实的开销，实测差了将近一倍）。
    /// </summary>
    private readonly struct Masks<W>
        where W : unmanaged, IBinaryInteger<W>, IShiftOperators<W, int, W>
    {
        public Masks()
        {
            // 一个字的位宽分成 4 个单元，所以单元位数 = 字宽 / 4：uint → 8、ulong → 16。
            Shift = Unsafe.SizeOf<W>() * 2;

            // 「隔一个单元取一个」= 偶数号单元。
            var lane = (W.One << Shift) - W.One;          // 0xFF / 0xFFFF
            Even = lane | (lane << (2 * Shift));          // 0x00FF00FF / 0x0000FFFF0000FFFF
            Low = (W.One << (2 * Shift)) - W.One;         // 0x0000FFFF / 0xFFFFFFFF
            High = Low << (2 * Shift);
        }

        public int Shift { get; }

        public W Even { get; }

        public W Low { get; }

        public W High { get; }
    }
}
