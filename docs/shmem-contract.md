# 共享内存契约 v1

PC 端「解码完的 NV12 帧」如何交给两个虚拟摄像头 DLL。

**一套契约，三个实现**：C# 写方一个，C++ 读方两个（DirectShow 滤镜、MF 源）。
之所以能共用，是因为这两个读方要的是同一件事 —— *给我最新的 NV12 帧，没有就给上一帧*。

```
   MF 源 (Frame Server, session 0)          DirectShow 滤镜 (消费进程内)
   ShmemFrameSource ──建段 + 读──┐          ShmemFrameSource ──建段 + 读──┐
   （同一个文件、同一段逻辑）      │          （同一个文件、同一段逻辑）    │
                                 ▼                                        ▼
              Global\CamTransmitter.VCam.v1            Local\CamTransmitter.VCam.v1
                     (3 槽 seqlock)                          (3 槽 seqlock)
                                 │                                        │
                                 └──────────────┬─────────────────────────┘
                                                ▼
                              CamTransmitter.Core (C#, 用户会话)
                              SharedMemoryWriter ──写──▶ 两个命名空间**都试**
```

**两个后端各占一个命名空间，布局一条不差。** 哪个后端装着，段就在哪个命名空间里；
写方不做这个判断，它**先试 `Global\` 再试 `Local\`**（见 1）。两个后端同时装着也不行 ——
`vcamctl register` 会把另一个卸掉，理由见 [dshow-backend.md](dshow-backend.md) §5。

**「段是写方建的」这句话在 2026-10-12 被推翻了**，改成了读方建。
原因见 5.0 —— 简单说：`Global\` 对象只有建的时候要特权，而那个特权 PC 客户端没有。

传的是**未压缩 NV12**：FFmpeg 和 MF 的 H.264 解码器都原生吐 NV12，两个 DLL 也都收 NV12，
热路径上省掉一次色彩转换。1080p30 的 NV12 ≈ 3 MB/帧 ≈ 93 MB/s，纯内存拷贝，没有压力。

---

## 1. 命名

**两个命名空间，名字一样，只有前缀不同：**

| | MF 那侧（`CamTransmitterVcamSource.dll`） | DShow 那侧（`CamTransmitterVcamDshow.dll`） |
|---|---|---|
| 共享内存段 | `Global\CamTransmitter.VCam.v1` | `Local\CamTransmitter.VCam.v1` |
| 帧就绪事件 | `<段名>.FrameReady` | `<段名>.FrameReady` |
| 写方存活事件 | `<段名>.WriterAlive` | `<段名>.WriterAlive` |
| 谁建 | **MF 源**建（读方） | **滤镜**建（读方） |
| 写方 | 打开 | 打开 |

（常量在 `ShmemFrameSource.h`：`kMfSectionName` / `kDshowSectionName`。）

**为什么 MF 那侧必须用 `Global\`、不能用 `Local\`**：MF 源 DLL 跑在
**session 0 的 svchost（Frame Server）** 里，和用户会话不在同一个命名空间。
用 `Local\` 的典型症状就是 DLL 里 `OpenFileMapping` 一直返回 `ERROR_FILE_NOT_FOUND`，
而写方那边一切正常。

**为什么 DShow 那侧反而只能用 `Local\`**：滤镜跑在**消费进程内**（OBS / Chrome /
ffplay），那是普通交互用户，甚至可能是 AppContainer —— **它没有
`SeCreateGlobalPrivilege`**，`Global\` 段它建不出来。`Local\` 是同一个会话内的命名空间，
写方（PC 客户端）和消费应用在同一个交互会话里，够用。

**这三个对象都由读方创建，写方只负责打开**（`OpenFileMapping` / `OpenEvent`）。
为什么必须是这个方向，见 5.0 —— 那不是风格选择，是 `Global\` 的硬约束。

**写方按 `Global\` → `Local\` 的顺序试**，并把实际用上的那个名字写进日志：
先试 `Global\` 是因为 MF 那侧（Win11 上的原生后端）是推荐的组合；试不到就落到 `Local\`。
两个都失败是常态（**没人打开摄像头时两个段都不存在**），不是错误，见第 3 节。

段名可以被环境变量 `CAMTRANSMITTER_VCAM_SHMEM` 覆盖，事件名跟着段名走
（`<段名>.FrameReady`）。**这个口子只给自检用**：`ctprobe vcam` 和
`vcamctl dshow-selftest` 都是在用户会话里直接驱动 DLL 的，两边都是同一个非提权用户，
谁也没有 `SeCreateGlobalPrivilege`，只能退到 `Local\` 下的名字去验**布局**。
真机上那个变量永远是空的。

`v1` 是契约版本号，**改了布局就改这个后缀**，新旧版本可以并存、互不干扰。

---

## 2. 布局

### 2.1 头（64 字节，64 字节对齐）

```
off  size  field
0    4     magic          'CTSM' = 0x4D534354（小端读到的是 "MSC T" → 见下）
4    4     version        = 1
8    4     width
12   4     height
16   4     stride         NV12 里 Y 平面的行跨距**字节数**；UV 平面 stride 相同
20   4     format         0 = NV12   1 = BGRA
24   4     fps            建段那侧（读方，按自己的媒体类型）声明的帧率，写方只拿来参考
28   4     state          0 = 未启动  1 = 运行中  2 = 出错。建段时是 1，写方退出时置 0
32   4     flags          bit0 = 至少发布过一帧
36   4     reserved       0
40   8     frameIndex     写方每发布一帧 +1，从 1 开始
48   8     ptsUs
56   8     headerSeqlock  建立头时的「正在写」标记，见下
```

`magic` 的字节序容易搞错：记忆方式是**在内存里按顺序写下 'C','T','S','M' 四个字节**，
于是小端 u32 读出来是 `0x4D534354`。两边都用这个常量比对，别一边写字符串一边写整数。

**段的尺寸在 `CreateFileMapping` 那一刻就定死了，头里的几何却可以改。**

这是刻意的分工，来自一条硬约束：段的字节数改不了，而几何随时可能因为配置（
`%ProgramData%\CamTransmitter\vcamrc`）而变。所以：

- **段的尺寸恒等于编译期的上限** —— `kMaxWidth × kMaxHeight` = 4096×4096 的紧密 NV12，
  即 `RequiredSectionBytes()` = `64 + 3 * (32 + 4096*4096*3/2)` 向上对齐到 64
  = **75,497,664 字节**（约 72 MB，见 `Common.h`）。和配置无关，配 640×360 也是这么大。
  ⚠️ 外部工具量到的会比这个大：**系统会把段补到 4 KB 边界**，所以
  `VirtualQuery` 的 `RegionSize`、以及 DLL 日志里那句「视图 N 字节」报的都是 **75,501,568**。
  （改上限之前是 1920×1080：申请 9,331,392，量到 9,334,784 —— 差的就是这个补齐。）
- **头里的 `width/height/stride` 是「生效尺寸」**，可以小于上限。建段时写一次，
  **接管一个已存在的段时也重写**（读方换了配置、或者上一个实例是别的配置开的）
- **写方每帧重读头里的几何**（`SharedMemoryWriter.RefreshGeometry`），据此算槽偏移；
  头里说的尺寸和这一帧对不上就整帧丢掉。写方**不读配置文件** —— 两边都读配置的话，
  一旦路径或权限出岔子导致两边理解不一致，表现就是「什么都不报，就是没画面」。
  头是唯一权威

`headerSeqlock` 就是保护这件事的：**写头的时候它是奇数**，把「头正在被改」这个窗口挡住。
写方 `OpenFileMapping` 之后先查 `magic`/`version`，值不对就是撞上了这个窗口，
安静退回去重试；每帧读几何时同样两头夹一次（见第 3 节）。

段永远按上限开，所以**接管一个已存在的段永远是安全的**（不论它是哪个配置开的）；
万一碰到比上限还小的段（老版本 DLL 留下的），读方会按段实际大小把几何缩下去并记一行日志，
画面变成左上角一块 + 其余留黑 —— 不崩，也不静默。

⚠️ **上限改过之后，升级要按这个顺序做**（2026-10-13：1920×1080 → 4096×4096）。
段的大小在创建那一刻定死，而**旧段还活着的唯一原因常常是 PC 端应用还开着**
（`SharedMemoryWriter.TryOpen` 之后不再关那个 mapping 视图）。所以换上新 DLL 之后，
新实例会**接管到那个旧的 9.3 MB 段**，判「装不下」，然后按
`FitGeometryToSection` 静默缩水（有日志，但只有重开相机才会好）。
正确做法：**停摄像头 → 完全退出 PC 端应用 → 重开**，让新 DLL 建出新的段。
**绝对不要**在会话中途去关写方的 `_vcam` 逼旧段消失 —— 解码线程正用着那个视图，
那是 use-after-unmap。

### 2.2 帧槽

头后面紧接 **3 个**帧槽。每个槽是 `32 字节前缀 + 像素数据`：

```
off  size  field
0    8     slotSeqlock   偶数 = 稳定，奇数 = 正在被写
8    8     frameIndex    这一槽里装的是第几帧
16   8     ptsUs
24   4     width         冗余存一份，用来确认这槽和头里的配置是同一代
28   4     reserved      0
32   N     pixelData     N = stride * height * 3 / 2   (NV12)
                            = stride * height * 4       (BGRA)
```

段总大小 = `64 + 3 * (32 + N)`，向上对齐到 64 字节。

**但 `N` 取的是上限（4096×4096），不是头里那个生效尺寸** —— 见 2.1。写方算槽偏移时
也必须用「段实际大小 → 每槽预算」这条路反推（`ShmemFrameSource::FitGeometryToSection`），
不能直接拿头里的 `width/height` 去算，否则段比几何小的时候会写出界。

**NV12 排布**：先是 `stride * height` 字节的 Y，紧接着是 `stride * height / 2` 字节的 UV
交错平面（U0 V0 U1 V1 …）。`height` 是偶数，`stride` 是 Y 的行字节数
（可能 > width，硬件解码器常常会对齐到 16/32/64 —— **读方必须按 stride 逐行拷，不能当成连续 buffer**）。

### 2.3 为什么槽前缀里要再存一份 frameIndex

读方要「从 3 个槽里挑最新的那个完整帧」。
如果只看头里的 `frameIndex`，读完它到挑槽之间写方又推进了，就会挑错。
把 `frameIndex` 放进槽里，和 `slotSeqlock` 配对，才能保证
「我读到的帧号」和「我读到的像素」是同一帧。

---

## 3. 写方（C#，`SharedMemoryWriter`）—— 打开方

段和事件**不是它建的**（见 5.0），它只打开：

```
打开():
    h = OpenFileMapping(FILE_MAP_ALL_ACCESS, sectionName)
    if (!h) return 还没好                    // ERROR_FILE_NOT_FOUND = 段还没生出来，常态
    view = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, 0)
    读段头 → 拿 width/height/stride         // ★ 几何尺寸由段（也就是读方）说了算
    if (magic != 'CTSM' || version != 1)     // 段刚建、头还没写完 —— 这条路走得到
        UnmapViewOfFile(view); CloseHandle(h); return 还没好
    frameReady  = OpenEvent(EVENT_MODIFY_STATE, "<段名>.FrameReady")
    writerAlive = OpenEvent(EVENT_MODIFY_STATE, "<段名>.WriterAlive")
```

**打开失败不是错误，是常态**：段只在「有人在用这个摄像头」的期间存在。所以调用方
（PC 客户端）拿到的接口是「试一次，失败就过一会儿再来」，而不是「打开或抛异常」。

```
发布一帧(Y, Ystride, UV, UVstride, srcW, srcH, rotation, mirror, ptsUs):
    // 先重读头里的几何（headerSeqlock 两头夹一次）——
    // 读方可能刚重写了头（换了配置、或者接管了旧段），不重读就会按旧偏移写
    w, h, stride = 读头(); 若头正在被写 → 这一帧不发
    (wantW, wantH) = 旋转后的尺寸(srcW, srcH, rotation)   // 90/270 换宽高，见下
    if (wantW != w || wantH != h) → 丢帧并吼一次
    slot = (frameIndex % 3)
    p    = slotPtr(slot)

    Interlocked.Increment(ref p->slotSeqlock)     // 变奇数：告诉读方别信
    Volatile.Write(ref p->frameIndex, frameIndex)
    Volatile.Write(ref p->ptsUs, ptsUs)
    Volatile.Write(ref p->width, wantW)
    // 头里的几何**不在这里改**：只有读方建段/接管时才重写它，写方只是跟着走。
    // 这正是消灭「两边各读一份配置、读岔了谁也不报」那个失败模式的做法（见 2.1）。
    if (rotation == 0 && !mirror)
        逐行 memcpy(p->pixelData, Y, UV, …)       // ★ 最快的路，一字节都不多碰
    else
        置换(p->pixelData, Y, UV, srcW, srcH, rotation, mirror)   // ★ 折进这次拷贝，不另走一趟
    Interlocked.Increment(ref p->slotSeqlock)     // 变偶数：这槽可用了

    Interlocked.Increment(ref hdr->frameIndex)
    Volatile.Write(ref hdr->ptsUs, ptsUs)
    hdr->flags |= 1
    SetEvent(frameReadyEvent)
```

要点：

- **几何每帧重读，不是 `TryOpen` 时读一次。** 头是可以被改的（见 2.1），
  只在打开时读一次的话，读方重写头之后写方会一直按旧几何写 —— 而旧几何算出来的槽偏移
  可能已经越界。重读本身很便宜：正常路径就是几次内存读，几何真变了才做一次
  `VirtualQuery` 确认段装得下
- `memcpy` 期间 seqlock 是奇数，读方会跳过这一槽。**不要**用 `MemoryBarrier` 偷懒省掉两次递增
- **逐行拷，不是一次 `memcpy` 拉倒。** 目标一侧是紧密的（`stride == width`，读方建段时
  就是这么写的），而源一侧的行跨距常常大于 width（硬解码器对齐到 16/32/64）。
  照搬 srcStride\*height\*3/2 个字节会把整个画面斜切
- **两个平面分开给指针，不要假定 UV 接在 Y 后面。** 解码器给的两片中间常常隔着对齐填充：
  FFmpeg 默认分配器把 Y 之后按 32 对齐，1080 的帧 UV 起点是 `linesize * 1088` 而不是
  `linesize * 1080`。写方只有在「stride 相同**且** UV 正好接在 Y 后面」时才走一次
  `memcpy` 的快路，否则按行拷两个平面
- 事件用**自动重置**（auto-reset）而不是手动重置：多个读方时自动重置会让其中一个醒来，
  手动重置要读方自己 ResetEvent，容易漏
- 写方每 1 秒 `SetEvent(WriterAlive)` 一次，读方靠它区分「写方挂了」和「暂时没新帧」
- ★ **画面旋转/镜像是在这一侧做的，折进上面那次槽拷贝里**（`Nv12Transform.Copy`）。
  所以头里的几何是**旋转之后**的尺寸：手机竖着推 2880×2160、本机转 90° 时，
  这里声明的是 2160×2880。对得上的前提是**读方也按旋转后的尺寸声明它的媒体类型**
  —— 由 `vcamctl geometry`（写 `%ProgramData%\CamTransmitter\vcamrc`）那条链条保证，
  见 PC 端 `VcamGeometry.For`。两边对不上的表现依旧是老样子：整帧丢、画面停在上一帧。
  置换比 memcpy 慢，seqlock 的奇数窗口因此变长（读方 8 次重试的余量变小）——
  这是选择「折进拷贝」而不是「先转进临时缓冲再拷」的原因，也是它必须分块做的原因

---

## 4. 读方（C++，两个 DLL 共用同一段逻辑）

**两个读方是同一份实现**：`ShmemFrameSource.cpp` 同时编进 MF 那个和 DShow 那个 DLL
（`vcxproj` 里直接编译源文件，不是各写一份）。两个后端因此**不可能在布局上漂开** ——
包括下面的 seqlock 重试次数、stride 逐行拷、100 ms 超时这些细节。

**这一段读方还多一个职责：建段和两个事件**（见 5.0 和 1）。所以 `Initialize` 里先有一步
「打开或创建」，之后才是下面这个热路径。建完之后**写方那边可能还没连上** ——
段生出来了不代表有人在写，那就走 4.1 的兜底。

```
取最新帧(out buf):
    // 1. 等事件，带上超时
    wait = WaitForSingleObject(frameReadyEvent, 100ms)

    // 2. 挑最新的完整槽
    best = -1; bestFrame = -1
    for slot in 0..2:
        s1 = VolatileRead(p[slot].slotSeqlock)
        if (s1 & 1) continue                      // 正在写，跳过
        idx = VolatileRead(p[slot].frameIndex)
        s2 = VolatileRead(p[slot].slotSeqlock)
        if (s1 != s2) continue                    // 读的过程中被写了，跳过
        if (idx > bestFrame) { bestFrame = idx; best = slot }

    // 3. 没有可用槽，或者没有新帧 → 重用上一帧
    if (best < 0 || bestFrame == lastFrameIndex):
        return lastFrame                          // ★ 不是返回黑帧

    // 4. 拷出来，尾部长再验一次
    for attempt in 0..8:
        s1 = VolatileRead(p[best].slotSeqlock)
        if (s1 & 1) continue
        memcpy(buf, p[best].pixelData, N)         // 按 stride 逐行拷
        s2 = VolatileRead(p[best].slotSeqlock)
        if (s1 == s2) { lastFrame = buf; lastFrameIndex = bestFrame; return buf }

    return lastFrame                              // 重试 8 次还撕裂，就再用上一帧
```

### 4.1 超时用 100 ms，而且**重复上一帧**，不是黑帧

这是整个契约里最要命的一条。写方是 30 fps（33 ms 一帧），100 ms 没等到说明：

- 手机断流了，或者
- PC 端在重配编码器（会停 100~300 ms）

这两种情况下读方**必须继续吐上一帧**。吐黑帧的话，用户在 Zoom 里看到的是一秒一闪的黑屏；
完全不吐帧更糟 —— 消费端（Zoom/Teams）会认为设备失效，直接把自己切到「无摄像头」状态。
手机端编码器的 `KEY_REPEAT_PREVIOUS_FRAME_AFTER` 也是 100 ms，两边对齐是刻意的。

**还没有第一帧时**（刚启动，写方还没连上），吐一帧全黑的 NV12 是唯一正确的选择 ——
这时候没有「上一帧」可用。Y 平面填 16（视频范围的纯黑），UV 平面填 128。

### 4.2 消费端要求的帧率

读方**不自己计时**，由消费端（DShow 的 `FillBuffer` / MF 的 `RequestSample`）驱动。
没有新帧时返回上一帧的**新副本**（`ptsUs` 沿用旧值或按本地时钟递推，两者对大多数
消费端都可以；Teams/Zoom 会自己做同步）。

---

## 5. 安全描述符（DACL）—— 别跳过这节

### 5.0 谁建段：读方建，写方开

契约最早写的是「写方（PC 客户端）建段、读方（DLL）打开」。**那条跑不通**，
2026-10-12 实测推翻，原因在命名空间而不在 DACL：

- `Global\` 命名空间**只在创建对象时**要求 `SeCreateGlobalPrivilege`。打开一个已经存在的
  对象**不需要**这个特权
- 这个特权只有**完整令牌的管理员、服务，以及 SYSTEM / NetworkService / LocalService
  三个服务账户**默认持有。交互用户的普通令牌里没有；UAC 提权过的管理员令牌也被过滤掉了
- 实测（同一个非提权进程，**同一份 DACL，只换命名空间**）：`Global\` 建段
  `ERROR_ACCESS_DENIED`；同一份 DACL 换成 `Local\` 或无前缀立刻成功。
  **换个 DACL 也一样失败** —— 用我们写的那份 SDDL 失败，用默认 DACL 还是失败。
  所以卡住的不是权限表述，是命名空间本身

反转就成立：**MF 源 DLL 在真机上跑在 `NT AUTHORITY\LocalService` 里，它有这个特权**。
于是建段落到读方，写方退成打开方（`OpenFileMapping` + 重试等段出现）。这也正是微软给
这个场景的推荐做法 —— 全局对象让服务去建，用户程序去打开。

**DirectShow 那侧也照这条来，但落点不同**（2026-10-16 起）：滤镜跑在**消费进程**里，
它没有那个特权 —— 所以它建的是 `Local\` 段（同会话，写方和消费应用在同一个交互会话里，
够用），代码是同一个 `TryOpenOrCreate`，只是段名不同。**「谁来打开谁就建」这条规矩
两边一致**：没人打开摄像头时两个段都不存在，第一个打开 Segment 的那一方建它，
最后一个句柄关掉它才消失。多出来的一层好处是滤镜进程崩了段自然就没了 ——
DShow 没有常驻宿主，「谁建的」和「谁在用」是同一个进程。详见
[dshow-backend.md](dshow-backend.md) §4。

三个直接后果，都写在代码里：

1. **写方打开失败是常态，不是错误。** 段只在「有 App 在用这个摄像头」的期间存在。
   `SharedMemoryWriter` 的接口因此是「试一次，失败过会儿再来」，没有「打开或抛」
2. **几何尺寸由段说了算**，也就是由读方（DLL 的媒体类型）说了算。写方在 `OpenFileMapping`
   之后读回宽高，对不上就**整帧丢掉**并吼一声 —— 它没法改头，段是别人建的
3. **DACL 必须点名给交互用户写权限**（见下），因为 `OW`（Owner Rights）现在解析到
   `LocalService`，不再覆盖写方本人

自检（`ctprobe vcam`）是在用户会话里直接驱动 DLL 的，两边**都是同一个非提权用户**，
谁也建不出 `Global\` —— 所以那一趟用环境变量 `CAMTRANSMITTER_VCAM_SHMEM` 换到
`Local\` 下的段名。**契约的布局一条不改，验的正是布局**。

`Global\` 那条路只能在真机上验，**2026-10-12 验过了**（见 7 节第一行）：
建段的是 `FrameServer` 服务（`NT AUTHORITY\LocalService`），交互用户去开是成功的。
但那一次也暴露出自检永远覆盖不到的一类差异 —— 真机上**两边的身份不一样**，
所以 DACL 和访问掩码对不上时，自检会全绿而真机一片黑（见 5.1）。

### 5.1 DACL 表

默认 DACL 会让**写方**拿不到写权限，而且是**这个项目最容易踩、最难查的坑**：
建段那一侧（DLL / `LocalService`）一切正常，另一边就是打不开，错误码还特别不直观。
`LocalService` 令牌带来的默认 DACL 大概只给 SYSTEM 和自己，交互用户不在里面 ——
而写方恰好就是交互用户。

- MF 源 DLL 跑在 **session 0 的 Frame Server（`NT AUTHORITY\LocalService`）**，
  它现在还是**建段的一方**
- DirectShow 滤镜跑在**消费进程内**：OBS 是用户会话，Chrome 可能是 AppContainer 沙箱
- PC 客户端（写方）跑在**用户会话**，非提权

| 账户 | 共享内存 | `FrameReady` / `WriterAlive` | 谁 |
|---|---|---|---|
| 对象所有者（`OW`） | `FILE_MAP_ALL_ACCESS` | `EVENT_ALL_ACCESS` | 建段的那一方：`Global\` 上是 `LocalService`，`Local\` 上是滤镜所在的消费进程 |
| `NT AUTHORITY\SYSTEM` | `FILE_MAP_ALL_ACCESS` | `EVENT_ALL_ACCESS` | |
| `BUILTIN\Administrators` | `FILE_MAP_ALL_ACCESS` | `EVENT_ALL_ACCESS` | |
| `NT AUTHORITY\INTERACTIVE` | `FILE_MAP_READ` + `FILE_MAP_WRITE` | `EVENT_MODIFY_STATE` | **PC 客户端（写方）** |
| `BUILTIN\Users` | `FILE_MAP_READ` | `SYNCHRONIZE` | DirectShow 滤镜（OBS / Chrome —— 装着 `Global\` 段的那个后端不经过它） |
| `ALL APPLICATION PACKAGES`（`AC`） | `FILE_MAP_READ` + `FILE_MAP_WRITE` | `EVENT_MODIFY_STATE` | AppContainer / 低完整性里的消费进程（商店版应用、沙箱化的浏览器进程） |

实际用的 SDDL（在 `ShmemFrameSource.cpp` 的 `kSddl`，**两个后端、建段和建事件都用这一份**）：

```
D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;OW)(A;;GR;;;LS)(A;;GR;;;BU)(A;;GRGW;;;IU)(A;;GRGW;;;AC)
```

最后那条 `AC`（`ALL APPLICATION PACKAGES`，`S-1-15-2-1`）是给 DirectShow 那侧留的：
滤镜跑在**消费进程**里，而有些消费端是 AppContainer 或低完整性进程 ——
AppContainer 的令牌里既没有 `IU` 也没有 `BU` 的写入位，少了这条它 `OpenFileMapping`
就是 `ERROR_ACCESS_DENIED`。它**不减少任何人的权限**，所以 MF 那侧（`Global\` 段）
也一起带上：分成两份 SDDL 只多一个漂移的机会，而漂移的表现是「一个后端好、另一个没画面」。
代价和 `IU` 那条一样（AppContainer 进程因此也能往你的摄像头里灌画面），写在明处。

`GRGW` 里的 `GENERIC_WRITE` 覆盖了写方需要的 `SetEvent`（即 `EVENT_MODIFY_STATE`）。

⚠️ **写方请求的访问掩码必须和这一行严格对上，不能图省事要 `FILE_MAP_ALL_ACCESS`。**
`FILE_MAP_ALL_ACCESS` = `SECTION_ALL_ACCESS` = **完全控制**，而 `IU` 只有 `GRGW` ——
要多了 `OpenFileMappingW` 就返回 `ERROR_ACCESS_DENIED`（5），**而那条失败路径和
「段还没建出来」（`ERROR_FILE_NOT_FOUND`，2）返回的是同一个 false**。
不把那两个错误码分开处理，现场表现就是「PC 客户端在跑、手机在推流、虚拟摄像头里永远是彩条，
日志里一个字都没有」—— 正是这个项目反复中招的那个样子。所以：

- 写方要 `FILE_MAP_READ | FILE_MAP_WRITE`（`0x0006`），见 `SharedMemoryWriter.FileMapReadWrite`
- 写方的打开失败路径**必须**把 `ERROR_ACCESS_DENIED` 单独吼出来，见 `LogAccessDeniedOnce`

这个坑自检查不出来：`ctprobe vcam` 那一趟段是同一个用户建的，`OW` 给的是 `GA`，
要多少有多少。只有真机上「`LocalService` 建段、交互用户去开」才会撞上 ——
2026-10-12 实测撞到过，见 7 节第一行。

**诚实说清楚这里的取舍：** `(A;;GRGW;;;IU)` 比契约原来「写权限只给创建者本人」的模型
**宽**。同一个交互会话里的任何进程（同一台机器上不同的交互登录用户也算）都能往段里
写东西 —— 也就是说，能往你的摄像头画面里灌任意内容。这是反转的直接代价，
不是疏忽。之所以接受：原来的模型靠的是「创建者 == 写方 == 当前用户」这个等式，
而那个等式正是被 5.0 推翻的东西。要收紧的话有两条路，都不在本轮：

- 段名里带上写方进程的 SID（或一个随机 token），DACL 只给那个 SID 写权限；
  读方按段名解析。代价是段名不再是常量，DLL 那边要能解析
- 加一道完整性检查：段里记下写方进程的 PID，读方用
  `OpenProcess` + `GetTokenInformation` 核对，不对就拒写。**但这只能事后发现，
  拦不住写入** —— 真正的拦截必须落在 DACL 上

读权限给得宽（`BU`+`LS`）是必须的 —— 读方在哪个进程里跑，我们事先没法知道。

建段时就要传 `SECURITY_ATTRIBUTES`（`ShmemFrameSource.cpp` 里 `BuildSecurityAttributes`
用 `ConvertStringSecurityDescriptorToSecurityDescriptorW` 把上面那串 SDDL 转成
`SECURITY_DESCRIPTOR`，用完 `LocalFree`）。C# 写方那一侧**现在完全不碰安全描述符了** ——
它只是打开方，DACL 是别人的事。

C# 侧如果哪天要自己建段（比如做个不需要 DLL 的调试模式），得用
`System.Security.AccessControl` 构造同一串 SDDL。

---

## 6. 生命周期竞态（M4 会真实遇到）

Frame Server 可以在任何时候加载/卸载 DLL，最多可能同时有四个进程参与。
所以：

**DirectShow 那侧的等价情形是「消费应用随时关掉摄像头」**：OBS 里切一次设备、
Chrome 里换个页面、ffplay 被 Ctrl-C，滤镜就被图管理器放掉了 —— 而它自己就是建段的那一方。
好在「段的生命周期跟着所有句柄走」这一条把它兜住了（见下），两边没有额外的约定：

- **读方要容忍「没有写方」**：`state == 0`、`flags` 的 bit0 还是 0（从没发布过帧）、
  事件等不到 → 契约 4.1 要求的路径是「首帧之前吐黑帧 / 之后重复上一帧」，
  **不要报错、不要崩溃**。相机 App 在用户还没打开 PC 客户端时就枚举摄像头 ——
  反转之后这更是**每次打开相机时的起点**，不是异常。
  **实现上有一处刻意的偏离**：没有写方时交给 `SyntheticFrameSource` 出**彩条**而不是黑帧。
  因为 `vcamctl selftest` 就是在完全没有写方的前提下跑的，它的判据是「五帧时间戳互不相同」，
  黑帧会让它失败 —— 而那个失败跟 DLL 对不对毫无关系，只会把人带偏。
  **一旦见过写方发帧就再也不退回彩条**（`m_sawWriterFrame`），画面上那根走动的白条是
  「真的有帧在流」还是「兜底图案」的唯一肉眼区分
- **写方要容忍「段确实不存在」**：段是读方建的（见 5.0），`OpenFileMapping` 失败是常态。
  见第 3 节
- **段的生命周期跟着「所有句柄」走，两边谁先走都行。** 命名对象的名字**在最后一个句柄
  关掉之前一直在命名空间里**，而两边都各持一份：
  - Frame Server 卸掉 DLL 时，只要写方还开着那个映射，名字就还在。DLL 下次加载
    `CreateFileMappingW` 拿到 `ERROR_ALREADY_EXISTS`，就**接管**它
    （`m_createdSection = false`）—— 写方的画面是连着的，不用重连
  - **接管时分三种情况**（`TryOpenOrCreate`）：头不可用 → 直接重写；
    头可用但几何 ≠ 本实例的生效几何 → 重写几何并清槽（`m_sawWriterFrame` 一起清掉，
    好让读方走一帧静默兜底而不是报一个莫名其妙的异常）；几何一致 → 什么都不动，
    连接管这一下都无感
  - 反过来写方先退出也一样：段活到 DLL 走。**两边都走了段才真的消失**，
    下一个来的那一方建它
  - 所以写方**不需要**去探段名还在不在 —— 它手里的映射本身就撑着那个名字
- 接管路径唯一不爽的地方：头里的 `state` 可能还停在写方退出时写的 0（`MarkStopped`），
  和「DLL 正在服务」不符。现在没有任何一方读 `state`，所以只是信息过时，不影响画面
- **读方不要假设「段里的尺寸 == 我对外声明的尺寸」**：头里的几何可以被改（接管、换配置），
  写方也是跟着头走的 —— 但这**不等于**它等于本实例的媒体类型尺寸（比如接管一个
  别的配置开的段的那一瞬间）。`GetFrame` 每次都拿 `w/h` 和 `req.width/height` 比一遍，
  不一致就按行只拷能对上的左上角、其余留黑，还按「新的那一对」吼一次
- **句柄泄漏是这个设计的头号敌人**：DLL 会被反复加载卸载，`CreateFileMapping` /
  `OpenFileMapping` / `CreateEvent` 的返回值每一个都要配一个 `CloseHandle`，
  包括错误路径。`SECURITY_DESCRIPTOR` 也一样 —— `LocalFree` 在
  `CreateFileMappingW` 返回之后、`MapViewOfFile` 之前

---

## 7. 已知待验证项

| 项 | 什么时候验证 | 不成立时的退路 |
|---|---|---|
| **DirectShow 那侧的真机全链路**（提权注册 → 设备枚举 → 真消费者出画面） | 2026-10-16 起待验：`vcamctl register --backend dshow` 之后跑 ffmpeg `-list_devices` / `ffplay -f dshow` / Chrome `getUserMedia`。离线那半（`vcamctl dshow-selftest`，6 轮）已经全绿 | 枚举不到 = 设备类别那一半没写进去（见 dshow-backend.md §3）；枚举到但没画面 = 段名/命名空间或 DACL，看 `%ProgramData%\CamTransmitter\vcam.log` |
| **`LocalService` 身份下建 `Global\` 段**（5.0 的整个前提） | **验过了**（2026-10-12）：相机在 `vcamctl start` 上线后，`svchost`（`FrameServer` 服务，`NT AUTHORITY\LocalService`，pid 31856）在 DLL 日志里写的是「共享内存段**已建立** —— `Global\CamTransmitter.VCam.v1`（视图 9334784 字节）」。同一时刻 `vcamctl.exe`（交互用户）加载同一个 DLL 时写的是「建段被拒绝访问（err=5）」并按彩条兜底 —— 正是 5.0 预期的分工。段活到 Frame Server 释放为止，中途用外部夹具从非提权进程打开过：`FILE_MAP_READ\|FILE_MAP_WRITE` 成功，头是 `4D534354 / v1 / 1920x1080 stride=1920 / fps=30 / state=1`，段长 9334784 = 编译期上限 | 不需要了。附带发现并修掉一个真 bug：写方原本请求 `FILE_MAP_ALL_ACCESS`（= `SECTION_ALL_ACCESS`），超过 `IU` 的 `GRGW` → `OpenFileMapping` 一直 `ACCESS_DENIED` 而**不报任何错**，见 5.1 那条警告 |
| ~~**接管来的段用的不是本实例的媒体类型尺寸**~~ | **已按 2.1 的新设计解决**（2026-10-12）：段按上限开所以任何几何都装得下，新实例接管时**重写头里的几何**（`ShmemFrameSource::TryOpenOrCreate` 的三分支），写方每帧重读头、自己跟着变。已用外部夹具验过：持有一个 720p 头的段，被接管后原地改成 1920×1080；给一个装不下的段则缩到 1280×720 并记日志 | 再出问题的退路是不接管、或者把几何放进段名 —— 但段名不一致是**静默**的，能不用就不用 |
| **`GetFrame` 那 100 ms 的阻塞到底拖慢了什么** | 自检里量到过：有真写方时媒体时钟走完 3 轮 × 5 帧花了 ~20 s，合成源只要 0.9 s。**为什么慢这么多没查清楚** —— 「每发都在等新帧」只是个没验过的猜测，30 fps 的写方按那个猜测算只要 0.5 s 左右，对不上量到的数 | 先量：把 `GetFrame` 每次的耗时和 `isNew` 打到日志里，看时间花在 `WaitForSingleObject` 还是别处。若真是等帧，加一个「上次给的就是新帧就不等」的短路 |
| AppContainer（Windows 相机 App）能否打开 `Global\` 段 | M4 | 相机 App 在 Win11 上实际是 MF 客户端，真正读段的是 Frame Server 本身；若确实打不开，改成让 Frame Server 侧读、经 MF 的 sample 机制转发 |
| 1080p30 NV12 的 93 MB/s 拷贝对 CPU 占用的影响 | M3 实测 | 降到 720p，或改用 `D3D11` 纹理共享（但那样 DS 滤镜和 MF 源就要各写一套，违背共用契约的初衷） |
| `stride` 在不同解码器下的对齐（16 / 32 / 64） | M3 实测 | 契约支持任意 stride，读方逐行拷即可，不该有问题 |
