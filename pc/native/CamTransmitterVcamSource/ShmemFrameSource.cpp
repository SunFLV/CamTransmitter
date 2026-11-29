#include "ShmemFrameSource.h"

#include "Log.h"
#include "Nv12.h"

#include <cmath>
#include <cstring>
#include <string>

// ConvertStringSecurityDescriptorToSecurityDescriptorW / SDDL_REVISION_1。
#include <sddl.h>

namespace vcam {

namespace {

/// 契约第 5 节的 SDDL。**创建者这一侧负责把 DACL 立起来。**
///
/// 和契约 v1 原文的差别只有一处：`BU` 那条之外多了一句 `IU` 的 `GRGW`。原因是创建方
/// 换了 —— 原文里创建者就是写方（当前用户），所以 `OW`（Owner Rights，等于创建者本人）
/// 一条就覆盖了「写方能全权访问」；现在创建者是 LocalService，写方是用户会话里的
/// **另一个身份**，必须点名给写权限，否则写方 `OpenFileMapping(FILE_MAP_ALL_ACCESS)`
/// 会拿到 `E_ACCESSDENIED`。
///
/// 用 `IU`（交互登录的用户）而不是 `Everyone`：范围小得多，但仍然意味着
/// **同一台机器上别的交互用户也能往你的摄像头里灌画面**。这是「创建方反转」付出的代价，
/// 写在明处，免得以后有人以为是笔误。要收紧只能让创建者知道具体是哪个用户
/// （DLL 在 session 0，不知道谁会来打开相机），或者把段改回让用户侧创建。
///
/// `AC`（ALL APPLICATION PACKAGES，`S-1-15-2-1`，Windows 8 起支持）那条是给
/// DirectShow 那侧留的：滤镜跑在**消费进程**里，而有些消费端是 AppContainer
/// 或低完整性进程（浏览器、商店版应用）。AppContainer 的令牌里没有 `IU`，
/// 少了这条它 `OpenFileMapping` 就是 `E_ACCESSDENIED`。
///
/// 这条 ACE **不减少任何人的权限**，所以 MF 那侧（`Global\` 段）也一起带上 ——
/// 分成两份 SDDL 只多一个漂移的机会，而漂移的表现是「一个后端好、另一个没画面」。
/// 代价同样写在明处：AppContainer 进程因此也能写你的摄像头（和 `IU` 那条一样大）。
constexpr wchar_t kSddl[] =
    L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;OW)(A;;GR;;;LS)(A;;GR;;;BU)(A;;GRGW;;;IU)"
    L"(A;;GRGW;;;AC)";

/// 建 SECURITY_ATTRIBUTES。成功时 `*sd` 是描述符，用完（**事件也建完之后**）
/// 由调用方 LocalFree。
bool BuildSecurityAttributes(SECURITY_ATTRIBUTES* sa, PSECURITY_DESCRIPTOR* sd) {
    sa->nLength = sizeof(*sa);
    sa->lpSecurityDescriptor = nullptr;
    sa->bInheritHandle = FALSE;
    *sd = nullptr;

    PSECURITY_DESCRIPTOR desc = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(kSddl, SDDL_REVISION_1, &desc,
                                                              nullptr)) {
        return false;
    }
    *sd = desc;
    sa->lpSecurityDescriptor = desc;
    return true;
}

/// 契约 2.1：内存里按顺序写下 'C','T','S','M' 四个字节，于是按小端 u32 读出来是这个值。
/// 两边都用这个常量比，别一边写字符串一边写整数。
constexpr UINT32 kMagic = 0x4D534354u;
constexpr UINT32 kVersion = 1;
constexpr UINT32 kFormatNv12 = 0;

/// 头里尺寸字段的合理上界。
///
/// **不是为了通用性，是为了在段里是垃圾数据时不按垃圾去算长度** —— 算出来的槽偏移
/// 可能落在这个映射之外，读它就是访问违例，而 Frame Server 里崩一下的表现是
/// 「摄像头不见了」，不指向任何具体原因。
bool PlausibleGeometry(UINT32 w, UINT32 h, UINT32 stride) {
    return w >= 2 && h >= 2 && w <= 8192 && h <= 8192 && (w & 1u) == 0 && (h & 1u) == 0 &&
           stride >= w && stride <= w * 4;
}

/// 按 stride 逐行拷一帧 NV12。**不能当连续 buffer** —— stride 常大于 width。
///
/// Y 平面和 UV 平面每行要拷的字节数是一样的（都是 width 字节）：UV 是 2x2 下采样的，
/// 每行有 width/2 组 UV，每组 2 字节。
///
/// 形状对不上的时候（PC 端改了分辨率，或者写方发的就不是我们对外声明的尺寸）先铺黑、
/// 再把能对上的左上角拷过去：画面明显不对但「有东西在动」，比整片黑好定位得多。
void CopyNv12(BYTE* dst, UINT32 dstStride, UINT32 dstW, UINT32 dstH, const BYTE* src,
              UINT32 srcStride, UINT32 srcW, UINT32 srcH) {
    if (dstW != srcW || dstH != srcH) {
        FillBlackNv12(dst, dstStride, dstH);
    }

    const UINT32 lineBytes = (dstW < srcW) ? dstW : srcW;
    const UINT32 yRows = (dstH < srcH) ? dstH : srcH;
    for (UINT32 r = 0; r < yRows; ++r) {
        memcpy(dst + static_cast<size_t>(r) * dstStride, src + static_cast<size_t>(r) * srcStride,
               lineBytes);
    }

    const BYTE* srcUv = src + static_cast<size_t>(srcStride) * srcH;
    BYTE* dstUv = dst + static_cast<size_t>(dstStride) * dstH;
    for (UINT32 r = 0; r < yRows / 2; ++r) {
        memcpy(dstUv + static_cast<size_t>(r) * dstStride,
               srcUv + static_cast<size_t>(r) * srcStride, lineBytes);
    }
}

/// 把某一槽拷出来，尾部长再验一次 seqlock（契约 4 第 4 步）。
///
/// 重试 8 次是契约写的。理论上不该用满 —— 只有一个写者、一次只写一槽，
/// 但「不该发生」和「发生了就交一帧撕裂的画面给用户」不是一回事，所以验。
bool CopySlotStable(const BYTE* slotBase, BYTE* dst, UINT32 dstStride, UINT32 dstW, UINT32 dstH,
                    UINT32 srcStride, UINT32 srcW, UINT32 srcH) {
    const ShmemSlot* slot = reinterpret_cast<const ShmemSlot*>(slotBase);
    const BYTE* pixels = slotBase + sizeof(ShmemSlot);
    for (int attempt = 0; attempt < 8; ++attempt) {
        const LONG64 s1 = slot->slotSeqlock;
        if (s1 & 1) continue;  // 正在被写
        CopyNv12(dst, dstStride, dstW, dstH, pixels, srcStride, srcW, srcH);
        const LONG64 s2 = slot->slotSeqlock;
        if (s1 == s2) return true;
    }
    return false;
}

}  // namespace

std::wstring ResolveSectionName(const wchar_t* fallback) {
    constexpr DWORD kBufChars = 260;
    wchar_t buf[kBufChars] = {};
    const DWORD n = GetEnvironmentVariableW(L"CAMTRANSMITTER_VCAM_SHMEM", buf, kBufChars);
    if (n > 0 && n < kBufChars) return std::wstring(buf, n);
    return std::wstring(fallback);
}

// ---------------------------------------------------------------------------
// 生命周期
// ---------------------------------------------------------------------------

ShmemFrameSource::ShmemFrameSource(std::wstring sectionName)
    : m_sectionName(std::move(sectionName)) {}

HRESULT ShmemFrameSource::Initialize(UINT32 width, UINT32 height, UINT32 fps) {
    m_width = width;
    m_height = height;
    m_fps = fps ? fps : kDefaultFps;

    m_lastFrameIndex = 0;
    m_sawWriterFrame = false;
    m_createdSection = false;
    m_nextOpenAttempt = 0;  // Initialize 里立刻就去建
    m_loggedOpenFailure = false;
    m_loggedBadHeader = false;
    m_loggedMismatchW = 0;
    m_loggedMismatchH = 0;
    m_callCount = 0;
    m_newCount = 0;
    m_repeatCount = 0;
    m_shutdown = false;

    // 彩条那一棒也要初始化 —— 它随时可能被叫起来（写方没跑的时候全是它）。
    VCM_RETURN_IF_FAILED(m_bars.Initialize(width, height, fps));

    // 段由**这一侧**建（见类注释）—— 相机会话一开始就把它立起来，写方才有地方连。
    // 以前这里是「打开写方建的段」，那句话现在是反的。
    TryOpenOrCreate();

    if (m_view == nullptr) {
        // 建不出来通常是权限或名字的问题，**不是**「写方没在跑」—— 这两件事以前
        // 是同一件，反转之后分开了。措辞要说清楚，否则排查方向会被带到 PC 客户端上。
        Log("ShmemFrameSource::Initialize %ux%u @%u：段没建起来，先按合成彩条出画面",
            m_width, m_height, m_fps);
        return S_OK;
    }

    // 刚建出来的段，写方**一定**还没连上（它得先看到段才可能连）。等一下，免得
    // 相机打开时先闪一下彩条。接管来的段不等 —— 那时写方多半已经在跑了。
    if (m_createdSection) WaitForFirstWriterFrame();

    Log("ShmemFrameSource::Initialize %ux%u @%u：段已就绪（%s），%s", m_width, m_height, m_fps,
        m_createdSection ? "这一侧建的" : "接管已存在的",
        m_sawWriterFrame ? "写方已在发帧" : "写方还没出现（先出合成彩条）");
    return S_OK;
}

void ShmemFrameSource::OnStreamStart() {
    // 时间戳来自写方，这里不需要重置。但彩条那一棒需要 —— 它得知道
    // 「这个会话从哪一刻算起」，理由见 SyntheticFrameSource::OnStreamStart。
    m_bars.OnStreamStart();
}

void ShmemFrameSource::Shutdown() {
    // **必须能被调用两次**：Frame Server 的 Shutdown 路径可能重入。
    if (m_shutdown) return;
    m_shutdown = true;

    m_bars.Shutdown();

    if (m_view != nullptr) {
        UnmapViewOfFile(m_view);
        m_view = nullptr;
    }
    m_viewSize = 0;
    // 三个句柄都要还。契约第 6 节点名「句柄泄漏是这个设计的头号敌人」：
    // 相机 App 每开一次就会让 Frame Server 加载一次这个 DLL。
    m_mapping.reset();
    m_frameReady.reset();
    m_writerAlive.reset();

    Log("ShmemFrameSource::Shutdown（共取帧 %llu 次：新帧 %llu、重复 %llu）",
        (unsigned long long)m_callCount, (unsigned long long)m_newCount,
        (unsigned long long)m_repeatCount);
}

SIZE_T ShmemFrameSource::SectionBytesFor(UINT32 stride, UINT32 height) {
    const SIZE_T slot = sizeof(ShmemSlot) + Nv12FrameBytes(stride, height);
    const SIZE_T raw = sizeof(ShmemHeader) + static_cast<SIZE_T>(kSlotCount) * slot;
    return (raw + 63) & ~static_cast<SIZE_T>(63);  // 契约 2.2：向上对齐到 64
}

bool ShmemFrameSource::FitGeometryToSection(UINT32* w, UINT32* h, SIZE_T viewSize) {
    if (SectionBytesFor(*w, *h) <= viewSize) return false;  // 装得下，什么都没动

    // 段里每个槽能分到多少字节。先减段头，再平分给三个槽，再减槽前缀。
    if (viewSize <= sizeof(ShmemHeader)) return false;
    const SIZE_T slotBudget = (viewSize - sizeof(ShmemHeader)) / kSlotCount;
    if (slotBudget <= sizeof(ShmemSlot)) return false;
    const SIZE_T frameBudget = slotBudget - sizeof(ShmemSlot);

    // stride == width（见 WriteHeader），所以一帧是 `width * height * 3 / 2` 字节。
    // 用 64 位算 —— frameBudget 可能到 GB 级，乘 2 会溢出 32 位。
    const UINT64 maxPixels = static_cast<UINT64>(frameBudget) * 2 / 3;

    // 等比缩：面积比的开方就是边长比。闭式解会差几个像素（64 字节对齐、
    // 以及抹平到偶数都会吃掉一点），所以后面那个循环是兜底，不是主逻辑。
    const double ratio =
        std::sqrt(static_cast<double>(maxPixels) /
                  (static_cast<double>(*w) * static_cast<double>(*h)));
    UINT32 nw = static_cast<UINT32>(static_cast<double>(*w) * ratio) & ~1u;
    UINT32 nh = static_cast<UINT32>(static_cast<double>(*h) * ratio) & ~1u;

    // NV12 的色度是 2x2 下采样，宽高都得是偶数 —— 也是这里缩不下去的下限。
    constexpr UINT32 kFloor = 2;
    while (SectionBytesFor(nw, nh) > viewSize) {
        if (nw <= kFloor && nh <= kFloor) return false;  // 缩到底了还装不下：这个段没法用
        if (nw > kFloor) nw = (nw - 2 < kFloor) ? kFloor : nw - 2;
        if (nh > kFloor) nh = (nh - 2 < kFloor) ? kFloor : nh - 2;
    }

    *w = nw;
    *h = nh;
    return true;
}

bool ShmemFrameSource::HeaderUsable(const BYTE* view, SIZE_T viewSize) {
    const ShmemHeader* hdr = reinterpret_cast<const ShmemHeader*>(view);
    // 先认 magic/version：段是零初始化的，magic 对得上才谈得上后面的字段。
    if (hdr->magic != kMagic || hdr->version != kVersion) return false;

    // 头里原先写的几何**这里不看** —— 接管时会被 WriteHeader 按本实例的配置重写
    // （见 TryOpenOrCreate）。所以唯一要问的是：这个段装得下我们最坏情况的几何吗？
    // 段的大小建完就改不了，装不下就是装不下，只能判它不可用。
    return RequiredSectionBytes() <= viewSize;
}

void ShmemFrameSource::WriteHeader(BYTE* view, SIZE_T viewSize) {
    ShmemHeader* hdr = reinterpret_cast<ShmemHeader*>(view);

    // 写进头里的是**生效几何**：正常情况下就是本实例的（= 配置读出来的），
    // 段太小（接管到一个旧版 DLL 留下的较小的段）时才等比缩到装得下。
    // 注意缩的只是写进头的值，`m_width/m_height` 不动 —— 对外声明的媒体类型
    // 是在 `VcamSource::Initialize` 那次协商里定死的，这里改不了也不该改。
    // 收缩的后果是画面比声明的尺寸小一圈（`CopyNv12` 把左上角拷过去、其余铺黑）。
    UINT32 w = m_width;
    UINT32 h = m_height;
    const bool shrunk = FitGeometryToSection(&w, &h, viewSize);

    // 先立成奇数：哪怕是重写一个有人正在读的段，读方也会跳过我们写的这一段。
    // 顺手把 magic 打成 0 做双保险 —— 只认 magic 的实现也不会读到中间状态。
    hdr->headerSeqlock = 1;
    hdr->magic = 0;
    hdr->version = kVersion;
    hdr->width = w;
    hdr->height = h;
    // 这个源对外声明的就是紧密排列（`VcamSource` 里 `m_stride = m_width`）。
    hdr->stride = w;
    hdr->format = kFormatNv12;
    hdr->fps = m_fps;
    hdr->state = 1;  // 契约 2.1：1 = 运行中
    hdr->flags = 0;
    hdr->reserved = 0;
    hdr->frameIndex = 0;
    hdr->ptsUs = 0;

    // 帧槽也清掉。接管来的段里可能留着上一个写方的帧，帧号还是旧的 —— 那颗帧的
    // 尺寸未必是现在这个，读方会把它当成有效帧按新几何拷出去（画面是花的）。
    //
    // 清的长度按**实际写进头的几何**算（`SectionBytesFor(w,h)`），不是按 `m_width` ——
    // 收缩过的头和槽必须自洽。收缩时它一定 ≤ `have`（`FitGeometryToSection` 就是
    // 照这个不等式解出来的），所以那次 `viewSize` 的判断在这里只是为了算术上安全。
    const SIZE_T headerBytes = sizeof(ShmemHeader);
    if (viewSize > headerBytes) {
        const SIZE_T want = SectionBytesFor(w, h) - headerBytes;
        const SIZE_T have = viewSize - headerBytes;
        memset(view + headerBytes, 0, want < have ? want : have);
    }

    hdr->magic = kMagic;
    hdr->headerSeqlock = 2;  // 偶数：可用了

    if (shrunk) {
        // 这一条要吵：它意味着画面尺寸和声明对不上，而且只有重开相机才会好
        // （段大小定死，这个实例治不了根）。不吵的话表现是「画面莫名其妙小一圈」，
        // 查起来完全不知道往哪看。
        Log("ShmemFrameSource：段只有 %llu 字节，装不下本实例的 %ux%u —— 头里按 %ux%u 写。"
            "画面上是左上角那块、其余留黑；要恢复正常尺寸得关掉相机让段重建",
            static_cast<unsigned long long>(viewSize), m_width, m_height, w, h);
    }
}

void ShmemFrameSource::WaitForFirstWriterFrame() {
    const ShmemHeader* hdr = reinterpret_cast<const ShmemHeader*>(m_view);
    const ULONGLONG start = GetTickCount64();

    while (!m_shutdown && GetTickCount64() - start < kWriterGraceMs) {
        // flags bit0 = 至少发布过一帧（契约 2.1）。
        //
        // 这里**不**走 headerSeqlock：写方更新 flags 时本来就不进那个 seqlock
        // （它只保护几何尺寸，见契约第 3 节那段伪码），而且这只是「等一等」的启发式，
        // 读到旧值最多多等 5 毫秒。
        if (hdr->flags & 1u) {
            m_sawWriterFrame = true;
            Log("ShmemFrameSource：段建好后 %llu 毫秒写方就发帧了",
                static_cast<unsigned long long>(GetTickCount64() - start));
            return;
        }
        Sleep(5);
    }

    Log("ShmemFrameSource：段建好后等了 %u 毫秒写方还没发帧 —— 先出合成彩条",
        static_cast<unsigned>(kWriterGraceMs));
}

void ShmemFrameSource::TryOpenOrCreate() {
    if (m_view != nullptr || m_shutdown) return;

    const ULONGLONG now = GetTickCount64();
    if (now < m_nextOpenAttempt) return;
    m_nextOpenAttempt = now + kReopenIntervalMs;

    SECURITY_ATTRIBUTES sa{};
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!BuildSecurityAttributes(&sa, &sd)) {
        LogOpenFailureOnce(GetLastError(), "SDDL 转安全描述符");
        return;
    }

    // **按上限申请，不跟着 m_width/m_height 走。** 段的大小建完就改不了，
    // 而几何是配置项、随时可能变；一律按上限开，任何配置就都装得下，
    // 接管一个已经存在的段也永远是安全的（见 RequiredSectionBytes 的说明）。
    const SIZE_T bytes = RequiredSectionBytes();
    UniqueHandle mapping(CreateFileMappingW(
        INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, static_cast<DWORD>(bytes >> 32),
        static_cast<DWORD>(bytes & 0xFFFFFFFF), m_sectionName.c_str()));
    const DWORD createErr = GetLastError();

    // 事件也带上同一份 DACL。`CreateEventW` 的语义是**「有就用、没有就建」**，
    // 所以「我们建的」和「接管别人的」两种情况一次搞定，不用分叉。
    // 顺序要紧：必须在 LocalFree 之前，描述符要活到两个事件都建完。
    //
    // 事件名 = 段名 + 后缀（契约第 1 节）。所以两个后端（`Global\` / `Local\`）
    // 各自有一对事件，互不干扰 —— 同一台机器上同时只装一个后端，但调试时
    // 两个都在也不是不可能，那时候它们各读各的段。
    const std::wstring frameReadyName = m_sectionName + L".FrameReady";
    const std::wstring writerAliveName = m_sectionName + L".WriterAlive";
    m_frameReady.reset(CreateEventW(&sa, FALSE, FALSE, frameReadyName.c_str()));
    m_writerAlive.reset(CreateEventW(&sa, FALSE, FALSE, writerAliveName.c_str()));
    LocalFree(sd);

    if (!mapping.valid()) {
        LogOpenFailureOnce(createErr, "建段");
        return;
    }

    // 大小传 0 = 映射整段。再用 VirtualQuery 问出实际长度：地址空间里
    // 「这段映射有多大」只有系统知道，而我们要靠它防越界。
    void* view = MapViewOfFile(mapping.get(), FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (view == nullptr) {
        LogOpenFailureOnce(GetLastError(), "映射段");
        return;
    }

    SIZE_T viewSize = 0;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(view, &mbi, sizeof(mbi)) == sizeof(mbi)) viewSize = mbi.RegionSize;

    BYTE* base = static_cast<BYTE*>(view);

    // ERROR_ALREADY_EXISTS = 段不是我们建的：可能是另一个 Frame Server 实例共用的，
    // 也可能是上一个进程崩了留下的。
    //
    // 接管之后**头的几何必须归我们**，不能像以前那样「能用就原样留着」：
    // 那个头是上一个实例按**它当时读到的配置**写的，而配置是会变的。
    // 留着的话就会出现「这个源对外声明 1080p、段里却按 720p 写」，
    // 写方跟着头走 → 画面尺寸永远不对，而且什么都不报。
    const bool created = (createErr != ERROR_ALREADY_EXISTS);
    if (created) {
        WriteHeader(base, viewSize);
    } else if (!HeaderUsable(base, viewSize)) {
        Log("ShmemFrameSource：接管到一个头不可用的段（上一个实例崩了留下的？），重写它的头");
        WriteHeader(base, viewSize);
    } else {
        // 头能用：再比一下几何。一样就**原样留着** —— 重写会清掉三个帧槽，
        // 读方下一帧会退一次彩条。这个代价只在几何真的变了的时候才值得付。
        //
        // 几何不一样的情形：① 用户改了配置（正是引入配置要解决的问题）；
        // ② 接管到另一个实例的段而两边配置不同 —— 那种情况两边会互相重写，
        //    但同一份机器级配置下不该出现，出现了也说明有人正在改配置。
        const ShmemHeader* hdr = reinterpret_cast<const ShmemHeader*>(base);
        if (hdr->width != m_width || hdr->height != m_height || hdr->fps != m_fps) {
            Log("ShmemFrameSource：接管到的段里写的是 %ux%u@%u，本实例是 %ux%u@%u（配置改过？）"
                "—— 按本实例的重写头的几何，帧槽一并清掉，读方下一帧会退一次彩条",
                (unsigned)hdr->width, (unsigned)hdr->height, (unsigned)hdr->fps, m_width, m_height,
                m_fps);
            WriteHeader(base, viewSize);
            // 帧槽刚被清空，所以「见过写方的帧」这件事**此刻不再成立** —— 段里
            // 确实一帧都没有了。不重置的话下面 `found == 0` 会走「三个槽同时都在被写」
            // 那条分支，打出一句和事实无关的「异常」，把人往错的方向带。
            // 写方下一帧发出来它会重新置上，并照常打「拿到写方的第一帧」。
            m_sawWriterFrame = false;
        }
    }

    m_mapping = std::move(mapping);
    m_view = base;
    m_viewSize = viewSize;
    m_createdSection = created;

    Log("ShmemFrameSource：共享内存段%s —— %s（视图 %llu 字节），FrameReady=%s、WriterAlive=%s",
        created ? "已建立" : "已接管", WideToUtf8(m_sectionName.c_str()).c_str(),
        static_cast<unsigned long long>(m_viewSize), m_frameReady.valid() ? "有" : "无",
        m_writerAlive.valid() ? "有" : "无");
}

void ShmemFrameSource::LogOpenFailureOnce(DWORD err, const char* what) {
    if (m_loggedOpenFailure) return;
    m_loggedOpenFailure = true;

    if (err == ERROR_ACCESS_DENIED) {
        // 这一条值得单独说：反转之后**创建方是这一侧**，所以「拒绝访问」不再是
        // 「写方没在跑」的意思，而是段压根建不出来。见 kSddl 上面那段注释。
        //
        // 措辞按命名空间分岔，因为**两个后端的成因完全不同**，指向的排查方向也
        // 完全不同：
        //   * `Global\`：十有八九是这一侧的进程**没有 SeCreateGlobalPrivilege**。
        //     MF 那侧（session 0 的 LocalService）有；要是这条日志出现在 MF 那侧，
        //     说明 DLL 被加载进了一个不该加载它的进程（或者服务配置被改过）。
        //   * `Local\`：**不需要那个特权**，所以「拒绝访问」只可能是 DACL 的事
        //     （段/事件被另一个身份建走了、或者 SDDL 里漏了这个调用者的 SID）。
        //     往特权那边查是白费功夫。
        const bool isGlobal = m_sectionName.compare(0, 7, L"Global\\") == 0;
        Log("ShmemFrameSource：%s 被拒绝访问（err=5）。段名 %s（%s），%s。先按合成彩条出画面",
            what, WideToUtf8(m_sectionName.c_str()).c_str(), isGlobal ? "Global" : "Local",
            isGlobal ? "建 Global\\ 对象要 SeCreateGlobalPrivilege（服务账户有、交互用户没有），"
                       "或者段被另一个身份建走了"
                     : "Local\\ 不需要任何特权，所以这是 DACL 的问题：段或事件被"
                       "另一个身份建走了，或者 SDDL 里没有这个调用者的 SID");
        return;
    }

    Log("ShmemFrameSource：%s 失败（err=%lu）—— 先按合成彩条出画面", what,
        (unsigned long)err);
}

// ---------------------------------------------------------------------------
// 取帧
// ---------------------------------------------------------------------------

HRESULT ShmemFrameSource::GetFrame(const FrameRequest& req, LONGLONG* ptsUs, UINT64* frameIndex,
                                   bool* isNew) {
    if (ptsUs != nullptr) *ptsUs = 0;
    if (frameIndex != nullptr) *frameIndex = 0;
    if (isNew != nullptr) *isNew = false;

    if (m_shutdown) return VCM_E_SHUTDOWN;
    if (req.dst == nullptr || req.width < 2 || req.height < 2 || req.dstStride < req.width) {
        return E_INVALIDARG;
    }

    // 防御性再核一遍容量。调用方（`VcamSource::CreateSample`）算过才调，
    // 但越界写进别人的内存比返回一个错误难查太多。
    const UINT32 need = Nv12FrameBytes(req.dstStride, req.height);
    if (req.dstCapacity < need) {
        Log("ShmemFrameSource::GetFrame 目标缓冲太小 cap=%u need=%u", req.dstCapacity, need);
        return E_INVALIDARG;
    }

    ++m_callCount;
    TryOpenOrCreate();

    if (m_view == nullptr) {
        // 段没建起来（权限/名字的问题，不是「写方没在跑」）。给彩条（见类注释）。
        return m_bars.GetFrame(req, ptsUs, frameIndex, isNew);
    }

    // 等新帧。**只在已经进入稳态之后等**：还没有第一帧时等 100 ms 会把彩条拖成
    // 10 fps；而 Frame Server 本来就一秒问几百次，轮询足够快。
    //
    // 等到超时也照样往下走 —— 「没有新帧」不是错误，是契约 4.1 描述的正常情况
    // （手机断流、或者 PC 端在重配编码器，会停 100~300 ms）。
    if (m_sawWriterFrame && m_frameReady.valid()) {
        WaitForSingleObject(m_frameReady.get(), kWaitTimeoutMs);
    }

    // ---- 读头，带 seqlock 复验（契约 2.1）----
    const ShmemHeader* hdr = reinterpret_cast<const ShmemHeader*>(m_view);
    UINT32 w = 0, h = 0, stride = 0, format = 0;
    LONGLONG pts = 0;
    bool headerStable = false;
    for (int attempt = 0; attempt < 8; ++attempt) {
        const LONG64 s1 = hdr->headerSeqlock;
        if (s1 & 1) continue;  // 写方正在改配置
        w = hdr->width;
        h = hdr->height;
        stride = hdr->stride;
        format = hdr->format;
        pts = hdr->ptsUs;  // [8,56) 之间，也在 seqlock 的保护范围内
        const LONG64 s2 = hdr->headerSeqlock;
        if (s1 == s2) {
            headerStable = true;
            break;
        }
    }

    const bool headerUsable =
        headerStable && hdr->magic == kMagic && hdr->version == kVersion && format == kFormatNv12 &&
        PlausibleGeometry(w, h, stride);
    if (!headerUsable) {
        // 段在、头不可用：上一个写方崩了留下的脏段，或者对面的版本不是 v1。
        // 给彩条，而且**只吼一次** —— Frame Server 一秒问几百次，每次都打日志
        // 会把真正有用的那几行冲掉。
        if (!m_loggedBadHeader) {
            m_loggedBadHeader = true;
            Log("ShmemFrameSource：段在但头不可用（magic=0x%08lX version=%u format=%u "
                "%ux%u stride=%u）—— 先按合成彩条出画面",
                (unsigned long)hdr->magic, (unsigned)hdr->version, (unsigned)format, (unsigned)w,
                (unsigned)h, (unsigned)stride);
        }
        return m_bars.GetFrame(req, ptsUs, frameIndex, isNew);
    }

    const UINT32 srcN = Nv12FrameBytes(stride, h);
    const SIZE_T slotBytes = sizeof(ShmemSlot) + srcN;
    const SIZE_T required = sizeof(ShmemHeader) + kSlotCount * slotBytes;
    if (m_viewSize != 0 && required > m_viewSize) {
        // 头里的尺寸比段本身还大 = 头是垃圾。别按它算偏移，那是越界读。
        if (!m_loggedBadHeader) {
            m_loggedBadHeader = true;
            Log("ShmemFrameSource：段只有 %llu 字节，头里却写着 %llu —— 按彩条出画面",
                (unsigned long long)m_viewSize, (unsigned long long)required);
        }
        return m_bars.GetFrame(req, ptsUs, frameIndex, isNew);
    }

    // 尺寸对不上只按「新的那一对」吼一次：PC 端换了分辨率就会一直对不上，
    // 每次取帧打一行会把日志里真正有用的那几行冲掉。
    if ((w != req.width || h != req.height) && (w != m_loggedMismatchW || h != m_loggedMismatchH)) {
        m_loggedMismatchW = w;
        m_loggedMismatchH = h;
        Log("ShmemFrameSource：写方发的是 %ux%u，我们对外声明的是 %ux%u —— 只拷能对上的"
            "左上角、其余留黑。要真修，得让写方按这个尺寸发，或者让源的媒体类型跟着写方走",
            w, h, req.width, req.height);
    }

    // ---- 挑最新的完整槽（契约 4 第 2 步）----
    //
    // 每个槽都要**两读 seqlock 夹一次 frameIndex**：只看头里的 frameIndex 的话，
    // 从「读完它」到「挑槽」之间写方又推进了，就会挑错槽 —— 这正是契约 2.3
    // 为什么要在槽前缀里冗余一份帧号。
    int order[kSlotCount];
    UINT64 orderIdx[kSlotCount];
    int found = 0;
    for (UINT32 i = 0; i < kSlotCount; ++i) {
        const BYTE* base = m_view + sizeof(ShmemHeader) + static_cast<size_t>(i) * slotBytes;
        const ShmemSlot* slot = reinterpret_cast<const ShmemSlot*>(base);
        const LONG64 s1 = slot->slotSeqlock;
        if (s1 & 1) continue;
        const UINT64 idx = static_cast<UINT64>(slot->frameIndex);
        const LONG64 s2 = slot->slotSeqlock;
        if (s1 != s2) continue;
        // idx == 0 = 这一槽从没被写过（段是零初始化的）。不能当成有效帧，
        // 否则「一帧都没发布过」和「发布了第 0 帧」就分不出来。
        if (idx == 0) continue;
        order[found] = static_cast<int>(i);
        orderIdx[found] = idx;
        ++found;
    }

    if (found == 0) {
        if (!m_sawWriterFrame) {
            // 写方起来了但还没出过画面（或者还在慢慢填第一个槽）。给彩条，
            // 理由和上面一样；等它发出第一帧就再也不会走这条路。
            return m_bars.GetFrame(req, ptsUs, frameIndex, isNew);
        }
        // 见过帧、这一轮却一个可用的槽都没有：要么三个槽同时都在被写（单个写者的
        // 前提下不该发生），要么槽里的帧号全是 0。真发生了也只能再用一次上一帧：
        // 契约 4.1 明确要求**不能吐黑帧**。这里没有自己的副本可用，所以退回彩条是
        // 唯一诚实的下策，而且要吵一声。
        //
        // （还有一个无害的来源：刚按新几何重写过头的段这里会先把帧槽清掉，
        //   那条路会重置 `m_sawWriterFrame`，所以走不到这个分支 —— 留着这句是
        //   为了万一它真出现了，日志能指向两个不同的方向。）
        ++m_repeatCount;
        Log("ShmemFrameSource：三个槽都没有可用的帧（同时在被写，或帧号全为 0），本次退回合成彩条");
        return m_bars.GetFrame(req, ptsUs, frameIndex, isNew);
    }

    // 按帧号从大到小试：最新的优先，写它那一槽恰好在被写就退而求其次。
    for (int a = 1; a < found; ++a) {
        const int slotI = order[a];
        const UINT64 idx = orderIdx[a];
        int b = a - 1;
        while (b >= 0 && orderIdx[b] < idx) {
            orderIdx[b + 1] = orderIdx[b];
            order[b + 1] = order[b];
            --b;
        }
        orderIdx[b + 1] = idx;
        order[b + 1] = slotI;
    }

    for (int a = 0; a < found; ++a) {
        const BYTE* base =
            m_view + sizeof(ShmemHeader) + static_cast<size_t>(order[a]) * slotBytes;
        if (!CopySlotStable(base, req.dst, req.dstStride, req.width, req.height, stride, w, h)) {
            continue;  // 这一槽 8 次都没拷稳，换下一槽
        }

        const UINT64 idx = orderIdx[a];
        // 先算再改 —— 这两行顺序反了的话，下面那行日志永远打「重复」。
        const bool fresh = (idx != m_lastFrameIndex);
        if (fresh) {
            m_lastFrameIndex = idx;
            ++m_newCount;
            if (isNew != nullptr) *isNew = true;
        } else {
            // 契约 4.2：没有新帧时返回上一帧的**新副本**。这里做的是同一次拷贝，
            // 只是帧号没变 —— 对消费端来说仍然是一帧该交的帧。
            ++m_repeatCount;
        }

        if (!m_sawWriterFrame) {
            m_sawWriterFrame = true;
            Log("ShmemFrameSource：拿到写方的第一帧（%ux%u stride=%u 帧号 %llu）—— "
                "从这一刻起画面是真实来源，不再是合成彩条",
                w, h, stride, (unsigned long long)idx);
        }

        if (frameIndex != nullptr) *frameIndex = idx;
        // 这个 pts 只进日志。**不给 IMFSample 用**：sample time 必须是 QPC 绝对时间，
        // 由 `VcamSource::CreateSample` 用 MFGetSystemTime() 盖（见 FrameSource.h 里
        // 抄的那段官方原文）。写方给的是它自己的时基，两者不是一回事。
        if (ptsUs != nullptr) *ptsUs = pts;

        if (m_callCount <= 3 || (m_callCount % 300) == 0) {
            Log("ShmemFrameSource::GetFrame #%llu：第 %llu 帧（%s），源 %ux%u stride=%u -> "
                "目标 %ux%u stride=%u",
                (unsigned long long)m_callCount, (unsigned long long)idx,
                fresh ? "新帧" : "重复", w, h, stride, req.width, req.height, req.dstStride);
        }
        return S_OK;
    }

    // 三个槽都拷不稳。契约 4 的兜底是「再用上一帧」，这里因为没有自己的副本，
    // 退到彩条 —— 但必须吵一声，这属于不该出现的路径。
    Log("ShmemFrameSource：所有可用槽都拷不稳（连 8 次 seqlock 都不一致），改用合成彩条");
    return m_bars.GetFrame(req, ptsUs, frameIndex, isNew);
}

}  // namespace vcam
