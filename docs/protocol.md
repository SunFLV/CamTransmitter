# 线路协议 v1

手机（服务端）和 PC（客户端）之间一条 TCP 全双工连接上的所有字节。

- **USB 模式**：`adb forward tcp:27183 tcp:27183`，PC 连 `127.0.0.1:27183`
- **Wi-Fi 模式**：PC 连手机局域网 IP 的 `27183`，字节流完全一样，**协议层不知道也不关心走的是哪条**

设计仿 scrcpy：单连接、全双工，握手后帧和控制消息在同一条流上按类型分流。
握手阶段是定长二进制，帧头是定长二进制，**只有控制通道用 JSON** —— 一次会话就几十条消息，
可调试性比省那点字节重要得多。

所有多字节整数一律**小端**。

## 实现状态

| 节 | 状态 |
|---|---|
| §1 握手 | ✅ 已实现（`jsonPayload` 里的 `cameras[]` 还没做，见下） |
| §2 帧包 | ✅ 已实现（`flags` bit1 用于标记 HEVC，bit2 预留未用） |
| §3 控制通道 | ✅ 已实现 |
| §4 连接与重连 | ✅ 已实现（PC 侧重连逻辑属于 M2） |

验收工具：`py -3 -X utf8 tools/dev/ctxtest.py 192.168.1.64:27183`。握手、帧头、
控制通道、`evt:state` 回灌全在它覆盖范围内 —— `ffplay` 那条路完全覆盖不到协议这半边。

---

## 0. 先决条件：两种客户端怎么自动区分

同一条端口上要同时服务两种客户端，**靠探测而不是开关**：

| 客户端 | 行为 | 识别方式 |
|---|---|---|
| **裸流** | 连上就只读，**一个字节都不发**。`ffplay -f h264 tcp://…` 就是这种 | 接入后 200ms 内没收到任何字节 |
| **协议** | 连上先发 `CTXP` 握手 | 头 4 字节是 `CTXP` |

不做手动开关的理由：开关会让用户忘了切回 `ffplay`，而那种故障表现为「画面全花」，
离真正的原因（对面把帧头当码流解了）很远。设置面板保留手动覆盖仅供排障。

两个实现上的硬要求：

- **探测必须在独立线程上做，绝不能堵住 accept 线程。** 否则旧客户端还连着时，
  新客户端要等满 200ms 才被 accept，看起来像「连不上」。
- **握手必须在把客户端发布给编码器之前写完。** 发布之后编码器随时可能写进来一帧，
  那一帧会插在握手前面，PC 端就会把帧头当握手字节解析 —— 一次性毁掉整条连接。
  第一帧的保证见 §4。

---

## 1. 握手

### 1.1 PC → 手机

```
offset  size  field
0       4     magic = "CTXP"   (0x43 0x54 0x58 0x50)
4       1     protocolVersion = 1
5       1     flags            bit0 = 客户端支持控制通道
                               bit1 = 客户端支持接收统计回传
```

版本不一致时手机**直接断开**，不猜也不降级 —— 两边的帧头布局可能不同，
硬撑下去只会让问题更难查。

### 1.2 手机 → PC

```
offset  size  field
0       4     magic = "CTXV"
4       1     protocolVersion       必须与请求的一致
5       1     codec                 0=H264  1=H265
6       1     reserved              0
7       1     reserved              0
8       4     jsonLength            u32
12      N     jsonPayload            UTF-8
```

> ⚠️ **握手里的 `codec` 只是「接入那一刻」的编码，不能拿它当解码器的初始化依据。**
> 用户开 HDR 时整条流会在连接中途从 H.264 换成 HEVC，而握手早在那之前就发完了。
> **解码器初始化只认配置包上的 `FLAG_CODEC_HEVC`**（见 §1.3）。
> 这里的 `codec` 和 `jsonPayload.codec` 是给 PC 端做「连接摘要/日志」用的。

`jsonPayload` 结构：

```jsonc
{
  "protocolVersion": 1,
  "deviceName": "Xiaomi 25098PN5AC",
  "androidSdk": 36,
  "codec": "h264",
  "current": { /* 见 §3 的 settings 对象；能力还没读到时为 null */ },
  "caps":    { /* 见 §3 的 caps 对象；同上 */ }
}
```

> ⚠️ **`cameras[]` 完整多摄列表还没实现。** 本轮只给「当前摄像头」的能力表。
> 多摄枚举要连物理镜头的焦距→等效倍率映射一起做（`README` 里那张镜头表），
> 那是镜头锁定那一步的活。PC 端填下拉框用当前的 `caps` 已经够 ——
> 换摄像头本来就要重发 `evt:caps`。

`caps` 里的 `sizes` / `fpsRanges` 必须是**设备自己声明的列表**，不能是我们编的：
相机不接受任意尺寸，PC 端下拉框里出现设备给不了的值就会以 `onConfigureFailed` 失败，
而那个回调不给原因，查起来很痛苦。

### 1.3 编解码配置包（type=1）

SPS/PPS 走**独立的 `type=1` 包**，不拼进 IDR 的 payload。

- 发送时机：**紧跟在配置可用之后的第一个关键帧之前**，以及每次 SPS/PPS 变化时
  （换分辨率 → 重建编码器 → 新的 SPS/PPS）。
- PC 端在收到配置包之前**不要尝试解码**（见 §4 的不变式）。
- **包上的 `flags` bit1（`FLAG_CODEC_HEVC`）说明这段配置是 HEVC 还是 H.264。**
  这是解码器初始化的**唯一权威依据**。

> **为什么编码格式跟着配置包走，不放进状态 JSON**：`evt:state` 和配置包是两条独立的
> 消息，配置包**完全可能先到**。PC 要是等 `evt:state.settings.hdr` 才知道该建 HEVC 解码器，
> 就会拿 H.264 解码器去啃 HEVC 的 SPS/PPS —— 表现为「打开 HDR 就黑屏」。
> 跟着包走就没有这个顺序问题。
>
> `evt:state.settings.hdr` 仍然要发，那是给**界面**用的（PC 面板要显示开关状态）；
> 两者职责不同：**界面认 JSON，解码器认 flag**。

> 早期设计里 `flags` 的 bit1 表示「本包 payload 开头含有 SPS/PPS」，现在不用了：
> 独立包更干净，也不用让解码侧从 payload 里剥 NAL。同一个位现在改指编码格式。
> 裸流模式（§5）下仍由发送方在 IDR 前重新插入 SPS/PPS，那是给 `ffplay` 用的。

**CSD 布局随编码格式而变**，PC 端解析时要注意：

| 编码 | `csd-0` | `csd-1` |
|---|---|---|
| H.264 | SPS + PPS | *（空）* |
| HEVC | VPS + SPS + PPS | *（空）* |

HEVC 把三段 NAL 全塞进 `csd-0`，所以手机侧是**循环读 `csd-N` 直到读空**再拼起来的，
不是固定读两槽。实测：SDR H.264 是 2 段共 32 字节，HDR HLG10 是 1 段共 84 字节。

---

## 2. 帧包

握手之后所有数据都是这种包。**没有长度前缀之外的分帧标记**，所以必须严格按
`16 + size` 消费，多读一个字节整条流就废了。

```
offset  size  field
0       1     type     0=视频  1=编解码配置  2=控制JSON  3=ping  4=pong
1       1     flags    bit0 = 关键帧(IDR)
                       bit1 = 本包是 HEVC（**只对 type=1 配置包有意义**，见 §1.3）
                       bit2 = 保留（早期设计为「重复帧」）
2       2     reserved 0
4       8     ptsUs    取自 Camera2 的 SENSOR_TIMESTAMP，单位微秒
12      4     size     u32，payload 字节数
16      size  payload
```

**视频 payload 就是 MediaCodec 原样输出的 Annex-B 字节**（协议模式下**不含** SPS/PPS，
那些在 `type=1` 包里），不重封装、不转 AVCC。这样同一个 buffer 可以直接喂给：

- TCP 帧包
- 手机端 RTMP 服务器（`transport/rtmp/`）：编码线程上只把 buffer 引用入队，
  Annex-B → AVCC 和 FLV 封装都在**每个观看端的写线程**上做，见 [rtmp-server.md](rtmp-server.md)

`size` 上限 1 MB。超过或为负时手机**直接断开** —— 帧头后面该跟多少字节已经无从得知，
「猜」会一路错到底。

`flags` 和 `info.flags` 的对应关系（RTMP 服务器判断关键帧时用的是同一套）：

| MediaCodec.BufferInfo.flags | 帧包 flags |
|---|---|
| `BUFFER_FLAG_KEY_FRAME` | bit0 |
| `BUFFER_FLAG_CODEC_CONFIG` | 不单独发包，转成 `type=1` |
| 无 | 0 |

**转给 RTMP 时 `info.flags` 必须原样带上**，尤其是 keyframe 位：
不设会让观看端一直等到下一个 IDR（服务器在 `waitingForKeyframe` 期间会把 P 帧丢掉），
而且要保证 sequence header（SPS/PPS）先于关键帧发出 —— 两者都由
`transport/rtmp/RtmpSession` 按 csd 对象身份变化自动处理。

---

## 3. 控制通道

`type=2`，payload 是 UTF-8 JSON。双向复用同一条流。

### 3.1 命令（PC → 手机）

**只有两条**：

| 消息 | 说明 |
|---|---|
| `{"cmd":"set","seq":12,"settings":{…}}` | 改设置。`settings` 是**补丁**，只带要改的字段 |
| `{"cmd":"requestKeyframe","seq":13}` | `PARAMETER_KEY_REQUEST_SYNC_FRAME` |

心跳是裸包不是命令：PC 发 `type=3`（无 payload），手机回 `type=4`。

#### 为什么 `set` 是补丁而不是每个字段一条命令

早期设计是 `setResolution` / `setFps` / `setBitrate` / `setZoom` / `setLens` / … 一字段一命令。
改成单条 `set` + 补丁对象，解决三个问题：

1. **多字段变更原子化。** 设置面板一次性提交整份表单（用户可能同时动了分辨率和帧率），
   补丁式让它们合成**一次**变更、走一条重建路径。分开发就可能出现「改了分辨率、
   帧率那条还在路上」的中间态被重建两次。
2. **PC 不需要先抄一遍当前值。** 要求发完整设置的话，PC 得先读一遍手机当前状态再改，
   既多一次往返，又引入「抄的时候状态已经变了」的竞态。
3. **一条解析路径**，而不是十几条各自会漂移的路径。

#### `settings` 补丁的字段

```jsonc
{
  "cameraId": "0",            // string
  "physicalId": "2",          // string；"" = 回逻辑摄像头；不给 = 不改
  "width": 1920, "height": 1080,
  "fps": 30,
  "bitrate": 6000000,         // bit/s
  "zoom": 2.0,                // float，倍率
  "stabilization": 1,         // CONTROL_VIDEO_STABILIZATION_MODE_*；-1 = 不设置
  "afMode": 3,                // CONTROL_AF_MODE_*；-1 = 不设置
  "exposureCompensation": 0,  // 档位索引，**不是 EV 值**
  "hdr": false,               // 见下
  "mattingEnabled": false,    // 手机端抠像开关；true 时相机输出改走 GLES 中间面
  "mattingBackground": "blur" // blur / solid / image / green / transparent
}
```

`mattingEnabled` 和 `mattingBackground` 也出现在 `evt:state.settings` 与握手 `current`
里（都是**真实生效值**）。背景字符串 `transparent` 不表示码流带 alpha：
手机预览画棋盘格、推出去写纯绿，由接收端做色键。手机端抠像打开时 HDR 一律收敛为 `false`。

`hdr:true` 请求的是 **HLG10**（HEVC Main10 + BT.2020 + HLG 传输函数）。
这是个**请求，不是保证**：两道闸门任意一道不过就会收敛回 `false`，
`evt:state` 里如实回灌 `hdr:false` 且 `ok` 仍是 `true`。

1. **相机声明的档位里有 HLG10**（`caps.hdr`）—— 静态可判，PC 端拿它决定开关能不能点。
2. **编码器真能配出 10-bit** —— **只能运行时知道**。这台设备（SM8850）的 Codec2 组件
   在 XML 里**0 条 profile 声明**，静态查不出来，所以手机上备了一条 SDR 兜底分支：
   HLG10 配不上就自动退回 SDR H.264 并**记住这次失败**（`hdrBroken` 闩锁），
   之后所有 HDR 请求一律直接按 `false` 收敛，不再反复重建。

> ⚠️ 降级链是 **HLG10 → SDR H.264**，不是「HDR10 → HLG10 → …」。
> 真机探针实测：相机**声明了** HDR10(PQ)（`dynamicRangeProfiles` 里有 `64`）
> 但**编码器拒绝**它，HLG10 反而成功且确实是 10-bit。PQ 那一档已从链里去掉了。

**字段名写错会报错，不会静默。** `set` 里出现上面清单之外的键，手机回
`evt:error` + `code: "BAD_REQUEST"`。这条是刻意的：静默忽略的话，
PC 端把 `bitRate` 写成 `bitrate` 这类笔误会变成「什么都没改」而手机还回 `ok:true`，
排查方向会整个跑偏。

### 3.2 事件（手机 → PC）

| 消息 | 说明 |
|---|---|
| `evt:state` | **唯一的状态广播**，所有状态变化都走这条，含手机端自己改的 |
| `evt:caps` | 能力表。客户端接入时发一次；`cameraId`/`physicalId` 变化后重发 |
| `evt:error` | `{"evt":"error","seq":12,"code":…,"msg":…}` |

#### `evt:caps`

```jsonc
{
  "evt": "caps",
  "caps": {
    "cameraId": "0",
    "sizes": [{"w": 1920, "h": 1080}, …],   // 设备自己声明的，别编
    "fpsRanges": [{"lower": 30, "upper": 30}, …],
    "zoom": {"min": 0.7, "max": 10.0, "viaZoomRatio": true},
    "stabilizationModes": [0, 1, 2],        // CONTROL_VIDEO_STABILIZATION_MODE_*
    "afModes": [0, 1, 2, 3, 4, 5],          // CONTROL_AF_MODE_*
    "exposure": {"min": -24, "max": 24, "stepEv": 0.1667},
    // 物理镜头，带**名字和等效焦距**。空数组 = 这台机器锁不了物理镜头。
    //   label/display 是手机算的：要 LENS_INFO_AVAILABLE_FOCAL_LENGTHS +
    //   SENSOR_INFO_PHYSICAL_SIZE 才推得出来，PC 端拿不到这些原始数据。
    //   zoomVsMain 是相对主摄（等效焦距最接近 26mm 的那颗）的倍率。
    //   焦距按 135 画幅对角线 43.27mm 换算成等效 35mm。
    "lenses": [
      {"id": "3", "label": "超广角", "display": "超广角 0.8×",
       "focalMm": 2.57, "focal35mm": 17.8, "zoomVsMain": 0.78},
      {"id": "2", "label": "主摄", "display": "主摄 1.0×",
       "focalMm": 6.62, "focal35mm": 22.9, "zoomVsMain": 1.0},
      {"id": "4", "label": "长焦", "display": "长焦 5.0×",
       "focalMm": 17.42, "focal35mm": 115.0, "zoomVsMain": 5.02}
    ],
    "hdr": true,                            // 相机有没有声明 HLG10；false 时 PC 把开关置灰
    "dynamicRangeProfiles": [64, 1, 2]      // 原始档位 id：64=HDR10(PQ) 2=HLG10 1=STANDARD
  }
}
```

#### `evt:state`

```jsonc
{
  "evt": "state",
  "seq": 12,          // 触发这次广播的 PC 意图序号；手机端自己改的 / 启停引起的为 null
  "ok": true,         // 这个意图有没有被接受
  "reason": null,     // ok=false 时说明原因
  "running": true,    // 流水线在不在跑
  "settings": { /* 与 §3.1 同名字段，但都是**真实生效值** */ }
}
```

三条要守住的语义：

- **`settings` 是真实生效值，不是请求值。** 被设备钳制过的（要 24fps 但设备只有 25）
  在这里就显示 25，而且 `ok` 仍然是 `true` —— 那不是「拒绝」，是「照做了，
  但设备给的就是这个值」。
- **拒绝也发，且带 `ok:false` + 真实未改动的状态。** 当前会被拒绝的只剩：
  换物理镜头（还没实现）。静默接受会让 PC 长期显示一个根本没生效的设置。
- **「钳制」和「拒绝」是两回事，别混。** 请求 `hdr:true` 但编码器编不出 10-bit，
  走的是**钳制**（`ok:true` + `hdr:false`），因为手机确实照做了、只是设备只给到这个程度。
  这条区分很要紧：PC 面板靠 `hdr` 值判断开关该显示开还是关，靠 `ok` 判断
  「这条命令本身有没有被理解」。
- **PC 只渲染 `evt:state`，从不乐观更新。** 「两边任一方改了都自动同步」由此结构性成立，
  不需要任何额外的同步代码。

`seq` 让 PC 能认出「这条状态是我那次改动产生的」。每条命令**恰好换回一条 `evt:state`**
（`requestKeyframe` 只改状态不改设置，也回一条），PC 不必为任何命令写特例。

### 3.3 重建时序

改分辨率/帧率会触发冷重建，顺序**必须**是：

1. 停相机会话（先停相机，因为会话里挂着旧的编码器输入面）
2. 停旧 MediaCodec
3. 新 MediaFormat → 新 MediaCodec → 新 `createInputSurface()`
4. 用新编码器面重建相机会话
5. 发新的 `type=1` 配置包
6. 发 IDR

第 5、6 步不能省：PC 端在收到配置包之前解不了码，如果接下来等的是 1 秒后的周期性关键帧，
用户就会看到 1 秒黑屏。中间那几帧画面上瞬时的停顿是不可避免的（相机会话确实重建了），
但**连接不断、PC 端不重连**，这是验收标准。

实测（1920×1080 → 1440×1080）：整条序列 164ms，命令到达后 1ms 内开始，
同一条 TCP 连接全程未断。

---

## 4. 连接与重连

- 手机端 `TcpServer` 同一时间只服务一个客户端，**新连接顶掉旧的**
- **客户端一连上，手机必须立刻发 SPS/PPS 并强制一个 IDR。**
  PC 是中途接入的，此刻流已经在跑，它拿到的头几个包全是引用 SPS/PPS 的 P 帧，
  解码器会一路报 `non-existing PPS 0 referenced` 直到下一个周期性关键帧（I 帧间隔 1 秒）。
- 光靠「接入时请求一个 IDR」**不够**：从客户端注册进来到 IDR 真正产出之间还有约一帧的
  窗口，中间会漏出去一两个 P 帧。所以发送侧做硬保证 ——
  **客户端看到的第一个包一定是 `type=1` 配置包，第一个视频包一定是关键帧。**
  这是 M2 依赖的协议不变式，`ctxtest.py` 每次都会检查它。
- 手机端停止推流时**直接把连接断掉**（不发 `evt:state`），PC 按本节重连。
  PC 端断开后重连即可，**手机会接受新连接并从头开始握手**，不要求手机重启
- **隧道方向别搞反**：是 `adb forward tcp:27183 tcp:27183`（PC 监听 → 手机），
  不是 `adb reverse`。用 reverse 会让 adbd 占住手机上的 27183，App bind 时
  `EADDRINUSE`。`adb forward` 的规则在设备重新插拔后会失效：PC 端必须监听
  `adb track-devices` 并在每次设备重新出现时重发。**绝不假设隧道还在**
- 心跳：PC 端 2 秒没收到任何包就发一个 `type=3` 裸包，手机回 `type=4`。
  编码器的 `KEY_REPEAT_PREVIOUS_FRAME_AFTER=100ms` 保证了画面静止时也有帧，
  正常情况下不会触发心跳

---

## 5. 裸流模式是 v1 的严格子集

`ffplay -f h264 tcp://…` 走的那条路没有握手、没有帧头，直接吐裸 Annex-B。
它不是一次性的临时代码：

- 它发出去的每字节，都是 `type=0` 包 payload 的内容（外加 IDR 前的 SPS/PPS 前置）
- 每个 IDR 前重新插入 SPS/PPS，正是 §1.3 那个独立配置包想表达的语义
- `ffplay -f h264` 能解，就说明编码器和传输层是通的，剩下的是封帧

**实测的等价性证据**：`ctxtest.py --dump` 把收到的 `type=1` 和 `type=0` 包按顺序倒进一个文件，
`ffprobe` 对它的判读和对裸流的判读完全一致（`h264 (High), yuv420p, 1920x1080`，零解码错误）。
两条路发的是同一批字节，只是包了一层壳。
