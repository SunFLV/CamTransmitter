# DirectShow 虚拟摄像头（Windows 10 那条路）

PC 端有两个虚拟摄像头后端，各自一个 DLL、各自一个 CLSID、各自一个宿主：

| | `CamTransmitterVcamSource.dll` | `CamTransmitterVcamDshow.dll` |
|---|---|---|
| 技术 | Media Foundation | DirectShow 采集源滤镜 |
| 跑在 | **session 0 的 svchost**（Frame Server 服务，`NT AUTHORITY\LocalService`） | **消费进程内**（OBS / Chrome / ffplay……） |
| 系统要求 | Windows 11（`MFCreateVirtualCamera`） | **Windows 10 也行** |
| 注册形状 | `HKLM\…\CLSID\{A3F1C8E2-…}\InprocServer32` | 同一个键 **加上** `…\CLSID\{860BB310-…}\Instance\CamTransmitter\CLSID`（设备类别） |
| 共享内存段 | `Global\CamTransmitter.VCam.v1` | `Local\CamTransmitter.VCam.v1` |
| 能被谁看到 | 走 MF 的应用（相机 App、新版 Teams、Chrome） | 走 DirectShow 的应用（OBS、Zoom、Chrome、微信、旧版 Teams、ffmpeg） |
| 常驻进程 | 有（Frame Server 自己起） | **没有** —— 装了就在 |

本文只讲 DirectShow 这一侧。共享内存契约本身在 [shmem-contract.md](shmem-contract.md)，
两边**同一份实现**（`ShmemFrameSource`），布局一条不改。

---

## 1. 为什么 Win10 只能走这条路

`MFCreateVirtualCamera` 是 Windows 11 才有的 API（`mfvirtualcamera.h` 在 Win10 的 SDK 里
就不存在）。用户态能做的只有一件事：**注册一个 DirectShow 采集源滤镜**，
把它放进 `CLSID_VideoInputDeviceCategory` —— 那是所有按 DirectShow 枚举摄像头的应用
看设备列表的地方。

要让任何应用（包括 Win10「相机」App、新版 Teams）都看到它，只有内核态 AVStream/UVC
驱动一条路，而那要 EV 证书签名、要装驱动。**这条路我们不走，所以那两个应用看不到它 ——
这是记录在案的上限，不是待修的 bug**（见 §6）。

### 为什么是「手写 COM」而不是 baseclasses

SDK 里 `strmbase.lib`（x64/x86/arm64）都在，但 **`streams.h` / `amfilter.h` / `source.h`
在整个 Kits 树和 VS BuildTools 里都不存在** —— 没有头就没有 ABI，那个 `.lib` 单独用不了。
而这台机器 `github.com` 不可达，vendor 一份 baseclasses 或者 fork
`UnityCapture` 都做不到（README「这台机器的网络限制」第 3 条早就预告过）。

于是：`IBaseFilter` / `IMediaFilter` / `IPersist` / `IAMFilterMiscFlags` / `IPin` /
`IEnumPins` / `IEnumMediaTypes` / `IAMStreamConfig` / `IKsPropertySet` 全部手写，
自己起推流线程、自己用下游的分配器。用得到的只有 `dshow.h` / `strmif.h` /
`dvdmedia.h` 和 `quartz.lib` / `strmiids.lib`，这些系统里都有。

---

## 2. 滤镜长什么样

- **一个输出脚**（`kCapturePinName`），**只声明 NV12**，BT.709 video range，
  和 MF 那侧同一个像素布局。加 YUY2/RGB24 是以后的事（真消费者要了再说，
  现在多声明一种就多一条要维护的协商路径）
- 媒体类型用 `VIDEOINFOHEADER2`（`FORMAT_VideoInfo2`）：`biCompression = 'NV12'`、
  `biHeight` **正数**（= 顶朝下，和 DShow 的老约定一致）、`AvgTimePerFrame = 10000000/fps`、
  `biSizeImage = w*h*3/2`
- **`stride` = 宽度**（紧密排列）。共享内存契约里的 stride 就是这个值
- 几何在**建脚的时候读一次** `vcamrc`，之后固定。应用要一个和声明不符的尺寸时
  `SetFormat`/`QueryAccept` 直接 `VFW_E_INVALIDMEDIATYPE`（宁可在连接期失败，
  也不要一个「小一点但正常」的画面）。**帧率不卡**，只记一笔 —— 实际节奏由样本
  时间戳表达，为一个 `AvgTimePerFrame` 把连接拒掉会让摄像头在那个应用里彻底不可用
- 改尺寸的正确路径：PC 端界面改 → **在消费应用里重新打开一次摄像头**。
  DirectShow 不会中途改媒体类型，这是协议本身的限制，不是我们的
- **`AMPROPSETID_Pin` 的 `IKsPropertySet` 回答了 pin category**
  （`PIN_CATEGORY_CAPTURE`）：`ICaptureGraphBuilder2::FindPin` 那类应用靠它找脚。
  不实现的话，某些应用会把我们的脚当成预览脚，症状是「有设备、连上没画面」

### 时间戳是 0 基流时间（**故意**和 MF 不同）

MF 那侧盖的是 `MFGetSystemTime()` 的**绝对**时间（QPC）。DirectShow 的约定是
sample 时间 = **流时间**，渲染器按 `IMediaFilter::Run(tStart)` 起算。
所以这里发的是 `index * (10000000/fps)`，从 0 开始，每帧 `[start, end)` 跨一格，
每次 `Run` 恰好一次 `NewSegment`，首帧 `IsDiscontinuity`。

**别把两边「统一」起来** —— 各自是各自协议的约定，统一的结果是两个后端里一定有一个错。

---

## 3. 注册表形状

`DllRegisterServer` 写**两半**，缺一不可（`vcamctl register --backend dshow` 会读回验证两半）：

```
HKLM\SOFTWARE\Classes\CLSID\{8A5C3D71-2E64-4B9F-9C58-7F1D0A3E6B24}
  (默认)                              = "CamTransmitter DirectShow Capture Source"
  \InprocServer32
     (默认)                           = <安装目录>\CamTransmitterVcamDshow.dll
     ThreadingModel                   = Both

HKLM\SOFTWARE\Classes\CLSID\{860BB310-5D01-11D0-BD3B-00A0C911CE86}   ← CLSID_VideoInputDeviceCategory
  \Instance\CamTransmitter                                            ← 由 IFilterMapper2 写
     CLSID                            = {8A5C3D71-…}
     FriendlyName                     = "CamTransmitter Virtual Camera (DirectShow)"
```

- 第一半是 `CoCreateInstance` 能找到这个 DLL 的前提
- **第二半才是设备枚举看的**。只验第一半就报「注册完成」，在第一半对、第二半错的情况下
  会把人送上「DLL 路径不对」那条错路 —— 那是最费时间的一种失败。
  **应用列表里不会出现这个设备**，就是这么来的
- 第二半走 `IFilterMapper2::RegisterFilter`，**不自己拼 `FilterData` 的二进制 blob**
  （那个格式没有文档，写错了是静默的：能注册上、能枚举到、连不上）
- 设备名 `"CamTransmitter"` 和 FriendlyName 的字面量定义在 `Guids.h` 里，
  **`vcamctl unregister` 按同一个名字去摘** —— 它走那条路时 DLL 往往已经不在了，
  没法从 DLL 里问出名字来。抄一份到 vcamctl 里的话，「重装变成两个设备」和
  「卸载卸不干净」这两个症状会在某次改名之后同时出现
- **问「装没装」的判据也是这两半，缺一不可**：PC 端界面的按钮文案（`VcamCli.IsRegistered`）
  按「两半都在」才算已装 —— 它和 `vcamctl register` 第 4 步的读回校验是同一个口径。
  只看第一半的后果正是这里说的那种错路：界面显示「已安装」、应用列表里没有这个设备，
  而用户会照着界面去查别的地方。半截状态下的界面表现是「未安装」，点一下「安装」
  就是修复动作（`vcamctl register` 会把两半都重写一遍）

### `MERIT_DO_NOT_USE` 是故意的

`RegFilter2.dwMerit = MERIT_DO_NOT_USE`（`0x00200000`）。

Merit 高 = 图管理器在**自动挑设备**时优先选它。而「默认摄像头」这件事不该由一个虚拟
摄像头来抢 —— 用户机器上可能真有一个 USB 摄像头，我们把自己排在它前面，结果是
「装了这个之后微信突然用的是手机」这种没人能立刻想明白的现象。

自己**枚举**设备列表然后让用户挑的应用（OBS、Chrome、Zoom 都是）**完全不受 merit 影响**，
照样看得到、照样能用。所以这里的取舍是：**放弃「自动成为默认设备」，换「绝不喧宾夺主」**。
真要让用户在一个只要默认设备的旧应用里用到它，那得由用户显式去改系统默认设备 ——
那是他的选择，不是我们偷偷替他做的。

---

## 4. 段名是 `Local\`，而且**滤镜建**

`Global\` 命名空间只在**创建对象时**要求 `SeCreateGlobalPrivilege`。MF 那侧有
（session 0 的 `LocalService`），**消费进程里的滤镜没有** —— OBS/Chrome 是普通交互用户，
Chrome 甚至可能是 AppContainer。所以这一侧只能建 `Local\` 段（同会话可见），
名字 `Local\CamTransmitter.VCam.v1`。

- 写方（C# `SharedMemoryWriter`）**先试 `Global\`，再试 `Local\`**，日志里说清用的是哪个。
  两边的段名候选都在，是因为「哪个后端装着」决定了段在哪个命名空间里 ——
  而写方不做这个判断（它不需要知道后端是什么，只要知道往哪儿写）
- 建段仍然是**读方**的事（和 MF 那侧一样，见 shmem-contract.md 的 5.0）：
  「没人打开摄像头时段就不存在，谁来打开谁建」。这里多一层好处 ——
  滤镜本来就在消费进程里，段活到最后一个句柄关掉为止，**滤镜进程挂了段自然就没了**
- DACL 是同一份（`ShmemFrameSource.cpp` 的 `kSddl`），**一条不改**，包括
  `(A;;GRGW;;;AC)` 那条给 AppContainer 的。分成两份 SDDL 只多一个漂移的机会，
  而漂移的表现是「一个后端好、另一个没画面」

---

## 5. 用户怎么选后端

系统里**同时只留一个 CamTransmitter**。`vcamctl register`（和 PC 端界面上那个
安装按钮）在装完选中的后端之后，会**把另一个后端的注册卸掉**。

为什么必须做而不是提醒一句：Win11 上两个后端能同时注册成功，于是设备列表里出现
**两个同名的 CamTransmitter**，而写方只会往一个段里发帧 —— 用户随手选的那个多半是
没画面的那个，而且看起来像「有时好有时坏」。顺序是**先装后卸**：中途失败留下的状态是
「两个都在」（至少还能用，一条 `unregister` 就能收拾），比「一个都没有」好。

- `vcamctl register --backend mf|dshow|auto`（`auto` = 按系统：build ≥ 22000 → mf，否则 dshow）
- `vcamctl unregister` 默认**两个都卸**（幂等）。卸载这一侧的 `auto` 和注册那边含义不同，
  因为「我到底装了哪个」是用户可能已经忘了的事，而幂等地全清一定是他想要的
- PC 端界面上有一个后端下拉框，默认按系统给值，之后记住用户的选择。
  Win11 上选了 dshow 会提示「这台机器上 MF 才是原生那条」但**不拦**
- **安装 / 卸载都在界面里点**（下拉框右边那个按钮），全程**只弹一次 UAC**：
  界面上不再有「先卸另一个后端」那一步 —— 那是同一个提权进程里 `vcamctl register`
  的第 5 步做的。界面上补一次就是**多弹一次 UAC**，而两处做同一件事迟早会漂移
- `vcamctl` 那一次的**完整输出**（拷了哪个 DLL、`InprocServer32` 读回来是什么、
  设备类别那一栏指向谁、另一个后端是「已卸掉」还是「本来就没装」）会逐行进应用日志。
  装 / 卸是界面上唯一改系统全局状态的动作，它的证据不该只在临时命令行窗口里闪一下。
  详见 [§3](#3-注册表形状) 关于「两半注册」的那段
- **DirectShow 后端下「启动 / 停止」按钮置灰**，写明「DirectShow 的摄像头只要装了就在，
  在用它的软件里选一次 CamTransmitter Virtual Camera (DirectShow)」。DirectShow 没有宿主进程，
  所以「停止」没有意义
  （要它消失就「卸载」）—— 界面不撒谎优先于按钮对称

---

## 6. 已知上限（**不是待修 bug**）

| 看不到它的应用 | 为什么 |
|---|---|
| 新版 Teams（Win11 上的 MF-only 客户端） | 它只列 MF 设备。我们不是真的「设备」，只是一个滤镜 |
| Win10「相机」App | 同上（Win10 相机 App 走 MF） |
| 任何「只要默认设备」的旧应用 | `MERIT_DO_NOT_USE`（见 §3）—— 可以由用户自己改系统默认设备 |

要做成「任何应用、任何系统都能看到」，只有内核态 AVStream/UVC 驱动一条路：
要 EV 证书、要签名、要装驱动（用户态方案做不到），不在这个项目的范围内。

---

## 7. 怎么验（离线那半）

```
vcamctl dshow-selftest            # 不注册、不提权、不需要手机
vcamctl dshow-selftest --slow     # 额外跑第 6 轮（真卡死的下游）
```

它 `LoadLibrary` + 直接 `DllGetClassObject`（**故意绕开注册**，所以不需要 UAC），
用 `CLSID_FilterGraph` 建**真图**，驱动到一个自写的 sink 滤镜，逐帧断言：

| 轮 | 验什么 |
|---|---|
| 1 | 新图：时间戳 0 基、步长 = `10000000/fps`、每帧一个整帧、每 `Run` 恰好一次 `NewSegment`、只有首帧 `IsDiscontinuity`、`GetActualDataLength` 正确、全是同步点 |
| 2 | 不拆连接再 `Run`（「重开一次摄像头」的样子） |
| 3 | 全拆重建，**下游没提供分配器那条路**（自建 `CLSID_MemoryAllocator`） |
| 4 | 内容轮：无写方时必须是**彩条且不是黑**、写方的帧能读到、写方消失后**重复上一帧**、`FrameReady` 事件能打开 |
| 5 | 饿死·可解救：sink 按住样本 4.5 s —— `Stop` 的「等 3 s → `Decommit` → 再等」必须把它救回来（墙钟落在 3~6.5 s），线程被正常 join 掉 |
| 6 | 饿死·真卡死（`--slow`）：两段等满 6 s 之后放弃，**线程还在本 DLL 的映像里跑，所以 `DllCanUnloadNow` 必须回 `S_FALSE`** —— 这一条是整个自检里最值钱的断言：少了它，应用拆完图调一次 `CoFreeUnusedLibraries` 就会把正在执行的映像卸掉，崩在别人的进程里，时序上极难复现 |
| 收尾 | 「全部放掉之后 `DllCanUnloadNow == S_OK`」—— 证明没有 filter↔pin 引用环、也没有漏掉的引用 |

真机上（提权、注册之后）的那半：

```
ffmpeg -f dshow -list_devices true -i dummy                 # 必须列出 CamTransmitter Virtual Camera (DirectShow)
ffplay -f dshow -i video="CamTransmitter Virtual Camera (DirectShow)"      # 看画面：颜色正常、不上下颠倒
ffmpeg -f dshow -i video="CamTransmitter Virtual Camera (DirectShow)" -frames:v 30 -f rawvideo x.yuv
```

★ **命令行里那个名字必须是「CamTransmitter Virtual Camera (DirectShow)」，不能写
`CamTransmitter`。** 后者是设备类别下的**实例名**（只在注册表里，只有 unregister 认它），
前者是 **FriendlyName**，也就是所有应用的下拉列表里显示的那一个。写错的报错很直白 ——
`Could not find video device with name [CamTransmitter]` —— 但人是照着「文档说 CamTransmitter」
去敲的，所以这条文档本身曾经是那个坑。（`vfprintf` 里的 `kDshowFilterFriendlyName`。）
另外 ffmpeg 也认 `@device_sw_{860BB310-…}\CamTransmitter` 这个 alt name。

`third_party/ffmpeg-lgpl-shared/bin/ffmpeg.exe` 带 dshow，实测能枚举设备 ——
所以消费者验证不需要 GUI 应用，命令行就能跑。

### 实测过的消费者

| 消费者 | 结果 |
|---|---|
| ffmpeg `-list_devices` | **√ 2026-10-17**：列出 `"CamTransmitter Virtual Camera (DirectShow)" (video)`，alt name `@device_sw_{860BB310-…}\CamTransmitter` |
| ffmpeg 抓帧 | **√ 2026-10-17**：NV12 2160×2880 @ 30 fps，抓到的是手机实拍画面（颜色正常、不上下颠倒），滤镜侧 19 帧交付、0 重复、0 丢弃 |
| OBS | **▲ 能枚举、能选，但见下面那条分辨率坑**：源属性里「分辨率」用了自定义值时，只要不等于 `vcamrc` 的几何就是空画面（OBS 日志 `Video format match failed` + `Video configuration failed`）。改成**设备默认**即可；「OBS 里出画面」这条成功路径本身还没实测过 |
| Chrome `getUserMedia` | 待验 |
| Zoom / 微信 / 旧版 Teams | 待验（本机装了的才试） |

**这一栏是空的就别当它绿了。** 离线自检绿只说明「滤镜这一侧的契约成立」；
真机上再出问题，方向在**消费应用**那一侧（它怎么建图、要不要 pin category、
要不要 merit 更高的设备），不在滤镜里。

---

## 8. 踩过的坑（代码里有长注释，这里给索引）

1. **样本只能还给分配器一次。** `IMemAllocator::ReleaseBuffer(sample)` 和「把样本的引用
   计数放到 0」是**同一个动作的两种写法**，做两次 = 同一个样本还两遍 → 池子里两条记录
   指向同一个样本 → **分配器析构时 `delete` 它两遍**。症状极其隐蔽：推流期间一切正常
   （画面、时间戳、缓冲复用都对，堆检查也查不出来——那两次归还只是往池子的链表里塞了两次），
   图一拆、分配器一销毁，整个进程 `0xC0000374`（`STATUS_HEAP_CORRUPTION`）当场死掉，
   而 `__fastfail` 不走 SEH，连 dump 都拿不到。
   → `VcamOutPin.cpp` 推流循环里那段长注释，以及 `sample.Reset()` 那一行
2. **`ComPtr<X> p(new X())` 会多漏一份引用。** WRL 的 `ComPtr` 那个构造函数**会 AddRef**
   （`wrl/client.h`：`ComPtr(_In_opt_ U* other) : ptr_(other) { InternalAddRef(); }`），
   而本 DLL 里的 COM 对象在成员初始化里就已经是 1 —— 于是对象一出厂就是 2，而 `Detach()`
   不释放。漏一份引用不会让任何一帧画错，只是对象**永远不析构**，
   于是它构造时记的那一笔 `g_cDllRefs` 永远不还、`DllCanUnloadNow` 永远回 `S_FALSE`。
   → `DshowCommon.h` 顶上那段，以及每一个 `Attach` 的创建点
3. **`WaitForSingleObject(h, 0)` 不是「一直等」而是「看一眼就返回」。** 一直等是 `INFINITE`
   （`0xFFFFFFFF`），两者相差 40 亿而且都不会报错。自检第 6 轮第一版就是直接把 `DWORD 0`
   传进去的，「一直按住」变成了「立刻放手」——那一轮于是什么都没验到，而它的断言一直失败
   → `DshowSelfTest.cpp` 的 `SinkState::GateWaitMs()`
4. **「应用里能看到设备、但画面是空的」先去看那个应用自己的日志，不是我们的。**
   2026-10-17 实测 OBS：设备出现在列表里、能选，但预览全黑。我们的 DLL 日志里
   （`%ProgramData%\CamTransmitter\vcam.log`）那是**四行干净得可疑的记录** ——
   只有 `DllGetClassObject` + 几何 + 一条无关的 QI 失败，**没有 `JoinFilterGraph`、
   没有 `已连接`、没有 `推流开始`**：OBS 压根没把这个滤镜放进图里。
   答案在 OBS 自己的日志里（`%APPDATA%\obs-studio\logs\最新那个.txt`）：
   `视频采集设备: Video format match failed` → `Video configuration failed`。
   原因是源属性里的**分辨率**被设成了自定义的 `2880×2160`，而 `vcamrc` 声明的是
   `2160×2880`（竖向）。我们的 `SetFormat` 只认和声明完全一致的那一个几何
   （`VcamOutPin.cpp` 里 `VFW_E_INVALIDMEDIATYPE` 那一段，故意的：几何的权威在 `vcamrc`，
   由 PC 端按手机流 + 旋转算出来），所以 OBS 在**它自己那侧**就放弃了 ——
   连 `SetFormat` 都没调到我们，这就是为什么我们这边一行日志都没有。
   **处理办法**（三选一）：OBS 里分辨率改成「设备默认」；或自定义填成和 `vcamrc` 一样；
   或者本来要的就是横向的话，把 PC 端的旋转设成 90°（几何会跟着换成 `2880×2160`）。
   同一个现象在别的应用里可能长得不一样，但判据是同一个：**几何只有 `vcamrc` 说了算**。

5. **OBS 的 dshow 后端只认 `FORMAT_VideoInfo`，我们声明的是 `FORMAT_VideoInfo2`。**
   这是两者之间一个**已知且不修**的差异：2026-10 试过把对外声明改成
   `VIDEOINFOHEADER` + `FORMAT_VideoInfo`，其它消费者正常，OBS 依然连不上；
   用户明确决定不在这条路上继续投入。因此代码保持 `VIDEOINFOHEADER2`，
   看到 OBS 报 `Could not get closest video media type` 时**不要再当 bug 修** ——
   要 OBS 就用下面的 RTMP 服务器，见 [rtmp-server.md](rtmp-server.md)。
