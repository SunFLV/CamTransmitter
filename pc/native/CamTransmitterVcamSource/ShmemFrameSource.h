#pragma once

#include "FrameSource.h"
#include "SyntheticFrameSource.h"
#include "UniqueHandle.h"

namespace vcam {

// ---------------------------------------------------------------------------
// 契约里那两个结构。**偏移是契约的一部分**，字段顺序/类型都不许动 ——
// 要改布局就改段名里的版本后缀（`v1` → `v2`），新旧版本并存、互不干扰。
// 出处：`docs/shmem-contract.md` 第 2 节。
//
// 全部声明成 volatile：这是 seqlock 的读侧，读头部字段和读 seqlock 之间的顺序
// **必须**由编译器保证（MSVC 的 /volatile:ms 给 volatile 读加 acquire 语义）。
// 少了这个，编译器完全可以把 width 的读提到 seqlock 检查之前 —— 那就是一个
// 「偶尔读到半新半旧的分辨率」的 bug，重现概率低到查不出来。
// ---------------------------------------------------------------------------

/// 段头，64 字节（契约 2.1）。
struct ShmemHeader {
    volatile UINT32 magic;          //  0: 内存里按序写 'C','T','S','M' → 小端读作 0x4D534354
    volatile UINT32 version;        //  4: 必须是 1
    volatile UINT32 width;          //  8
    volatile UINT32 height;         // 12
    volatile UINT32 stride;         // 16: Y 平面行字节数；UV 平面同值
    volatile UINT32 format;         // 20: 0 = NV12，1 = BGRA
    volatile UINT32 fps;            // 24: 写方声明，读方不依赖它计时
    volatile UINT32 state;          // 28: 0 = 未启动，1 = 运行中，2 = 出错
    volatile UINT32 flags;          // 32: bit0 = 至少发布过一帧
    volatile UINT32 reserved;       // 36
    volatile LONG64 frameIndex;     // 40
    volatile LONG64 ptsUs;          // 48
    volatile LONG64 headerSeqlock;  // 56: 保护 [8, 56) 区间
};

/// 帧槽前缀，32 字节，后面紧跟像素数据（契约 2.2）。
struct ShmemSlot {
    volatile LONG64 slotSeqlock;  //  0: 偶数 = 稳定，奇数 = 正在被写
    volatile LONG64 frameIndex;   //  8
    volatile LONG64 ptsUs;        // 16
    volatile UINT32 width;        // 24: 冗余一份，用来确认这槽和头是同一代
    volatile UINT32 reserved;     // 28
};

static_assert(sizeof(ShmemHeader) == 64, "契约 2.1：段头是 64 字节");
static_assert(sizeof(ShmemSlot) == 32, "契约 2.2：槽前缀是 32 字节");

/// MF 后端的段名。跑在 session 0 的 Frame Server 里，**必须** `Global\`
/// （理由见 [ShmemFrameSource] 的类注释和 `docs/shmem-contract.md` 第 5 节）。
constexpr wchar_t kMfSectionName[] = L"Global\\CamTransmitter.VCam.v1";

/// DirectShow 后端的段名。滤镜跑在消费进程里，没有 `SeCreateGlobalPrivilege`，
/// 只能退到 `Local\` —— 段名里的版本后缀 `v1` 和 MF 那侧是**同一个**，
/// 因为契约的布局本来就是同一份（`docs/shmem-contract.md` §2）。
constexpr wchar_t kDshowSectionName[] = L"Local\\CamTransmitter.VCam.v1";

/// 段名解析：环境变量 `CAMTRANSMITTER_VCAM_SHMEM` 有值就用它，否则用 `fallback`。
///
/// 环境变量这个口子**只给自检用**（`vcamctl selftest` / `ctprobe vcam` / 将来的
/// `vcamctl dshow-selftest`）。自检是在**用户会话里直接加载 DLL**驱动的，不注册、
/// 不提权、不经过 Frame Server，而那个身份建不出 `Global\` 对象（这正是
/// `ShmemFrameSource` 要当创建方的原因）。所以自检把名字换到 `Local\` 下一个
/// **私有的**名字上：契约的**布局**一条不改、验的正是布局，同时不会撞上真机上
/// 正在跑的那一对段和事件。
///
/// 真机上这个变量永远是空的：MF 那个 DLL 的环境继承自 session 0 的服务，
/// 本地用户改不到它。（DShow 滤镜倒是继承消费进程的环境 —— 但真消费者的
/// 环境里同样不会有这个名字，除非有人在调试时故意设。）
std::wstring ResolveSectionName(const wchar_t* fallback);

/// 真帧来源：读 PC 端写进共享内存的 NV12。**这个类同时也是段的创建方。**
///
/// 实现照 `docs/shmem-contract.md` 第 4 节（读方）走。两条最容易写错的：
///
///   * **读不到新帧要重复上一帧，不是吐黑帧**（契约 4.1）。吐黑帧在 Zoom 里就是
///     「一秒一闪的黑屏」；完全不吐帧更糟 —— 消费端会判定设备失效，自己切到
///     「无摄像头」。这一条是契约作者点名「最要命」的那条。
///   * **按 stride 逐行拷**。硬件解码器的 stride 常常对齐到 16/32/64，
///     当成连续 buffer 拷出来的画面会整体斜切。
///
/// ## 为什么创建方是读方（契约第 5 节，2026-10-12 改过）
///
/// 契约最早写的是「写方（PC 客户端）建段、读方（这个 DLL）打开」，**那条跑不通**：
/// `Global\` 命名空间只在**创建**对象时要 `SeCreateGlobalPrivilege`（打开一个已经存在的
/// 对象不要），而这个特权只有管理员、服务以及几个服务账户默认持有 ——
/// 交互用户的普通令牌里根本没有。实测（非提权进程，同一份 DACL，只有命名空间不同）：
/// `Global\` 建段返回 `ERROR_ACCESS_DENIED`，同一份 DACL 换成 `Local\` 或无前缀立刻就成。
/// 所以卡住的不是 DACL，就是命名空间本身。
///
/// 反过来就成立：这个 DLL 在真机上跑在 `NT AUTHORITY\LocalService` 里，**它有这个特权**。
/// 于是段的创建落到读方，写方退成打开方（`OpenFileMappingW` + 重试）。这也正是微软给
/// 这个场景的推荐做法 —— 全局对象让服务去建，用户程序去打开。
///
/// 代价写在 `kSddl` 那儿：创建者不再是「写方本人」，DACL 必须点名给写权限。
///
/// ## 两个宿主、两个命名空间（段名是构造参数）
///
/// 这个类有**两个宿主**，而它们的特权完全相反：
///
///   * **MF 源**（`CamTransmitterVcamSource.dll`）跑在 session 0 的 Frame Server 里
///     （`NT AUTHORITY\LocalService`）—— 有 `SeCreateGlobalPrivilege`，段必须是
///     `Global\`（它在 session 0，用户会话里的 `Local\` 段它根本看不见），
///     传 [kMfSectionName]。
///   * **DirectShow 滤镜**（`CamTransmitterVcamDshow.dll`）跑在**消费进程**里
///     （OBS / Zoom / Chrome / ffplay，就是当前这个交互用户）—— **没有**那个特权，
///     `Global\` 建不出来，只能传 [kDshowSectionName]（`Local\`，同会话可见）。
///
/// 段名是构造参数而不是编译期常量，就是为了这一条：**建段的实现只有一份**
/// （`TryOpenOrCreate` + `WriteHeader`），变的只是名字。两个宿主各自建各自的段，
/// 「没人打开摄像头时段就不存在」这条语义在两边完全一样。
///
/// DACL 两边共用一份（见 `kSddl`）：`Local\` 那侧其实用不到那么宽，
/// 但给一份不会减少任何人的权限，而分成两份 SDDL 只多一个漂移的机会。
///
/// ## 写方还没起来时给彩条，而不是黑屏
///
/// 契约 4.1 说「还没有第一帧时吐全黑」是对的 —— 那是**只有一个源**时的唯一正确选择。
/// 这里多一条信息可用：`vcamctl selftest` 是在完全没有写方的情况下驱动这个 DLL 的，
/// 它的判据是「五帧时间戳互不相同」，全黑帧会让它**失败** —— 而失败的原因跟 DLL
/// 对不对毫无关系，只会把人带偏。
///
/// 所以没有写方时转交给 [SyntheticFrameSource]：相机 App 里看到的是上一阶段验过的
/// 彩条，日志里同时明说「写方还没出现」。**一旦见过写方发布过帧就再也不退回去** ——
/// 手机断流时该重复最后一帧（契约 4.1），而不是突然跳成彩条。
///
/// 反转之后「没有写方」从一种异常变成了**每次打开相机时的起点**：段是这一侧建的，
/// 建好之后写方才可能连上来。所以 `Initialize` 里多了一个很短的等待，见
/// [kWriterGraceMs]。
class ShmemFrameSource : public IFrameSource {
public:
    /// `sectionName` 是**完整的**段名，含命名空间前缀（契约第 1 节）。
    ///
    /// 不设默认值、也不在这里猜命名空间：传 [kMfSectionName] 还是 [kDshowSectionName]
    /// 是**宿主身份**决定的（见类注释），而这件事只有调用方知道。给一个默认值的话，
    /// DShow 那侧忘了显式传就会静默地用 `Global\` —— 症状是「滤镜加载了、也不报错，
    /// 就是没有画面」，和今天那些最难查的故障长得一模一样。
    explicit ShmemFrameSource(std::wstring sectionName);

    HRESULT Initialize(UINT32 width, UINT32 height, UINT32 fps) override;
    HRESULT GetFrame(const FrameRequest& req, LONGLONG* ptsUs, UINT64* frameIndex,
                     bool* isNew) override;
    void OnStreamStart() override;
    void Shutdown() override;

private:
    /// 契约 2.2：段头后面**恰好** 3 个帧槽。
    static constexpr UINT32 kSlotCount = 3;

    /// 契约 4：等事件用 100 ms。和手机端编码器的 `KEY_REPEAT_PREVIOUS_FRAME_AFTER`
    /// 刻意对齐（也是 100 ms）。
    static constexpr DWORD kWaitTimeoutMs = 100;

    /// 没写方时的重试间隔。Frame Server 一秒问几百次，每次去 CreateFileMapping
    /// 是白费；500 ms 足够快，又不会在日志里刷屏。
    static constexpr ULONGLONG kReopenIntervalMs = 500;

    /// 段建好之后等写方发第一帧的上限。
    ///
    /// 段是这一侧建的（见类注释），所以打开相机的那一刻写方一定还没连上。不等的话，
    /// 用户看到的是「先闪一下彩条再切成真画面」；等的话，代价落在另一半场景上 ——
    /// **用户根本没开 PC 客户端**时，这个时间就是相机打开慢了多久。所以取短：500 ms。
    /// 写方在跑时它几十毫秒就接上了（客户端那边是紧凑轮询），几乎不会等满。
    static constexpr DWORD kWriterGraceMs = 500;

    /// 建段、或者接管一个已经存在但头不可用的段时，把契约 2.1 的头写进去。
    /// 要 `viewSize` 是因为接管来的段可能比我们要的小，清帧槽得按实际长度截断。
    void WriteHeader(BYTE* view, SIZE_T viewSize);

    /// 等写方发布第一帧，最多 [kWriterGraceMs]。只在**这一侧刚建出段**时才有意义。
    void WaitForFirstWriterFrame();

    /// 按给定几何算段应该有多大：`64 + 3 * (32 + stride*height*3/2)`，向上对齐到 64（契约 2.2）。
    static SIZE_T SectionBytesFor(UINT32 stride, UINT32 height);

    /// 建段时**实际申请**的字节数：固定按 `kMaxWidth × kMaxHeight` 算，和当前配置无关。
    ///
    /// `CreateFileMapping` 的大小建完就改不了，而几何尺寸是配置项、随时可能变。
    /// 所以一律按上限开，生效尺寸写在契约头里（见 [WriteHeader]）。这带来一条很重要的性质：
    /// **任何配置都装得下，接管一个已经存在的段永远是安全的** —— 不管它是哪个配置开的。
    static SIZE_T RequiredSectionBytes() { return SectionBytesFor(kMaxWidth, kMaxHeight); }

    /// 接管一个已经存在的段之前，先确认它能用：不是别的契约版本、**装得下上限**、
    /// 也不是上一个进程崩了留下的垃圾。
    ///
    /// 头里原先写的是什么几何**不重要** —— 接管时会被 [WriteHeader] 按本实例的配置重写。
    /// 所以这里只看「这个段能不能承载我们最坏情况下的几何」。
    static bool HeaderUsable(const BYTE* view, SIZE_T viewSize);

    /// 段装不下当前几何时，把 `*w/*h` 等比缩到装得下为止，返回是否缩过（没缩就是没动）。
    ///
    /// 只有「接管到一个更早版本按自己的几何建的段」这一种情况会走到，但那种情况是真的：
    /// 段的大小在建它的那一刻定死，旧版是按自己的 `m_width/m_height` 建的（720p → 约 2.1 MB）。
    /// 缩到底还装不下就返回 false 并且**不改**，让调用方按原几何写 —— 由 [GetFrame] 里的
    /// 越界检查去拒绝，因为那种段已经小到不可用。
    static bool FitGeometryToSection(UINT32* w, UINT32* h, SIZE_T viewSize);

    /// 打开**或创建**段和事件。已经开好就是空操作；失败过就等退避时间。
    void TryOpenOrCreate();

    /// `what` 是 UTF-8 窄串 —— 日志那条路不许用 `%ls`，见 Log.h 顶部那两条禁令。
    void LogOpenFailureOnce(DWORD err, const char* what);

    /// 段是这一侧建出来的（而不是接管了别人留下的）。见 [WaitForFirstWriterFrame]。
    bool m_createdSection = false;

    /// 契约第 1 节的段名（含命名空间前缀），构造时定下来、之后不变。
    /// 段名和两个事件名（段名 + 后缀）都从这里派生 —— 覆盖了段名，事件名跟着走。
    const std::wstring m_sectionName;

    UniqueHandle m_mapping;
    UniqueHandle m_frameReady;
    UniqueHandle m_writerAlive;

    BYTE* m_view = nullptr;
    SIZE_T m_viewSize = 0;
    ULONGLONG m_nextOpenAttempt = 0;
    bool m_loggedOpenFailure = false;
    bool m_loggedBadHeader = false;

    UINT32 m_width = 0;
    UINT32 m_height = 0;
    UINT32 m_fps = kDefaultFps;

    /// 上一次交给下游的帧号。契约 4 判「有没有新帧」比的是**不等**，不是「更大」——
    /// 写方重启后 frameIndex 会从 1 重来，用大于号就永远追不上旧值。
    UINT64 m_lastFrameIndex = 0;

    /// 见过写方发布帧之后就再也不退回彩条（见类注释）。
    bool m_sawWriterFrame = false;

    /// 尺寸不符只按「新的那一对」吼一次，换来换去才不会刷屏。
    UINT32 m_loggedMismatchW = 0;
    UINT32 m_loggedMismatchH = 0;

    /// 没有写方时接手的那一棒。见类注释。
    SyntheticFrameSource m_bars;

    // 诊断：Frame Server 一秒拉几百次，所以只打前几次和每 300 次。
    UINT64 m_callCount = 0;
    UINT64 m_newCount = 0;
    UINT64 m_repeatCount = 0;

    bool m_shutdown = false;
};

}  // namespace vcam
