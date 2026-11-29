# CamTransmitter

把手机摄像头变成电脑摄像头，支持直接从手机推 RTMP 直播，也能把同一份码流存进相册。

- **可调**：分辨率、帧率、物理镜头（超广角 / 主摄 / 长焦）
- **USB 优先**：走 `adb forward` 隧道，无需 root，无需自定义 USB 驱动
- **Wi-Fi 兜底**：同一条 TCP 通道，走局域网
- **系统级摄像头**：PC 端同时实现 Media Foundation 和 DirectShow 两套虚拟摄像头，
  让 Zoom / Teams / Chrome / 微信 / OBS 都能枚举到
- **手机端 RTMP 服务器**：OBS / ffplay / 局域网任意设备直接拉
  `rtmp://<手机IP>:1935/live/cam`，不需要 PC 中转（见 [docs/rtmp-server.md](docs/rtmp-server.md)）
- **保存到相册**：推流的同时把**同一份编码结果**封装成 MP4 写进 `Movies/CamTransmitter/`，
  **不二次编码**（见 [docs/recording.md](docs/recording.md)）

计划文档：`C:\Users\xiang\.claude\plans\usb-rtmp-declarative-ullman.md`

---

## 当前进度

| 里程碑 | 内容 | 状态 |
|---|---|---|
| **M0** | 开发环境 | ✅ 完成 |
| **M1** | 手机 → ffplay，打通视频链路 | ✅ **真机验证通过**（小米 17 Pro） |
| M2 | PC 客户端 + 解码预览 + 真协议 + RTMP | 🔶 进行中：链路 / 设置双向同步已真机跑通，解码预览待接；**手机端 RTMP 服务器已完成**（2026-10-18，ffprobe/ffmpeg 真机验证）；**保存视频到相册已完成**（2026-10-31） |
| M3 | DirectShow 虚拟摄像头 | 🔶 代码完成、**离线自检 6 轮全绿**（`vcamctl dshow-selftest`）；待提权注册 + 真消费者（ffplay / Chrome）验证 |
| M4 | MF 虚拟摄像头 + 打包 + 引导向导 | 🔶 MF 那条已上线并真机验证（2026-10-12）；打包 + 引导向导未做 |

**M1 验证结果**：小米 17 Pro（`25098PN5AC`，骁龙，编码器 `avcE_X`），
协商出 `1920×1080@30 [30,30]` 6 Mbps，走**无线调试**（Wi-Fi）。

- 抓约 30 秒原始流离线解码：**748 帧，从第 0 字节起零错误**
- 客户端接入后收到的头三个 NAL 是 `SPS → PPS → IDR`，可直接解码
- 抽帧确认是真实摄像头画面（不是噪声/花屏）
- `ffplay` 识别为 `h264 (High), yuv420p(tv, bt709), 1920x1080`，正常播放

`ffplay` 会报 `25 fps`，那是它的猜测：M1 发的是裸 Annex-B，**不带 PTS**，
ffmpeg 只能从 SPS 里推。实测 NAL 计数是 30 fps。协议模式的帧包头带 `ptsUs`，这个问题自然消失。

### 虚拟摄像头有两个后端，用户自己选

| | Media Foundation | DirectShow |
|---|---|---|
| 谁需要它 | **Windows 11**（`MFCreateVirtualCamera` 只有 Win11 有） | **Windows 10 也能用**（用户态唯一的路） |
| 能被谁看到 | 走 MF 的应用（相机 App、新版 Teams） | 走 DirectShow 的应用（OBS、Zoom、Chrome、微信、旧版 Teams、ffmpeg） |
| 常驻进程 | 有（Frame Server） | 没有 —— 装了就在 |

两个 DLL（`CamTransmitterVcamSource.dll` / `CamTransmitterVcamDshow.dll`）、两个 CLSID、
**一份共享内存契约和一份滤镜之外的共享代码**。PC 端界面上有一个后端下拉框，
首次按系统给默认值，之后记住用户的选择；**装一个会把另一个卸掉**
（系统里同时只留一个 CamTransmitter，否则设备列表里会出现两个同名设备，
而写方只会往一个段里发帧）。

DirectShow 那条是**手写的 COM**（SDK 里没有 baseclasses 的头，这台机器 github 又不可达，
vendor 不了），细节和「哪些应用看不到它不是 bug」都在
[docs/dshow-backend.md](docs/dshow-backend.md)。
共享内存那一层的两个命名空间、谁建段、DACL 见 [docs/shmem-contract.md](docs/shmem-contract.md)。

### 手机端 RTMP 服务器（2026-10-18）

推流开始后，手机自己监听 `1935`，局域网内任何 RTMP 客户端直接拉：
`rtmp://<手机IP>:1935/live/cam`（界面第二行显示当前地址和观看数）。

- H.264 only（HDR/HEVC 时自动暂停并提示）；无音频；无鉴权，只应在可信局域网用
- 预期延迟 **150–300 ms**（OBS 媒体源网络缓冲设 0；未做仪器实测），**不是 Moonlight 级**：
  RTMP 走 TCP，丢包即队头阻塞
- 支持多客户端（≤16）、中途接入等关键帧、慢客户端丢帧 + IDR、编码配置变化不重连
- **OBS 低延迟出口（手机直连）**：同一份 H.264 还写成裸 FLV over TCP，
  手机界面第二行显示 `tcp://<手机IP>:27184`。OBS 媒体源填这个地址、输入格式 `flv`、
  FFmpeg 选项 `fflags=nobuffer`、网络缓冲 0，可绕开 OBS 对 RTMP 的默认缓冲。
  两条出口可以同时用；RTMP 继续留给 ffplay/VLC 等兼容客户端
- **OBS 低延迟出口（PC 本机，延迟最低）**：PC 软件把收到的手机包再写成裸 FLV，
  OBS 连 `tcp://127.0.0.1:27185` 即可。不经过 RTMP、不经过虚拟摄像头，
  是「手机 → PC → OBS」里最短的一条。**这条是原画**，不经过 PC 抠像；
  要抠像后的画面，用 PC 面板的「打开 OBS 采集窗口」+ OBS 窗口采集（零重编码）
- 完整协议子集、OBS 两种接法、故障排查见 [docs/rtmp-server.md](docs/rtmp-server.md)

### 保存视频到相册（2026-10-31）

主界面第 4 个按钮「保存视频」。开启后，推给 PC / RTMP 的**同一份编码结果**同时被
`MediaMuxer` 封装成 MP4 存进相册，**没有第二路编码**：

- 路径 `Movies/CamTransmitter/CamTransmitter_yyyyMMdd_HHmmss.mp4`；写入期间对相册不可见
  （`IS_PENDING`），收尾后才发布
- 仅 Android 10+（分区存储）；写自己插入的 pending 行**不需要存储权限**
- 改分辨率/帧率/HDR/镜头会**自动分段**：旧文件收尾，下一个关键帧开新文件
- 只写 rotation 元数据让相册里正着播，**码流本身一像素都不转**，和 PC 端「画面旋转」互不相干
- 录制跟不上时丢帧不反压；录制出错只停录制，推流照常
- 细节与排查见 [docs/recording.md](docs/recording.md)

---

## M1.5 进度（阶段 A）

| 步 | 内容 | 状态 |
|---|---|---|
| A0 + A1 | 设备选择 + 预览比例 letterbox | ✅ 真机验证 |
| A3 | 抽 `StreamPipeline`（唯一编排者 + 设置真相源） | ✅ 真机验证 |
| A4 + A6 | 设置面板：分辨率/帧率/码率、变焦、防抖、对焦、曝光 | ✅ 真机验证 |
| A4 | 冷重建（分辨率/帧率），TCP 连接不断 | ✅ **实测 164ms**，PC 端零重连 |
| A5 | 控制通道 + 裸流自动探测 | ✅ **真机验证**（本节下） |
| A4 | 物理镜头锁定 + 三级降级 | 未开始 |
| A7 | 传输选择（`ffplay-tunnel.sh --usb/--wifi`） | ✅ 完成 |
| A8 | 协议补充 | ✅ 随 A5 一起做了 |

### 控制通道（A5）

同一条端口现在服务两种客户端，**靠探测区分，不用开关**：连上 200ms 内不发字节的是裸流
（`ffplay`），先发 `CTXP` 的是协议客户端。手动开关会让用户忘了切回 `ffplay`，
而那种故障表现为「画面全花」，离真正的原因很远。

帧包的 payload 就是 MediaCodec 原样输出的 Annex-B，**不重封装** ——
所以同一份 buffer 直接喂给了手机端 RTMP 服务器（它在每个观看端的写线程上才转 AVCC）。
裸流模式发出去的字节是协议模式
`type=0` 包的严格子集，`ffplay` 那条路不是一次性代码。

`type=2` 是控制通道（JSON）。命令只有两条：`set`（补丁式改设置）和 `requestKeyframe`。

**`set` 是补丁而不是一字段一命令**，理由是设置面板一次性提交整份表单：
补丁让多字段变更合成**一次**重建，而且 PC 不必先抄一遍手机当前值再改（那既多一次往返，
又引入「抄的时候状态已经变了」的竞态）。字段名写错会回 `BAD_REQUEST`，**不静默忽略** ——
静默的话 `bitRate` 拼错会变成「什么都没改」而手机还回 `ok:true`，排查方向整个跑偏。

**状态只有一条广播 `evt:state`**，PC 只渲染它、从不乐观更新，所以「两边任一方改了都自动同步」
不需要任何额外的同步代码。三条语义：

- `settings` 是**真实生效值**：要 24fps 而设备只有 25 就显示 25，`ok` 仍是 `true`
- **拒绝也发**，带 `ok:false` + 真实未改动的状态。当前会拒绝的只剩换物理镜头 ——
  静默接受会让 PC 长期显示一个没生效的设置
- **「钳制」和「拒绝」是两回事**：请求 `hdr:true` 但编码器编不出 10-bit 走的是**钳制**
  （`ok:true` + `hdr:false`），手机确实照做了，只是设备只给到这个程度
- 每条命令**恰好换回一条** `evt:state`，`requestKeyframe` 也有，PC 不必写特例

实测（`py -3 -X utf8 tools/dev/ctxtest.py`）：

| 场景 | 结果 |
|---|---|
| 握手 + 收流 4 秒 | 121 个视频包 / 5 个关键帧，`ptsUs` 跨度 3.99 秒 |
| 首个视频包 | 前面有 `type=1` 配置包且是关键帧 —— **协议不变式成立** |
| `set bitrate` / `set zoom+bitrate` | HOT，一次热更新，不断流 |
| `set fps 30→24`、`set 1920×1080→1440×1080` | 冷重建 164ms，同一条 TCP 连接全程未断 |
| `set physicalId` | `ok:false` + 原因，状态如实回原始值 |
| `set hdr=true` | `ok:true` + `hdr:true`，同一条 TCP 上从 H.264 **换成 HEVC**，配置包 flag 变 h265 |
| `set hdr=false` | 换回 H.264，配置包 flag 变回 h264（`hdrBroken` 闩锁**没有**误触发） |
| `set nonsense=1` | `evt:error` + `BAD_REQUEST`，不静默 |
| 心跳 `type=3` → `type=4` | 通 |
| `--dump` 出的字节流 | `ffprobe` 判读与裸流**完全一致**（`h264 (High), 1920x1080`，零错误） |
| `--dump`（HDR 开着时） | `hevc, Main 10, yuv420p10le, arib-std-b67, bt2020` —— 见下节 |

最后一条是「协议路径没在搬错字节」的硬证据：把收到的 `type=1` 和 `type=0` 依次倒进一个文件，
`ffprobe` 解得和裸流一样干净。

---

## HDR 探针结论（小米 17 Pro 真机实测，2026-10-11）

计划里要求「**没有探针结论前不要写 HDR 的正式链路**」，所以先跑了一遍一次性探针
（`android/app/src/main/java/com/camtransmitter/diag/HdrProbe.kt`，debug 包长按「设置」触发）。

**结论：HDR10（PQ）不可用，HLG10 可用且是真 10-bit。**

### ① 编码器声明了什么

`c2.qti.hevc.encoder`（及其 `OMX.qcom` 别名、`.cq`/`.hdr` 变体）**运行时声明**：

```
Main, Main10, Main10HDR10, Main10HDR10Plus
```

> ⚠️ 这**推翻了**此前「Qualcomm 的 `media_codecs_canoe_v1.xml` 全文件 0 条 profile 声明
> → 不支持 Main10」的判断。Codec2 组件是**运行时**上报 profile 的，XML 里查不到不代表没有。
> 那个文件结构上就不含该信息，当时是假警报。

### ② 相机声明支持的动态范围档位

```
STANDARD（SDR）, HLG10, Dolby Vision 10-bit HDR (oem)
```

**注意 HDR10（PQ）不在列表里**，HDR10+ 也不在。

### ③ 三个场景真跑的结果

| 场景 | 结果 |
|---|---|
| **HDR10（PQ / ST2084）**，单输出 | ❌ `onConfigureFailed` —— 相机拒绝该输出配置，与 ② 一致 |
| **HLG10**，单输出 | ✅ 编码器 configure + 相机会话接受 + 采到 2.64 MB |
| **HLG10 编码器 + STANDARD 预览面**（双输出） | ✅ 同上，采到 2.78 MB |

第三条是**最要紧的一条**：正式流水线必须同时挂预览面和编码器面，而相机通常要求同一会话里
各输出的动态范围档位互相兼容。双输出能过，说明 HLG10 不是「只在演示里能跑」。

### ④ 码流到底是不是 10-bit（最关键的一步）

前三步全绿但编码器默默降级成 8-bit 是最容易骗过人的失败，所以必须验码流本身：

```
$ ffprobe -show_entries stream=codec_name,profile,pix_fmt,color_* hdr-hlg10.h265
codec_name      = hevc
profile         = Main 10          ← 真的是 Main10
pix_fmt         = yuv420p10le      ← 真的是 10-bit，没有静默降级
color_space     = bt2020nc
color_transfer  = arib-std-b67     ← HLG
color_primaries = bt2020
```

`hdr-hlg10-dual.h265`（双输出那一路）输出**完全一致** —— 加了预览面不影响编码质量。

### 对计划的三处更正

1. **降级顺序要改**：计划写的是 `HDR10 → HLG10 → SDR H.265 → SDR H.264`，
   实测第一级在相机侧就不存在，实际顺序是 **`HLG10 → SDR H.264`**。
   （SDR HEVC 这一档也没测 —— 既然 HLG10 通了，它作为中间档位没有意义。）
2. **HLG 恰好是最适合本项目的选择**。用户定的形态是「手机只出一路流、PC 端转码」——
   HLG 设计上就向后兼容 SDR 显示（不做色调映射也只是略平），而 PQ 不做映射会明显发灰。
   换句话说：**唯一可用的档位，正好是最适合转码分发的那一档。**
3. **相机还声明了 `Dolby Vision 10-bit HDR (oem)`**，但这个档位没有跑（DV 要另外的编码
   profile 和授权链路），本轮不投入。

**结论：HDR 走 HLG10，go。**

### 正式链路已接上并复验（同日）

探针的结论已经写进正式链路：`StreamSettings.hdr` → `VideoEncoder` 走「HLG10 → SDR H.264」
的降级链 → `Camera2Controller` 在**编码器输出面**上声明 `setDynamicRangeProfile(2)`。
再跑一遍 `ctxtest.py --set hdr=true` 复验，数字和探针**一模一样**：

```
$ py -3 -X utf8 tools/dev/ctxtest.py 127.0.0.1:27183 --set hdr=true --seconds 6
  [控制] state seq=1  ok  ...  "hdr":true
  [配置] 32 字节 SPS/PPS（h264）      ← 切换前的 SDR 配置
  [配置] 84 字节 SPS/PPS（h265）      ← 切换后，同一条 TCP 上
```

手机日志（`adb logcat`）：

```
StreamPipeline: 冷重建开始：1920x1080@30hdr=false -> 1920x1080@30hdr=true（TCP 连接不动）
VideoEncoder:   编码器已启动 1920x1080@30 6000kbps 档位=「HDR HLG10」动态范围=2
Camera2Controller: 编码器输出面已声明动态范围档位 2
VideoEncoder:   从 outputFormat 捕获到 1 段配置，共 84 字节
```

`--dump` 出来的码流仍然过 ffprobe 那一关（`hevc / Main 10 / yuv420p10le / arib-std-b67 / bt2020`），
**与探针结论逐项一致** —— 说明正式链路不是「碰巧能跑」，和探针测的是同一条路。

两处实现上的坑，都是这次才暴露的：

- **HEVC 的 CSD 只有一段。** H.264 是 `csd-0` + `csd-1` 两段，HEVC 把 VPS/SPS/PPS 全塞进
  `csd-0`。原来那个「固定读两槽」的写法在 HDR 下会**一段都读不到**（表现为 PC 黑屏、
  连配置包都不发）。现在改成循环读 `csd-N` 直到读空。
- **编码格式必须跟着配置包走，不能等 `evt:state`。** 两者是独立消息，配置包可能先到；
  等 JSON 的话 PC 会拿 H.264 解码器去啃 HEVC 的 SPS，症状同样是「一开 HDR 就黑屏」。
  所以 `type=1` 包的 `flags` bit1 = `FLAG_CODEC_HEVC`，解码器初始化只认它。
  `evt:state.settings.hdr` 只给界面用。

---

## 背屏探针结论（小米 17 Pro 真机实测，2026-10-11）

小米 17 Pro 和 MIX Flip 背面都有一块屏。**能不能把摄像头画面显示在背屏上？**

**结论：不能 —— HyperOS 禁止非系统应用往背屏放窗口。**

探针（`diag/CoverDisplayProbe.kt`，长按「设置」→ 诊断）报出来的最有价值的一条，
**不是它自己算出来的，是 system_server 那侧留下的**：

```
W WindowManager: Not allow non-system app com.camtransmitter add window type = 2037 on rear display
```

`2037` 就是 `TYPE_PRESENTATION`。HyperOS 把背屏叫 "rear display"，只让系统应用往上放窗口。

**这条拒绝在应用层是隐形的那才要命**：`Presentation.show()` 不抛异常、`isShowing` 还是 `true`，
客户端拿不到任何错误码 —— 拒绝发生在 WindowManagerService 里。所以必须靠三条独立证据交叉确认：

| 证据 | 观测 |
|---|---|
| 客户端 | `onAttachedToWindow` 没回调、`decorView` 恒为 0×0、而 `isShowing=true` |
| `dumpsys window displays` | 我们的窗口不存在；display 1 归 `com.xiaomi.subscreencenter`（背屏中心）独占，`mFocusedApp` / `mObscuringWindow` 都是 `SubScreenLauncher` |
| `dumpsys SurfaceFlinger --list` | 没有对应的层 |

设备侧的事实（`dumpsys display`）：display 1 = 904×572 / density 450 / layerStack 1 /
**displayGroupId 1**（和主屏不是同一个组），`Display.flags` 有 `FLAG_PRESENTATION`
（所以「平台允许」这一关是过的，卡住的是 OEM 那关），但应用读到的 `state` 恒为 `OFF`。

**没有应用层的绕法**：虚拟屏（`createVirtualDisplay`）渲染到应用自己持有的 Surface，
碰不到物理背屏；`DreamService` 等其它窗口类型走的是同一个 WindowManager 检查。
MIX Flip 大概率一样（同一个 `com.xiaomi.subscreencenter`），但它多一条**完全不同**的路 ——
HyperOS 的「外屏应用」白名单能让**整个 app** 跑到外屏上，那是系统设置层面的事，
不是应用能自己声明的，也不是这个探针能验的。**这条要等 MIX Flip 插上来另测。**

---

## M2 进度（阶段 C）

| 工程 | 内容 | 状态 |
|---|---|---|
| `CamTransmitter.Core` | 协议编解码、`TcpReceiver`、控制事件 | ✅ 真机验证 |
| `CamTransmitter.Adb` | adb 定位、`forward`、隧道自愈监视 | ✅ 真机验证 |
| `CamTransmitter.App` | WPF：链路 + 完整设置面板 + 双向同步 | ✅ 真机验证 |
| `CamTransmitter.Decode` | `IVideoDecoder` + `FFmpegDecoder` | ✅ 真机验证（4K60 H.264 / HEVC Main10 软解都到 60fps） |

### 链路怎么组织的

`DeviceSession` 是唯一的编排者，它守着一条 500ms 的监督循环。**关键在于它不把
「隧道就位」当成「连上了」**：`adb forward` 在手机上没人监听时**照样本地接受连接**
（adb.exe 自己 accept 再关掉），现象是「握手中途断了」而不是 connection refused。
而「手机 App 还没点开始」是这个项目里最常见的一种状态。所以连不上时退到
`WaitingForPhone` 并**持续重试**，隧道掉了则主动拆掉 receiver —— 不抱着死 socket 等。

### 设置面板：只渲染 `evt:state`，从不乐观更新

用户动一下控件 → 只发一条 `cmd` → 等手机把**真实生效值**广播回来 → 才改显示。
这样「两边任一方改了都自动同步」是**结构性成立**的，而不是靠两处逻辑对齐。

- **滑块是唯一的例外**：拖动时拇指必须跟手，所以它双向绑定。
  靠 `IsApplying` 区分「用户在拖」和「手机回灌」，并做 150ms 防抖把一次拖动收敛成一条命令
  （否则手机上会连着排一队重建请求，看起来就是拖动时画面一直在闪）。
- **选项列表的推导规则和手机端逐条对齐**（`fpsOptions` 只列固定区间、防抖只在 0/1 里选、
  分辨率标签带化简后的宽高比）。两边对同一份 `caps` 的解释必须一致，
  否则同一个尺寸会在两个界面上有两种写法。

### 验证方式：`tools/dev/drive-ui.ps1`

设置面板的正确性没法靠读代码确认，得真的动一下控件、看手机上收到几条命令。
这个脚本用 UI Automation 驱动正在跑的窗口（滑块走 `RangeValuePattern`，
开关走 `TogglePattern`）。**文件必须保持纯 ASCII** —— PS 5.1 会把无 BOM 的 UTF-8
当成本地码页读，中文注释会把语法解析搞坏。

```
powershell -NoProfile -File tools/dev/drive-ui.ps1 -AutomationId ZoomSlider -Value 5.0
powershell -NoProfile -File tools/dev/drive-ui.ps1 -AutomationId HdrBox

# 手机侧不该收到任何回环命令。用「PC 日志里那次改动只出现一条 ←」来判：
# 守卫若失效，一次手机端改动会被 PC 弹回去，手机上再广播一次，日志里就是两条。
```

### WPF 上撞到的两个坑（都不是业务逻辑）

- **`Console.OutputEncoding = UTF8` 会让 WPF 应用启动即崩。** WinExe 双击起来时
  根本没有控制台，那行在 `SetConsoleOutputCP` 上抛 `IOException: handle is invalid`，
  而它是在 `OnStartup` 里抛的 —— 表现就是「双击没反应」。探针 `ctprobe` 是控制台程序，
  同一行在那里没问题，照搬过来就踩了。现在按「有没有控制台」分三种情况处理，
  没有控制台也没有重定向时把日志落到 `%LOCALAPPDATA%\CamTransmitter\app.log`。
- **`InvariantGlobalization=true` 和 WPF 不兼容。** 它写在 `Directory.Build.props` 里给
  Core/Adb 用，但 WPF 的绑定引擎会调 `XmlLanguage.GetSpecificCulture()`，
  在 invariant 模式下解析不了 `en-us` → 窗口第一次布局时抛异常。
  `CamTransmitter.App.csproj` 里显式覆盖成 `false`。

### 待办

- 物理镜头（`physicalId`）协议已通，但**手机端的 `ChangeKind.SESSION` 还是 `ok:false`** ——
  三级降级（`setPhysicalCameraId` → `openCamera(pid)` → 逻辑相机 + zoom 近似）没实现。
- **`TcpServer.write` 的同步阻塞反压**（M1 已知限制）。码率上限抬到 100 Mbps 之后这条
  更急了：现在靠有界队列阻塞接收线程来反压 TCP，Wi-Fi 上撑不住这个码率。
  正解是有界队列 + 独立写线程 + 丢最旧帧。
- 背屏预览：17 Pro 上**已被 HyperOS 明确拒绝**（见上节）。MIX Flip 要另测它的「外屏应用」白名单。

---

## 环境

工具链装在 `C:\Java` 和 `C:\Android`，都已写进用户级环境变量。

| 组件 | 版本 | 路径 |
|---|---|---|
| JDK | Microsoft OpenJDK 21.0.12.1 | `C:\Java\jdk-21` |
| Gradle | 9.8.1 | `C:\Java\gradle-9.8.1` |
| Android SDK | platform 36 / build-tools 36.0.0+36.1.0 | `C:\Android` |
| adb | 37.0.1 | `C:\Android\platform-tools` |
| Android Gradle Plugin | 9.4.1 | — |

### ⚠️ 这台机器的网络限制

**github.com 不可达。** 这带来几个必须绕开的地方：

1. **Gradle distribution**：官方 `services.gradle.org` 会 307 重定向到 github.com。
   所以 `gradle/wrapper/gradle-wrapper.properties` 里的 `distributionUrl` 指向
   `mirrors.cloud.tencent.com`。**不要改回官方地址**，否则 `./gradlew` 会卡死。
   备用镜像：`mirror.nju.edu.cn`、`mirrors.huaweicloud.com`（都验证过可用）。
2. **Adoptium 的 JDK**：`api.adoptium.net` 也重定向到 github.com，所以用了
   Microsoft OpenJDK（`aka.ms` → `download.visualstudio.microsoft.com`）。
3. **M3 / M4 的虚拟摄像头**：原来打算 fork 的 `schellingb/UnityCapture` 和要参考的
   `microsoft/Windows-Camera` 都在 GitHub 上，**一个都拿不到**。实测的结论是这条路不用
   绕：SDK 里的 `dshow.h` / `strmif.h` / `quartz.lib` 足够**手写**一个 DirectShow 采集源
   滤镜（少了 baseclasses 的 `streams.h`，所以基类也一起手写），MF 那侧同理。
   **所以 `third_party/` 里没有虚拟摄像头的上游代码** —— 这不是漏了，是绕开了。

Maven Central、JitPack、dl.google.com 都正常，所以 Gradle 依赖解析没问题。

### ⚠️ AGP 9 的内置 Kotlin

**不要**在任何 `build.gradle.kts` 里应用 `org.jetbrains.kotlin.android`，
也不要在 `libs.versions.toml` 里声明 Kotlin 版本。AGP 9.0 起内置 Kotlin 支持，
手动应用会直接构建失败（`The 'org.jetbrains.kotlin.android' plugin is no longer
required for Kotlin support since AGP 9.0`）。

- 官方迁移文档：<https://developer.android.com/build/migrate-to-built-in-kotlin>
- Kotlin 编译器选项现在写在 `kotlin { compilerOptions { } }` 里，不再是 `kotlinOptions`

### Cursor IDE 的已知取舍

用 Cursor 而不是 Android Studio。对这个项目影响不大（相机 App 本来就必须真机测，
模拟器用不了），但有两件事做不到：

- **Kotlin 真机断点调试没有可用方案。** `vscjava.vscode-java-debug` 没有 ADB 集成
  （Android 的 JDWP 端口是动态分配的），曾经能做这件事的 `adelphes.android-dev-ext`
  在 2024 年 1 月就停更了。**日常靠 `adb logcat`。**
  因此代码里难调的部分（编码器重配、协议编解码、共享内存竞态）都刻意写成了
  不依赖 Android 框架的纯逻辑，方便单测。
- **布局没有可视化预览。** 靠 `scrcpy` 投屏 + logcat 看实际效果。
- Cursor 走 Open VSX，微软的插件装不了。C++ 用 `llvm-vs-code-extensions.vscode-clangd`
  + `vadimcn.vscode-lldb`，C# 用 `nromanov.dotrush`。

---

## 构建与安装

```bash
source tools/env.sh          # 让当前 shell 拿到工具链（新开的终端本来就有）

cd android
./gradlew assembleDebug      # 产物：app/build/outputs/apk/debug/app-debug.apk
./gradlew installDebug       # 装到已连接的设备
adb shell am start -n com.camtransmitter/.MainActivity
adb logcat --pid=$(adb shell pidof -s com.camtransmitter)   # 看日志
```

`assembleDebug` / `installDebug` 都**不会**自动启动 App，要单独 `am start`。

---

## 验证 M1

```bash
# 1. 手机：设置 → 关于手机 → 连点「MIUI 版本」7 次开开发者选项
#          → 更多设置 → 开发者选项 → 打开「USB 调试」（或用无线调试，见下）
# 2. 插数据线，手机上点「允许 USB 调试」

adb devices                  # 期望：<序列号>  device（不是 unauthorized/offline）
cd android && ./gradlew installDebug
adb shell pm grant com.camtransmitter android.permission.CAMERA
adb shell am start -n com.camtransmitter/.MainActivity   # 在 App 里点「开始」
bash ../tools/dev/ffplay-tunnel.sh                        # 建立隧道并播放
```

用无线调试的话，先配对再连（**两个端口不一样**，别拿主界面的连接端口去配对）：

```bash
adb mdns services              # 找到 _adb-tls-pairing._tcp 那个端口
adb pair 192.168.1.64:<配对端口> <配对码>
adb connect 192.168.1.64:<主界面上的连接端口>
```

**通过标准**：ffplay 窗口里出现实时画面。

这一条打通了 `Camera2 → Surface 零拷贝 → MediaCodec → Annex-B → TCP → adb forward → PC`，
全程只用到已装好的 ffmpeg，没有 PC 端代码、没有 DLL、没有注册表。

### ⚠️ 是 `adb forward`，不是 `adb reverse`

计划文档里写的是 `adb reverse`，**那是错的**，已经在真机上撞到：

| 命令 | 语义 | 是否我们要的 |
|---|---|---|
| `adb forward tcp:27183 tcp:27183` | PC 监听 27183 → 转发到手机 27183 | ✅ App 是服务端，PC 是客户端 |
| `adb reverse tcp:27183 tcp:27183` | 手机监听 27183 → 转发到 PC 27183 | ❌ 反了，而且 adbd 会先占住手机端口 |

用 `reverse` 的后果是 App 启动时 `BindException: EADDRINUSE` —— adbd 已经占着
手机上的 27183 了。scrcpy 用的也是 `forward`。

### 排查工具

两个脚本对应两条路，缺一不可 —— `ffplay` 完全覆盖不到协议那半边。

**裸流那条路**：流有问题时 ffmpeg 只会给「non-existing PPS 0 referenced」这种笼统报错，
问不出「SPS/PPS 到底来没来」。直接看字节：

```bash
py -3 -I tools/dev/h264-nals.py 127.0.0.1:27183 3
# 期望：SPS×3 PPS×3 IDR×3 非IDR×87 —— 每个 IDR 前都该有 SPS/PPS
```

**协议那条路**：握手、帧头、控制通道、`evt:state` 回灌全靠它：

```bash
py -3 -X utf8 tools/dev/ctxtest.py 192.168.1.64:27183
py -3 -X utf8 tools/dev/ctxtest.py 192.168.1.64:27183 --set fps=24 --dump /tmp/proto.h264
```

末尾会自己判读：收没收到配置包、**第一个视频包是不是「配置包之后的关键帧」**
（协议不变式）、控制命令有没有换回 `evt:state`。`--dump` 写出来的是重建的裸流，
可以直接丢给 `ffprobe` 验「协议路径搬的字节和裸流一样」。

两个已经踩过的坑，都记在这里省得再踩：

- **`-probesize 32` 会让 H.264 解复用器拿不到分辨率**。ffmpeg 要靠读 SPS 才知道宽高，
  探测预算给 32 字节就会「dimensions not set」、一帧都解不出来。低延迟用
  `-fflags nobuffer -flags low_delay`，不要动 probesize。
- **客户端中途接入的开头花屏**。PC 连上时流已经在跑，它拿到的头几个包全是引用
  SPS/PPS 的 P 帧，而它还没见过 SPS/PPS，于是解不了（`non-existing PPS 0 referenced`），
  要等最多 1 秒的下一个周期性关键帧。修法是两层：
  1. 客户端一连上就调 `encoder.requestKeyFrame()`，让 IDR 尽快产出
  2. `TcpServer` 在新客户端接入后**丢掉所有非关键帧**，直到第一个关键帧通过
     （关键帧前会重新插入 SPS/PPS）

  只做第 1 层不够 —— 从客户端注册进来（`client.set`）到 IDR 真正产出之间还有约一帧的
  窗口，中间会漏出去一两个 P 帧。第 2 层是硬保证：**客户端看到的第一个帧一定带 SPS/PPS**。
  这同时也是 M2 依赖的协议不变式 —— PC 端在收到配置包之前不该看到任何视频帧。

### 参数

M1 硬编码 `1920×1080@30`、6 Mbps、后置主摄，但**尺寸和帧率区间是从设备实际声明的
列表里协商出来的**（见 `CameraSelection.kt`），不是直接写死值去开会话。
因为相机不接受任意尺寸/帧率，写死值在部分机型上会以 `onConfigureFailed` 静默失败。

---

## 实时人物抠像（手机端 + PC 端，可同时开）

两端各有一套，互不依赖，可以同时打开做 A/B 对比：

- **手机端**：设置面板 →「实时人物抠像」。相机输出先进 GLES 中间面（`matting/`），
  LiteRT `CompiledModel` 按 **NPU（QNN）→ GPU → CPU** 试配，256×144 自拍分割模型
  随 APK 打包（Apache-2.0）；合成后再喂预览 + 编码器，所以 PC 推流、RTMP、相册录制
  拿到的都是抠完的画面。开关是 REBUILD 档（TCP 不断，黑屏约 200–500ms，NPU JIT 首次编译更久），
  背景模式是 HOT 档（下一帧生效）。打开时自动强制 SDR —— GLES 中间面不带 HLG 标记，
  宁愿少一档 HDR，也不要一条标签撒谎的码流。
- **PC 端**：`画面（仅本机）` →「开启 PC 抠像」。解码之后、共享内存之前用 ONNX Runtime
  DirectML 跑同一个模型（失败落 CPU），输出合成好的 NV12，所以共享内存 contract 和两个
  虚拟摄像头后端都不用改。**DirectML 不挑厂商**，AMD / NVIDIA / Intel 都能跑；
  「抠像显卡」下拉框按 DXGI 顺序列出真实适配器，默认自动实测选最快的一块，
  也可以手动指定独显/核显。

背景五档：**虚化 / 纯色 / 图片 / 绿幕 / 透明**。视频链路没有 alpha，
「透明」的诚实含义是：**手机预览画棋盘格，推出去/虚拟摄像头写纯绿**，由会议软件或 OBS 做色键。
要真 alpha 得另做共享内存 v2 与媒体类型，当前没做。

> NPU 依赖设备上可用的 Qualcomm QNN 运行时；`BuiltinNpuAcceleratorProvider` 配不起来时
> 会自动落到 GPU/CPU，日志 tag `MattingEngine` 会写明真正起来的是哪一档。
> PC 侧日志会显示 `抠像可用（DirectML/CPU）`。

---

## 布局

```
android/          Gradle 工程
  app/src/main/java/com/camtransmitter/
    MainActivity.kt              开关 + 状态栏 + 预览比例
    pipeline/StreamPipeline.kt   唯一编排者 + 设置真相源（相机/编码器/传输层都归它）
    settings/                    StreamSettings / CameraCapabilities / SettingsDiff（纯逻辑）
    camera/CameraSelection.kt    尺寸/帧率协商，镜头枚举也归这里
    camera/Camera2Controller.kt  相机会话：预览面 + 编码器输入面挂在同一个会话上
    encode/VideoEncoder.kt       Surface 输入 → Annex-B；按「HLG10 → SDR H.264」降级链试配
    matting/MattingEngine.java   LiteRT NPU→GPU→CPU 试配（Java 包装避开 Kotlin metadata 冲突）
    matting/MattingRenderer.kt   GLES 中间面：下采样 → 分割 → 合成 → 预览/编码器
    encode/VideoCodec.kt         H264/HEVC 枚举（mime + 协议 id + 标签），只此一处定义
    transport/TcpServer.kt       监听 + 客户端探测 + 握手 + 读循环
    transport/FrameCodec.kt      帧头/握手编解码（纯逻辑，可单测）
    transport/FrameSender.kt     一个客户端的写侧（RAW / PROTOCOL 两种模式）
    transport/EncoderConfig.kt   (csd, codec) 的原子快照 —— 分开读会跨过重建拿到错配
    transport/ControlChannel.kt  控制通道 JSON 编解码
    transport/rtmp/              手机端 RTMP 服务器（AMF0 / 握手 / 块层 / FLV / 会话）
    record/                      保存到相册：队列 + MediaMuxer + MediaStore（不二次编码）
    ui/                          预览布局 + 设置面板
    diag/HdrProbe.kt             HDR 一次性探针（仅 debug 包）
    diag/CoverDisplayProbe.kt    背屏一次性探针（仅 debug 包）

pc/               PC 端（.NET，M2 起）
pc/native/        C++ 虚拟摄像头（M3/M4）
docs/             协议、共享内存契约、两个虚拟摄像头后端、RTMP 服务器、相册录制
third_party/      ffmpeg 共享库构建（不参与构建；给离线验证用：解码、`-f dshow` 枚举）
tools/dev/        ffplay-tunnel.sh、ctxtest.py、h264-nals.py
```

### 关键设计约束

- **一个相机会话 + 一个编码器 + N 个 sink。** PC 的 TCP、手机端 RTMP 服务器、相册录制
  是同一份编码结果的三路扇出，绝不第二次打开相机（相机会话是独占的），
  也绝不为了存文件再编码一次。
- **NV12 贯穿全程。** FFmpeg 和 Media Foundation 的 H.264 解码器都原生输出 NV12，
  两个虚拟摄像头也都接受 NV12，热路径上省掉一次色彩转换。
