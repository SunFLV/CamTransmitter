# 保存视频到相册

推流的同时，把**已经编码好的那一份数据**封装成 MP4 写进手机相册。
不是 MediaRecorder、不是第二路编码，只是给同一个编码器输出加了一个 sink：

```
相机 → MediaCodec ─┬─ TCP 帧包 ──► PC
                   ├─ RTMP :1935 ─► OBS / 任意设备
                   └─ MediaMuxer ─► Movies/CamTransmitter/（相册）
```

`MediaMuxer` 只做 Annex-B → MP4 的**封装**，CPU 成本约等于一次磁盘写。
这也是这个功能的前提：用户要的就是「别为录制再编一次」。

## 用法

主界面按钮排第 4 个按钮 **保存视频 / 停止保存**。

- 空闲时按下：只记开关，下次开始推流时一并录制。
- 推流中按下：立刻开始（并请求一个 IDR，不用等周期关键帧）；再按一次停止并收尾。
- 开关存在这台手机的 `SharedPreferences`（`camtransmitter.ui`），**不发给 PC**。
- 录制状态在界面**单独一行**显示（RTMP 那行下面），不和 PC / RTMP 的状态互相覆盖。

## 文件

- 位置：`Movies/CamTransmitter/`
- 名字：`CamTransmitter_yyyyMMdd_HHmmss.mp4`；同一秒内分段会加 `_2`、`_3`
- 写入期间 `IS_PENDING=1`：相册里**看不到**半成品；`muxer.stop()` + `release()` +
  关闭 fd 之后才置 0 发布
- 没有音轨（App 本身没有音频），相册里显示为静音视频

## 平台门槛与权限

只支持 **Android 10（API 29）及以上**。分区存储下，写自己 `insert` 的 pending 行
**不需要任何存储权限**，所以 manifest 里没有 `WRITE_EXTERNAL_STORAGE`，也没有
`READ_MEDIA_VIDEO`。

API 24–28 上按钮置灰并提示「保存视频需要 Android 10 及以上」。刻意不做旧存储权限那条路：
那需要额外申请写外部存储，且无法在现有真机上验证。

## 自动分段

`MediaMuxer` 的轨道格式（分辨率 / 编码格式 / CSD）**一旦 addTrack 就不能改**。
所以编码器重建时（改分辨率、帧率、HDR、物理镜头），录制会：

1. 结束当前 MP4 并发布；
2. 丢掉后面不属于新格式的帧；
3. 等**下一个关键帧**再开新文件。

PC 的 TCP 连接和 RTMP 观看端**全程不重连、不中断** —— 分段只发生在相册这一路。
**码率变化不会分段**（它是热更新，编码器不重建）。

## 方向

编码出来的像素是相机原始方向，和屏幕怎么显示无关。为了相册里正着播，MP4 会写
rotation 元数据（`MediaMuxer.setOrientationHint`）：

- 后摄：`(SENSOR_ORIENTATION - 屏幕旋转 + 360) % 360`
- 前摄：`(SENSOR_ORIENTATION + 屏幕旋转) % 360`（前摄镜像无法用这个字段表达，不处理）

**只写元数据，一个像素都不转**，PC 和 RTMP 拿到的码流和以前完全一样。
这和 PC 端「画面旋转」是**两套设置**：那个作用在 PC 解码后的 NV12 上，只影响那台电脑；
这个只影响手机相册里那个文件的播放姿态。

## 背压与性能

- 编码器线程上只做一次 `offerFrame`：**不阻塞**。队列上限 32 帧 / 32 MB（约 1 秒）。
- 队列满：清空积压 → 丢到下一个关键帧 → 继续。录出来的片子有一个洞，但从 IDR 能接上；
  **绝不反压编码器**，否则 PC 和 RTMP 一起被拖慢。
- 真正的 IO 全在 `"video-record"` 线程（后台优先级）。
- 正常运行时丢帧数应为 0；超过说明存储太慢或写入被系统限流。

## 失败处理

**录制失败只影响录制。** 相册写入失败、磁盘满、行被别的程序删掉……都会：

1. 尽量先把已经写进去的部分收尾发布（写样本失败时会试一次正常 `finish()`）；
2. 回灌一条中文错误，界面那一行显示原因；
3. 录制线程自行退出，**推流、RTMP、PC 全部照常**。

用户重新按下「保存视频」即可再试一次。

## 进程被杀

写入中的 pending 行会留在 MediaStore 里（相册看不见，但占磁盘）。下次 App 启动时
`MediaStoreVideoStore.cleanupStalePendingOnce` 在后台线程删掉所有
`IS_PENDING=1 AND DISPLAY_NAME LIKE 'CamTransmitter_%'` 的残留行，每个进程只做一次。

**注意查询方式**：Android 11 起 MediaProvider 默认把 pending 行从查询结果里剔掉
（`MATCH_PENDING` 默认 = `MATCH_EXCLUDE`），普通 `query` 拿 `IS_PENDING=1` 去查一行都返回不了 ——
条件看着对，实际永远清不掉。所以 API 30+ 走 `Bundle` 查询并显式
`putInt(MediaStore.QUERY_ARG_MATCH_PENDING, MediaStore.MATCH_INCLUDE)`；API 29 没有这个参数，
沿用 5 参 `query`。这个坑已经踩过（真机上残留文件一直留着），改清理逻辑时别退回去。

## 排查

| 现象 | 先看什么 |
|---|---|
| 相册里找不到文件 | 是否还在录（`is_pending=1`）；停止后是否马上看（媒体库有扫描延迟） |
| 状态行显示「等待关键帧…」 | 编码器还没出 CSD/IDR；HDR 切换后要等新编码器起来 |
| 出现「保存视频失败：…」 | 磁盘空间、MediaStore 是否被清理类软件限制；推流不受影响 |
| 改了分辨率之后有两个文件 | 正常：轨道格式变了只能分段 |
| 画面方向不对 | 相机上报的 `SENSOR_ORIENTATION`；前摄镜像不支持 |
| 忘记关掉 | 进程首次启动会清理残留 pending 行（日志 TAG `MediaStoreVideo`） |

日志 TAG：`VideoRecorder`（开段/收段/丢帧）、`Mp4Segment`（muxer 失败）、
`MediaStoreVideo`（相册行操作）、`RecordSource`（方向读取）。

## 代码位置

```
android/app/src/main/java/com/camtransmitter/record/
    RecordingStatus.kt      回灌界面的状态快照（不进协议）
    RecordSource.kt         SENSOR_ORIENTATION → MP4 rotation hint
    MediaStoreVideoStore.kt 插 pending 行 / 发布 / 删除 / 清理残留
    Mp4Segment.kt           一个打开中的 MP4（轨道格式、PTS、收尾/回滚）
    VideoRecorder.kt        队列 + 录制线程 + 状态机
```

接线在 `pipeline/StreamPipeline.kt`：

- `startLocked` 在 `TcpServer` / RTMP 之后按需建录制器；失败只降级。
- `attachLocked` 的每帧回调顺序是 **RTMP → 录制（非阻塞）→ TCP（同步阻塞）**，
  并顺带读一次 `RecordSource`。
- `stopLocked` 在编码器之后 `stopAndWait(1200ms)`，让队列里剩下的帧写完再拆 RTMP。
- `setSaveVideo` / `setDisplayRotation` 是界面入口，都串到 pipeline 线程
  （`setDisplayRotation` 是一次 volatile 写入，例外）。
