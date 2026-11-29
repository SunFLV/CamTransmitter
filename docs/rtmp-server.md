# 手机端 RTMP 服务器

手机自己监听 `1935`，局域网里任何支持 RTMP 拉流的客户端（OBS 媒体源、ffplay、VLC……）
直接连上来取画面。**不经过 PC、不经过虚拟摄像头**，所以 OBS 连 DirectShow 那套的
问题（[dshow-backend.md](dshow-backend.md) 第 5 条）在这里完全不存在。

```
手机 ──相机──► MediaCodec(H.264) ──┬── TCP 帧包 ──► PC 客户端（原有链路）
                                    ├── RTMP 服务器 :1935 ──► OBS / ffplay / 任意设备
                                    └── 裸 FLV :27184 ─────► OBS（低延迟专用）
```

两条链路是同一个编码器、同一份编码结果的两个 sink：编码器只开一次
（相机会话独占），RTMP 不额外编码、不额外开相机。

## 地址

推流开始后手机界面第二行会显示：

```
RTMP rtmp://192.168.1.88:1935/live/cam — 2 个观看
OBS 低延迟 tcp://192.168.1.88:27184 — 1 个连接
```

- 地址里的 IP 是手机当前 Wi-Fi 的 IPv4（优先 `wlan*`，其次 site-local）。
- **RTMP 随推流启动**，没有单独开关；停止推流即停止监听。
- 端口固定 `1935`。被别的程序占用时只在这行提示，不影响 PC 那条 TCP 链路。
- 没有 Wi-Fi 时用 USB：

  ```
  adb forward tcp:1935 tcp:1935
  ```

  然后连 `rtmp://127.0.0.1:1935/live/cam`。**必须是 `forward` 不是 `reverse`** ——
  `reverse` 会让手机上的 adbd 自己也占住 1935。

## 支持的 RTMP 子集

只服务**播放（pull）**方向。客户端只做 `connect` → `createStream` → `play`。

| 项 | 支持情况 |
|---|---|
| 握手 | RTMP 3.0；complex（digest）与 simple 双路，自动判断 |
| 块层 | fmt0/1/2/3、1/2/3 字节 csid、扩展时间戳、入站 Set Chunk Size |
| AMF | AMF0 的 Number/Boolean/String/Null/Object/ECMA array/Strict array；AMF3 拒绝 |
| 命令 | `connect`、`createStream`、`play`、`deleteStream`/`closeStream` |
| 忽略 | `FCSubscribe`、`_checkbw`、`getStreamLength`（不回 `_error`） |
| 拒绝 | `publish`/`releaseStream`/`FCPublish`（本服务只读） |
| 媒体 | H.264 / AVCC，FLV `@setDataFrame` + `onMetaData` + AVC sequence header |
| 音频 | 无 |
| 鉴权 / TLS | 无（只应在可信局域网使用） |
| Enhanced RTMP / HEVC | 不支持；编码器切到 HEVC 时**暂停发送**并在界面提示 |

### 握手密钥（实测修正过，别按直觉改）

四段摘要/签名用的密钥不同：

| 用途 | 密钥 |
|---|---|
| C1 内摘要 | `Genuine Adobe Flash Player 001`（30 字节） |
| S1 内摘要 | `Genuine Adobe Flash Media Server 001`（36 字节） |
| S2 尾部签名 | `HMAC(SERVER_KEY + KEY2, C1 摘要)` 作为会话密钥 |
| C2 尾部签名 | `HMAC(PLAYER_KEY + KEY2, S1 摘要)` 作为会话密钥 |

`KEY2` 是那 32 字节常量（`F0 EE C2 4A ... 31 AE`）。**后两行不是静态密钥**：
先拿对端第一包里的 32 字节摘要当消息、本方 62/68 字节长密钥当密钥再 HMAC 一次。
摘要偏移用 schema 0（`12 + sum(buf[8..11]) % 728`，字节和，不是 BE32）。
这套组合是拿本机 `ffprobe -v trace` 对着一个 Python 小服务器逐项试出来的；
写成静态密钥时 ffprobe 的报错是 `Signature mismatch`，S1 校验反而是过的。

## 多客户端与背压

- 最多 16 个观看端（超过直接关 socket）。
- 每个会话一条读线程（握手 + 命令）+ 一条写线程（转换 + 发 socket）。
- 每个会话一个有界队列（3 帧 ≈ 30fps 下 100 ms）。队列满：
  **清空积压 → 回到「等关键帧」→ 请求一次 IDR**，绝不无限积压。
- IDR 请求有 500 ms 冷却；15 秒没有写出任何字节则断开该连接。
- socket：`tcpNoDelay`、发送缓冲 256 KB（不是 1 MB —— 太大等于把延迟藏进内核）。
- 编码配置变化（分辨率/帧率/码率/HDR 开关）：服务器检测到 csd 对象身份变化，
  让所有会话等新的 sequence header + 关键帧，**客户端不需要重连**。

编码器线程上只做一次 `offer` 入队：`VideoEncoder` 每帧新建 `ByteArray`，
所以引用可以跨会话共享。**如果将来改成复用输出缓冲，`FrameRef` 必须改成拷贝** ——
否则症状是慢客户端花屏，而且很难查。

## 延迟

局域网内预期 **150–300 ms**（网络好、观看端缓冲为 0 时），Wi-Fi 差时 500 ms 以上。

> 这个区间是**预期值，不是逐帧仪器测量值**：2026-10-18 这轮验证了正确性
> （解码零错误、重建不重连），没有测端到端延迟。另外小米 17 Pro 的编码器日志
> 报告 `FEATURE_LowLatency` 不支持，实际延迟可能偏上沿，甚至更高。

- OBS 媒体源：**网络缓冲设 0**（默认值会再加几百毫秒）。
- ffplay：

  ```
  ffplay -fflags nobuffer -flags low_delay -analyzeduration 0 \
         -probesize 32 rtmp://192.168.1.88:1935/live/cam
  ```

**达不到 Moonlight 的 10–30 ms。** 那是 UDP + 专有协议；RTMP 跑在 TCP 上，
一次 Wi-Fi 丢包就是队头阻塞，重传期间后面所有帧都得等。要那个量级得另做
UDP 链路（本仓库没有，也不在本轮范围内）。

## OBS 进线：优先用裸 FLV over TCP

如果延迟体感仍然很大，问题多半在 **OBS 的 RTMP 媒体源缓冲**，不在手机。
这时换第二条出口，它砍掉了 RTMP 握手/分块/命令层，也让 OBS 不必为 RTMP URL
维持播放缓冲：

1. 来源 → `+` → **媒体源**。
2. 取消勾选「本地文件」。
3. 输入：`tcp://<手机IP>:27184`。
4. **输入格式填 `flv`**（OBS 媒体源里叫 Input Format / 输入格式；留空有时也能探测到，但显式填更稳）。
5. FFmpeg 选项填 `fflags=nobuffer`（有这一栏的 OBS 版本）。
6. 网络缓冲设 **0**，勾上「重新连接」/「播放时重新连接」。

手机界面第二行现在会同时显示 RTMP 和这条 TCP 地址；两条出口可以同时用。
端口 `27184` 被占时只影响这一行，RTMP 和 PC 那条 TCP 链路不受影响。

### PC 端出口（延迟最低，推荐 OBS 用这个）

如果 PC 软件已经在跑，**不要再让 OBS 去连手机**：手机 → PC 的自定义 TCP
本来就是整条链路里延迟最低的一段，PC 软件现在把收到的 H.264 包直接转成
裸 FLV over TCP，OBS 连本机即可：

```
tcp://127.0.0.1:27185
```

OBS 媒体源设置和上面一样（取消「本地文件」、输入格式 `flv`、
FFmpeg 选项 `fflags=nobuffer`、网络缓冲 0）。这条通道：

- 只绑 loopback，不经过局域网，也不经过 RTMP 服务器；
- 不经过虚拟摄像头，所以不受 OBS 对 DirectShow 支持的限制；
- 和 PC 预览/虚拟摄像头吃的是同一份手机包，不额外编码；
- PC 软件界面会显示 `tcp://127.0.0.1:27185 — N 个 OBS 连接`。

> ⚠️ 这条 TCP 通道送的是**手机原始 H.264 包**，不经过 PC 抠像。
> 如果 OBS 要看到 PC 抠像后的画面，用 PC 面板的 **「打开 OBS 采集窗口」**，
> OBS 里用「窗口采集」选 `CamTransmitter OBS`。这条是零重编码的，
> 不用为了抠像再压一遍 H.264。

USB 连线没有 Wi-Fi 时：

```
adb forward tcp:27184 tcp:27184
```

然后 OBS 填 `tcp://127.0.0.1:27184`。还是 `forward` 不是 `reverse`。

### 为什么不是 SRT / WebRTC / NDI

- **SRT**：OBS 原生支持，确实能到 200–500ms，但手机端要引入 libsrt 的 JNI 库，
  AAR 体积和构建复杂度都比这条裸 FLV 出口高一个量级。
- **WebRTC**：延迟最低，但要在手机上跑完整 ICE/DTLS/SRTP 栈，等价于换一条产品路线。
- **NDI**：OBS 要装 obs-ndi 插件，发送端要 NDI SDK（有授权要求），局域网带宽也吃得凶。

裸 FLV over TCP 不是最漂亮的方案，但它复用了已经验证过的 H.264 编码和 FLV 封装，
改动面最小、能立刻验证。

## OBS 设置（RTMP 兼容路）

1. 来源 → `+` → **媒体源**（Media Source），不要用「视频采集设备」。
2. 取消勾选「本地文件」，在「输入」里填 `rtmp://<手机IP>:1935/live/cam`。
3. 「网络缓冲」设 **0**；勾上「重新连接」/「播放时重新连接」。
4. 音频不需要（本服务没有音轨）；如果 OBS 提示找不到音轨是正常的。

**不要**试图让 OBS 走 DirectShow 虚拟摄像头来看 RTMP —— RTMP 是 OBS 自己拉的，
和虚拟摄像头是两个完全独立的入口。

## 故障排查

| 现象 | 先看什么 |
|---|---|
| 连不上 | 手机界面那行是不是 `RTMP rtmp://...`；端口 1935 是否被占（会显示提示） |
| 连上没画面 | 手机是否在 HDR/HEVC 模式（RTMP 只支持 H.264）；切回 SDR |
| `Signature mismatch` | 握手密钥表写错了；日志里有 `C1 version=... digest=ok -> complex/simple` |
| `Error decoding the extradata` | avcC 里 PPS 计数写错（必须是 1 字节，没有 3 位保留位） |
| `Invalid NAL unit size` | 同上 —— 解码器初始化失败后会把 AVCC 当 Annex-B 拆 |
| 画面卡住但 PC 正常 | 该观看端跟不上；看日志有没有「观看端跟不上，丢弃积压」 |
| 改了分辨率之后黑一下 | 正常：等新的 sequence header + IDR，通常几百毫秒 |

日志 TAG：`RtmpServer` / `RtmpSession`。每个会话第一条就是握手判定。

## 代码位置

```
android/app/src/main/java/com/camtransmitter/transport/rtmp/
    Amf0.kt            AMF0 编解码（纯逻辑）
    RtmpHandshake.kt   S0/S1/S2 + C2 校验（纯逻辑）
    RtmpChunkReader.kt 入站块解析
    RtmpChunkWriter.kt 出站块封装
    Avc.kt             Annex-B ↔ AVCC、avcC 构造
    Flv.kt             FLV 视频/数据载荷
    RtmpServer.kt      监听、多客户端、csd 换代、HEVC 门控
    RtmpSession.kt     单连接：命令、队列、写线程、看门狗
    LocalIpv4.kt       局域网地址探测
```

接线在 `pipeline/StreamPipeline.kt`：`startLocked` 里在 `TcpServer` 之后启动，
`stopLocked` 里在编码器停止之后关闭；`onFrame` 里**先**喂 RTMP、**再**写 TCP，
因为 TCP 那条路的写是同步阻塞的（已知限制），顺序反过来会拖住 RTMP。
