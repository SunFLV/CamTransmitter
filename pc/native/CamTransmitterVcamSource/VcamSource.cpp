#include "VcamSource.h"

#include "GuidUtil.h"
#include "Guids.h"
#include "InterfaceName.h"
#include "Log.h"
#include "MediaTypeHelpers.h"
#include "Nv12.h"
#include "ShmemFrameSource.h"
#include "VcamConfig.h"

namespace vcam {

// ---------------------------------------------------------------------------
// 创建
// ---------------------------------------------------------------------------

namespace {

/// 已发布的相机 profile 过滤串，**由 `kMaxFps` 拼出来**。
///
/// 以前这串是写死在 `AddProfileFilter` 调用点上的字面量
/// `((RES==;FRT<=30,1;SUT==))`，和 `Common.h` 里的 `kMaxFps = 30`
/// 是两个互不相干的 30。改一处忘一处的表现非常难查：**相机 App 里那个档看得见、
/// 选中了却拿不到帧** —— 两边单看都「是对的」，而错的是它们不一致。
/// 现在唯一来源是 `kMaxFps`，并且启动时会把这串实际用的值打进日志。
///
/// `RES==` 是**不限分辨率**（所以配置改成 4K 仍然落在这一档里），`SUT==` 同理不限子类型；
/// 这串唯一约束的就是帧率。
void BuildProfileFilter(wchar_t* buffer, size_t count) {
    swprintf_s(buffer, count, L"((RES==;FRT<=%u,1;SUT==))", vcam::kMaxFps);
}

}  // namespace

HRESULT VcamSource::Create(VcamSource** ppSource) {
    if (ppSource == nullptr) return E_POINTER;
    *ppSource = nullptr;

    ComPtr<VcamSource> source(new (std::nothrow) VcamSource());
    VCM_RETURN_HR_IF_NULL(source.Get(), E_OUTOFMEMORY);

    // 引用计数从这里就是 1（成员初始化），ComPtr 接过去。
    // Initialize 里建流会给源再加一个引用（见 VcamStream 的引用计数说明）——
    // 那构成了一个环，由 Shutdown 断开。
    VCM_RETURN_IF_FAILED(source->Initialize());

    *ppSource = source.Detach();
    return S_OK;
}

HRESULT VcamSource::Initialize() {
    Log("==== VcamSource::Initialize 开始 (pid=%lu) ====", (unsigned long)GetCurrentProcessId());

    // ---- 几何尺寸：机器级配置说了算（见 VcamConfig.h）----
    //
    // ★ 这**是唯一的插入点**，而且位置要紧：下面 `m_width/m_height/m_fps` 会同时喂给
    //   帧来源（`m_frameSource->Initialize(m_width, m_height, m_fps)`）和对外媒体类型
    //   （`CreateNv12MediaType(m_width, m_height, m_fps, ...)`），所以在这里定下来，
    //   就同时决定了「共享内存段里多大」和「Zoom 里显示多大」两件事。
    //
    //   还必须早于下面的相机 profile 发布：那个过滤串写死了 `FRT<=30`，
    //   而配置里的 fps 已经被 clamp 到 `kMaxFps`（也是 30），两边才自洽。
    //   声明一个自己满足不了的档，只会让消费端挑到一个拿不到帧的档。
    const VcamGeometry geo = ReadVcamConfig();
    m_width = geo.width;
    m_height = geo.height;
    m_fps = geo.fps;
    // m_stride 不在这里定 —— 它只有一个来源（下面 m_stride = m_width），
    // 两处都写反而让人以为它们可能不一致。

    if (geo.fromFile) {
        Log("VcamSource：几何尺寸取自配置 %s -> %ux%u@%u%s",
            WideToUtf8(VcamConfigPath().c_str()).c_str(), (unsigned)m_width, (unsigned)m_height,
            (unsigned)m_fps, geo.adjusted ? "（有值超范围或写错了，已规整）" : "");
    } else {
        Log("VcamSource：没有配置文件（%s），用缺省的 %ux%u@%u",
            WideToUtf8(VcamConfigPath().c_str()).c_str(), (unsigned)m_width, (unsigned)m_height,
            (unsigned)m_fps);
    }

    VCM_RETURN_IF_FAILED(MFCreateEventQueue(&m_eventQueue));

    // 源属性。内容不重要，但必须存在 —— 有些管线会直接问它要。
    VCM_RETURN_IF_FAILED(MFCreateAttributes(&m_sourceAttributes, 8));

    // ★ 设备身份。和 VcamActivate 里那份是同一组键，**两边都要有**。
    //
    //   MF 的设备模型里，激活器那份是「报名时用的」，源这份是「被激活之后
    //   管线问它是谁用的」。哪一边缺了，读它的那条路径就拿到
    //   MF_E_ATTRIBUTENOTFOUND —— 而两条路径都存在，所以两份都摆上，
    //   不去猜 Frame Server 走的是哪一条。
    VCM_RETURN_IF_FAILED(m_sourceAttributes->SetGUID(
        MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID));
    VCM_RETURN_IF_FAILED(m_sourceAttributes->SetGUID(
        MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_CATEGORY, CATEGORY_VideoCamera));
    VCM_RETURN_IF_FAILED(m_sourceAttributes->SetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES,
                                                       MFFrameSourceTypes_Color));

    // ---- 虚拟摄像头的能力探针（三个键里的后两个）----
    //
    // 这两个和 VcamActivate 里那个 PROVIDE_ASSOCIATED_CAMERA_SOURCES 是同一类东西：
    // Frame Server 在建好源之后会挨个问，而**问不到就记一个
    // MF_E_ATTRIBUTENOTFOUND 回去**。三个都补齐之前，Start 一直失败在同一个错误码上。
    //
    // 两个都补在**源**这边，依据是日志：那两次读取紧跟在
    // `VcamSource::QueryInterface IUnknown -> S_OK` 后面，说明问的是媒体源。
    // （这就是日志里带 owner 那一栏的价值 —— 补错边一点都不报错，只是继续失败。）

    // 同样答 FALSE：我们这个源不附带任何真实摄像头。
    VCM_RETURN_IF_FAILED(m_sourceAttributes->SetUINT32(
        MF_VIRTUALCAMERA_PROVIDE_ASSOCIATED_CAMERA_SOURCES, FALSE));

    // 「哪个 App 负责配置这个摄像头」。**我们没有**，所以明确回答「没有」
    // （空串），而不是让这次读取失败。
    // 这个值只在用户去点「配置摄像头」时才会被用到，`Start` 这一路不会碰它，
    // 所以空串在这里是安全的 —— 但如果将来真的做了配置 App，这里要换成它的
    // package family name。
    VCM_RETURN_IF_FAILED(m_sourceAttributes->SetString(
        MF_VIRTUALCAMERA_CONFIGURATION_APP_PACKAGE_FAMILY_NAME, L""));

    // 传感器标定档集合（相机 profile 那一套）。合成源没有标定数据，
    // 用一个**空集合**表达「一个都没有」—— 空集合和「读不到」是不同的答案，
    // 而 Frame Server 要的是前者。
    //
    // ★★ 这里必须是 `MFCreateSensorProfileCollection`，**不是** `MFCreateCollection`。
    //    第一版用的是后者，日志里那一行于是长这样：
    //
    //        IMFAttributes[source]: 没有属性 MF_DEVICEMFT_SENSORPROFILE_COLLECTION （hr=0x80004002）
    //
    //    `0x80004002` 是 E_NOINTERFACE —— 注意它**不是** MF_E_ATTRIBUTENOTFOUND：
    //    说明 Frame Server 拿到了我们的对象，只是在 QI 它要的那个接口时失败了。
    //    它要的是 `IMFSensorProfileCollection`（`mfidl.h:20942`，{C95EA55B-...}），
    //    而 `MFCreateCollection` 造出来的东西只实现 `IMFCollection`，两个是不同的东西：
    //    前者是「摄像头的 profile 列表」，后者是通用容器。
    //    用对了工厂，`Start` 才算把这个键答完。
    //
    //    这条是**官方示例的做法**（`MF_DEVICEMFT_SENSORPROFILE_COLLECTION` 的文档
    //    和 Camera Profile V2 的示例都是 `MFCreateSensorProfileCollection`），
    //    只是错误码看起来像「属性不存在」，很容易领错方向。
    ComPtr<IMFSensorProfileCollection> sensorProfiles;
    VCM_RETURN_IF_FAILED(MFCreateSensorProfileCollection(&sensorProfiles));

    // ★★ 集合里**必须**有「传统档」（Legacy）。★★
    //
    // 文档原话：「Legacy profile is mandatory. This is to ensure non-profile aware
    // applications can still function, but with degraded feature sets.」
    // —— 也就是说，**不认 profile 的那些老应用能不能用，取决于这一档在不在**。
    //
    // 第一版这里只建了一个**空集合**，理由是「合成源没有标定数据」。方向错了：
    // 空集合对 Frame Server 的含义不是「没有额外能力」，而是「这个源声明了 profile
    // 集合、但里面一个可用的都没有」—— 那是一份**不完整的能力声明**。
    //
    // 过滤串的格式来自官方示例：`((RES==;FRT<=N,1;SUT==))`，含义是
    // 「分辨率不限、帧率 <= N、子类型不限」—— 分辨率那一栏写的是 `RES==`，
    // 也就是**不限**，所以配置改成 4K 仍然落在这一档里。
    // N 由 Common.h 的 kMaxFps 拼出来（见 BuildProfileFilter），不再写字面量。
    // 只加 Legacy、**不加** HighFrameRate（官方示例里那一档要求 FRT>=60，
    // 那是**下限** —— 声明一个自己未必满足的档，只会让消费端挑到一个拿不到帧的档。
    // 注意这和把 kMaxFps 提到 60 不是一回事：那串里的 60 是上限，是放宽）。
    wchar_t profileFilter[64];
    BuildProfileFilter(profileFilter, _countof(profileFilter));

    ComPtr<IMFSensorProfile> legacyProfile;
    VCM_RETURN_IF_FAILED(
        MFCreateSensorProfile(KSCAMERAPROFILE_Legacy, 0, nullptr, &legacyProfile));
    VCM_RETURN_IF_FAILED(legacyProfile->AddProfileFilter(0, profileFilter));
    VCM_RETURN_IF_FAILED(sensorProfiles->AddProfile(legacyProfile.Get()));

    VCM_RETURN_IF_FAILED(
        m_sourceAttributes->SetUnknown(MF_DEVICEMFT_SENSORPROFILE_COLLECTION, sensorProfiles.Get()));
    // ★ 把这串**实际用的值**打出来。它是 kMaxFps 的唯一消费者，而这一档一旦和
    //   Common.h 漂移，症状是「档看得见、选中了没帧」—— 到那时候只有这行日志能对上账。
    Log("VcamSource::Initialize 已发布相机 profile 集合：Legacy 一档（%ls）", profileFilter);

    // 对外的那层壳。**必须在任何东西有机会读到属性之前建好** ——
    // 交出去的是它，不是 m_sourceAttributes。
    VCM_RETURN_IF_FAILED(
        LoggingAttributes::Create(m_sourceAttributes.Get(), "source", &m_publicAttributes));

    // ---- 帧来源。★ 这就是「一行换源」的那个口子 ★ ----
    //
    // 第二阶段：共享内存里的真帧（ShmemFrameSource）。它内部还留着一手 ——
    // 写方（PC 客户端）没跑的时候转交给 SyntheticFrameSource 出彩条，见那个类的注释。
    // 所以这一行就是全部改动，合成源并没有被删掉，只是退成了兜底。
    //
    // 段名必须显式传 **MF 那一个**（`Global\`）：这个源跑在 session 0 的 Frame Server
    // 里，只有 `Global\` 命名空间的对象用户会话看得见。DirectShow 那个滤镜是**同一个类**
    // 的另一个实例，跑在消费进程里，传 `Local\` 那一个 —— 见 ShmemFrameSource.h 的类注释。
    m_frameSource = std::make_unique<ShmemFrameSource>(ResolveSectionName(kMfSectionName));
    VCM_RETURN_HR_IF_NULL(m_frameSource.get(), E_OUTOFMEMORY);
    VCM_RETURN_IF_FAILED(m_frameSource->Initialize(m_width, m_height, m_fps));

    // 这个源里 stride 就等于 width（合成图案是紧密排列的）。
    // 真帧那条路会从契约头里读实际 stride —— 可能被硬件对齐到 16/32/64。
    m_stride = m_width;

    VCM_RETURN_IF_FAILED(BuildStreamDescriptor());

    VCM_RETURN_IF_FAILED(VcamStream::Create(this, m_streamDescriptor.Get(), &m_stream));

    Log("VcamSource::Initialize 完成：%ux%u stride=%u @%u fps", m_width, m_height, m_stride, m_fps);
    return S_OK;
}

HRESULT VcamSource::BuildStreamDescriptor() {
    ComPtr<IMFMediaType> mt;
    VCM_RETURN_IF_FAILED(
        CreateNv12MediaType(m_width, m_height, m_fps, 1, static_cast<LONG>(m_stride), &mt));

    // MFCreateStreamDescriptor(dwStreamIdentifier, cMediaTypes, apMediaTypes, ppDescriptor)
    // 只声明**一个**媒体类型。报多个候选的话管线可能挑中别的，而我们的帧来源只产这一种。
    IMFMediaType* types[1] = {mt.Get()};
    VCM_RETURN_IF_FAILED(MFCreateStreamDescriptor(0, 1, types, &m_streamDescriptor));

    // 把媒体类型标成「当前」。不做这一步，`GetMediaTypeHandler` 那边
    // 拿到的就是「有候选但没选中」，而摄像头没有「没选中」这个状态。
    ComPtr<IMFMediaTypeHandler> handler;
    VCM_RETURN_IF_FAILED(m_streamDescriptor->GetMediaTypeHandler(&handler));
    VCM_RETURN_IF_FAILED(handler->SetCurrentMediaType(mt.Get()));

    // 流上挂的属性。和 GetStreamAttributes 还的那份是同一组键，但那是**另一个对象** ——
    // 描述符交出去之后管线可以随便改，不能让它影响我们的状态。
    //
    // ★ 键的清单**不在这里** —— 和 `CreateStreamAttributes` 共用
    //   `ApplyStreamIdentityAttributes`。原先是两处各写一遍，结果就是描述符这边有
    //   `MF_DEVICESTREAM_STREAM_CATEGORY`、那边没有，而 Frame Server 会从那边读。
    //   见 MediaTypeHelpers.h 里那个函数的注释。
    VCM_RETURN_IF_FAILED(ApplyStreamIdentityAttributes(m_streamDescriptor.Get(), 0));

    return S_OK;
}

// ---------------------------------------------------------------------------
// IUnknown
// ---------------------------------------------------------------------------

STDMETHODIMP VcamSource::QueryInterface(REFIID riid, void** ppv) {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;

    // ★★ 日志必须在**算出结果之后**打，而且必须打**真实**的 hr。
    //
    //   这里原来是另一种写法：先看 `InterfaceName(riid)` 认不认识，
    //   认识就写 "-> S_OK"、不认识就写 "-> E_NOINTERFACE"。
    //   看起来等价，其实是把「名字表」和「我们支持什么」当成了同一件事 ——
    //   而名字表是**纯日志用**的、可以随时往里加东西的。
    //
    //   代价当天就出现了：往名字表里加上 IMFCollection 的那一刻，
    //   日志开始撒谎，打出一行
    //       VcamSource::QueryInterface IMFCollection -> S_OK
    //   而真实返回值是 E_NOINTERFACE（我们根本没有实现 IMFCollection）。
    //   差一点就据此认为「那个接口已经给了」。
    //
    //   教训：一张「只服务日志」的表可以随便加，**但绝不能让日志从它推断结论**。
    HRESULT hr = S_OK;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaSource) ||
        riid == __uuidof(IMFMediaSourceEx) || riid == __uuidof(IMFMediaEventGenerator)) {
        // IMFMediaSource 继承 IMFMediaEventGenerator，三者其实是同一个 this。
        *ppv = static_cast<IMFMediaSourceEx*>(this);
        AddRef();
    } else if (riid == __uuidof(IMFGetService)) {
        *ppv = static_cast<IMFGetService*>(this);
        AddRef();
    } else if (riid == __uuidof(IKsControlCompat)) {
        // ★ 这条是**必需**的，不是「顺手加上」。官方《Frame Server Custom Media
        //   Source》列的五条必需接口里就有 IKsControl，而在此之前我们对它的
        //   18 次 QI 全部回 E_NOINTERFACE。见 KsControl.h。
        *ppv = static_cast<IKsControlCompat*>(this);
        AddRef();
    } else if (riid == __uuidof(IMFAttributes)) {
        // 交出去的是带日志的那层壳，不是 m_sourceAttributes 本体 ——
        // 包了却不交出去等于没包。
        if (m_publicAttributes == nullptr) {
            hr = E_NOINTERFACE;
        } else {
            *ppv = static_cast<IMFAttributes*>(m_publicAttributes.Get());
            m_publicAttributes->AddRef();
        }
    } else {
        hr = E_NOINTERFACE;
    }

    char guidText[40] = {};
    const char* known = InterfaceName(riid);
    if (known == nullptr) GuidToString(riid, guidText);
    Log("VcamSource::QueryInterface %s -> 0x%08lX", known != nullptr ? known : guidText,
        (unsigned long)hr);
    return hr;
}

STDMETHODIMP_(ULONG) VcamSource::AddRef() {
    return static_cast<ULONG>(InterlockedIncrement(&m_refCount));
}

STDMETHODIMP_(ULONG) VcamSource::Release() {
    const ULONG count = static_cast<ULONG>(InterlockedDecrement(&m_refCount));
    if (count == 0) delete this;
    return count;
}

// ---------------------------------------------------------------------------
// IMFMediaEventGenerator —— 全部转发给 IMFMediaEventQueue，不自建队列
// ---------------------------------------------------------------------------

STDMETHODIMP VcamSource::GetEvent(DWORD dwFlags, IMFMediaEvent** ppEvent) {
    return m_eventQueue->GetEvent(dwFlags, ppEvent);
}

STDMETHODIMP VcamSource::BeginGetEvent(IMFAsyncCallback* pCallback, IUnknown* punkState) {
    return m_eventQueue->BeginGetEvent(pCallback, punkState);
}

STDMETHODIMP VcamSource::EndGetEvent(IMFAsyncResult* pResult, IMFMediaEvent** ppEvent) {
    return m_eventQueue->EndGetEvent(pResult, ppEvent);
}

STDMETHODIMP VcamSource::QueueEvent(MediaEventType met, REFGUID guidExtendedType, HRESULT hrStatus,
                                    const PROPVARIANT* pvValue) {
    return m_eventQueue->QueueEventParamVar(met, guidExtendedType, hrStatus, pvValue);
}

// ---------------------------------------------------------------------------
// IMFMediaSource
// ---------------------------------------------------------------------------

STDMETHODIMP VcamSource::GetCharacteristics(DWORD* pdwCharacteristics) {
    // ★ 入口就打一行。这两个方法（这个和 CreatePresentationDescriptor）原本一行日志
    //   都没有，于是排查「Start 失败」时**分不清**下面两种完全不同的局面：
    //   (a) Frame Server 走完了整个源的握手、只是最后某一步不满意；
    //   (b) 它压根没跟这个源说过几句话就放弃了。
    //   两者的修法差了十万八千里，而当时的日志两种情况长得一模一样 ——
    //   「没有日志」被读成了「没发生」，这是个很容易犯的错。
    //   有了这两行，日志的**最后一行**就直接回答「它最远走到哪」。
    Log("VcamSource::GetCharacteristics 被调用");

    if (pdwCharacteristics == nullptr) return E_POINTER;
    VCM_RETURN_IF_FAILED(CheckShutdown());

    // 摄像头是直播源：没有时长、不能 seek，永远在「现在」。
    // 不加 MFMEDIASOURCE_CAN_PAUSE —— 我们支持 Pause，但更关键的是：
    // 直播源报这个位会让某些消费端试图把它当文件播放器对待。
    *pdwCharacteristics = MFMEDIASOURCE_IS_LIVE;
    return S_OK;
}

STDMETHODIMP VcamSource::CreatePresentationDescriptor(
    IMFPresentationDescriptor** ppPresentationDescriptor) {
    if (ppPresentationDescriptor == nullptr) return E_POINTER;
    *ppPresentationDescriptor = nullptr;
    VCM_RETURN_IF_FAILED(CheckShutdown());

    // 到了这一行，说明「源的握手」真的开始了 —— 见 GetCharacteristics 里的说明。
    Log("VcamSource::CreatePresentationDescriptor 被调用");

    // ★ 描述符本身**每次都要是新的对象** —— 管线会存下来并且可能改它。
    //   流描述符则相反：复用同一个（格式在这个源的生命周期里不变），
    //   这样管线的 PD 里的流和流对象自己持有的那个是同一个。
    IMFStreamDescriptor* streams[1] = {m_streamDescriptor.Get()};
    ComPtr<IMFPresentationDescriptor> pd;
    VCM_RETURN_IF_FAILED(MFCreatePresentationDescriptor(1, streams, &pd));

    // 不预先 SelectStream —— 让管线自己选，这是常规做法。
    // 如果实测发现 Start 从来没被带着选中的流调过，再回来把第 0 路选上。

    *ppPresentationDescriptor = pd.Detach();
    return S_OK;
}

STDMETHODIMP VcamSource::Start(IMFPresentationDescriptor* pPresentationDescriptor,
                               const GUID* pguidTimeFormat, const PROPVARIANT* pvarStartPosition) {
    VCM_RETURN_IF_FAILED(CheckShutdown());
    if (pPresentationDescriptor == nullptr) return E_INVALIDARG;

    // 时间格式只认默认的（nullptr 或 GUID_NULL）。直播源没有别的可选。
    if (pguidTimeFormat != nullptr && *pguidTimeFormat != GUID_NULL) {
        Log("VcamSource::Start 不支持的时间格式 -> MF_E_UNSUPPORTED_TIME_FORMAT");
        return MF_E_UNSUPPORTED_TIME_FORMAT;
    }

    // ★ 重复 Start 不是错误，是**常态** —— 这一条是实测定下来的，不是理论。
    //
    // 原来这里在「已经在跑」时返回 MF_E_INVALID_STATE_TRANSITION。它带来的后果
    // 在 Frame Server 下是致命的：**一个源实例服务所有会话**。Frame Server 只在
    // 虚拟摄像头创建时 `CoCreateInstance` 一次，之后每个消费端（相机 App、
    // MediaCapture、MediaFrameReader……）开一个会话就往**同一个实例**上再 Start
    // 一次，而且**中间不一定会先 Stop**。日志实证（01:32:38）：
    //     VcamSource::Start 已经启动 -> MF_E_INVALID_STATE_TRANSITION
    // 那一次之后所有消费端都拿不到帧，画面是黑的，而错误号指向
    // 「设备失效」那种完全无关的方向。
    //
    // 对 MF 来说重复 Start 也是合法的：在已启动的源上调 Start 就是「重新开始」。
    // 所以这里按一次**新的开始周期**处理，下面会重新介绍流、重新报 Started。
    const bool restart = (m_state == SourceState::Started);

    // 至少要有一路流被选中。我们只有一路，所以「有没有选中的」就够了 ——
    // 不用去比对 ID（那样反而会在 PD 里的流描述符不是同一个对象时误判）。
    DWORD streamCount = 0;
    VCM_RETURN_IF_FAILED(pPresentationDescriptor->GetStreamDescriptorCount(&streamCount));
    bool anySelected = false;
    for (DWORD i = 0; i < streamCount; ++i) {
        BOOL selected = FALSE;
        ComPtr<IMFStreamDescriptor> sd;
        VCM_RETURN_IF_FAILED(
            pPresentationDescriptor->GetStreamDescriptorByIndex(i, &selected, &sd));
        if (selected) anySelected = true;
    }
    if (!anySelected) {
        Log("VcamSource::Start 没有任何选中的流 -> MF_E_INVALIDREQUEST");
        return MF_E_INVALIDREQUEST;
    }

    // 新会话的时间原点是**它自己开始的这一刻**。
    // 放在 Start 而不是 Initialize：Frame Server 每次开一个消费端会话都会在同一个
    // 实例上再 Start 一次，每个会话的时间戳都要从零起算 —— 不重置的话新会话的第一帧
    // 就带着上一个会话攒下来的时间，管线的表现和「设备坏了」一模一样。
    if (m_frameSource) m_frameSource->OnStreamStart();

    m_state = SourceState::Started;
    // 每个 Start 周期都要重新介绍这一路流 —— 「一路只发一次」说的是**一个周期内**
    // 只有一次，不是这个源的一生只有一次。新会话的管线没收到 MENewStream 就不知道
    // 该等哪一路流，会一直等下去（症状和「设备失效」一样）。
    m_stream->BeginStartCycle();
    m_stream->SetState(SourceState::Started);

    // ★ 官方示例在 Start 里的顺序是「先 SetStreamState(RUNNING)，再发 MENewStream」：
    //     RETURN_IF_FAILED (_stream.Get()->SetStreamState(MF_STREAM_STATE_RUNNING));
    //     RETURN_IF_FAILED (_stream.As(&spunkStream));
    //     RETURN_IF_FAILED (_spEventQueue->QueueEventParamUnk(met, ...));
    //   跟上这一句，是为了让框架在收到 MENewStream、QI 到 IMFMediaStream2 之后
    //   问 `GetStreamState` 时看到的是 RUNNING，而不是 STOPPED。
    VCM_RETURN_IF_FAILED(m_stream->SetStreamState(MF_STREAM_STATE_RUNNING));

    // 事件顺序（顺序有讲究，不能换）：
    //   1. MENewStream            —— 介绍这一路流。一个 Start 周期内只发一次，
    //                               重复发会让管线以为多出来一路。
    //   2. MEStreamStarted        —— 流自己的队列
    //   3. MESourceStarted        —— 源的队列
    // MENewStream 必须早于该流的第一个 MEMediaSample，否则管线收到帧时还不知道它属于谁。
    VCM_RETURN_IF_FAILED(m_stream->QueueNewStream(m_eventQueue.Get()));

    // 起始位置：直播源收到 VT_EMPTY 是常态，换成 VT_I8(0) 再往上抛 ——
    // 空 PROPVARIANT 传到某些消费端会被当成「非法时间」。
    PROPVARIANT varStart;
    PropVariantInit(&varStart);
    if (pvarStartPosition == nullptr || pvarStartPosition->vt == VT_EMPTY) {
        varStart.vt = VT_I8;
        varStart.hVal.QuadPart = 0;
    } else {
        const HRESULT hrCopy = PropVariantCopy(&varStart, pvarStartPosition);
        if (FAILED(hrCopy)) {
            PropVariantClear(&varStart);
            return hrCopy;
        }
    }

    HRESULT hr = m_stream->QueueStreamStarted(&varStart);
    if (SUCCEEDED(hr)) {
        hr = m_eventQueue->QueueEventParamVar(MESourceStarted, GUID_NULL, S_OK, &varStart);
    }
    PropVariantClear(&varStart);
    VCM_RETURN_IF_FAILED(hr);

    Log("VcamSource::Start 完成%s，事件已排队（MENewStream / MEStreamStarted / MESourceStarted）",
        restart ? "（重复调用：又开了一个会话，当成重新开始）" : "");
    return S_OK;
}

STDMETHODIMP VcamSource::Stop() {
    VCM_RETURN_IF_FAILED(CheckShutdown());

    // 已经停了就当无事发生，返回 S_OK。
    // 文档说这种情况该返回 MF_E_INVALID_STATE_TRANSITION，但「停一个已经停了的源」
    // 是个空操作而不是编程错误，而多返回一个错误有可能让 Frame Server 直接
    // 把设备判死。这里选宽松那一侧。
    if (m_state == SourceState::Stopped) return S_OK;

    m_state = SourceState::Stopped;
    if (m_stream) {
        m_stream->SetState(SourceState::Stopped);
        // 和 Start 里那句对称：流的 `IMFMediaStream2` 状态也要跟着回去。
        VCM_RETURN_IF_FAILED(m_stream->SetStreamState(MF_STREAM_STATE_STOPPED));
        VCM_RETURN_IF_FAILED(m_stream->QueueStreamStopped());
    }
    VCM_RETURN_IF_FAILED(m_eventQueue->QueueEventParamVar(MESourceStopped, GUID_NULL, S_OK, nullptr));

    Log("VcamSource::Stop 完成");
    return S_OK;
}

STDMETHODIMP VcamSource::Pause() {
    VCM_RETURN_IF_FAILED(CheckShutdown());

    // ★ 直播源**不支持** Pause，文档要求这里返回 MF_E_INVALID_STATE_TRANSITION。
    //   原实现是真的会「暂停」：把状态改成 Paused、发 MEStreamPaused/MESourcePaused，
    //   然后 `RequestSample` 里那句 `if (m_state != Started) return
    //   MF_E_MEDIA_SOURCE_NOT_STARTED` 就开始对**每一个**拉帧请求回错误 ——
    //   而那条早退路径当时**一行日志都没有**，于是「暂停过一次」和「设备坏了」
    //   在日志里长得一模一样。这种「没日志被读成没发生」的坑这个文件里已经踩过一次
    //   （见 GetCharacteristics 上面那段）。
    //
    //   现在按文档办：Pause 这条路直接关掉，谁都不许把源留在 Paused 状态。
    //   出处：《Frame Server Custom Media Source》的 Seeking and Pausing 一节 ——
    //   「Custom Media Sources supported through the Frame Server framework don't
    //     support Seek or Pause operations. ... IMFMediaSource::Pause should return
    //     MF_E_INVALID_STATE_TRANSITION」。
    Log("VcamSource::Pause -> MF_E_INVALID_STATE_TRANSITION（直播源不支持暂停）");
    return MF_E_INVALID_STATE_TRANSITION;
}

STDMETHODIMP VcamSource::Shutdown() {
    if (m_shutdown) return MF_E_SHUTDOWN;
    m_shutdown = true;
    m_state = SourceState::Shutdown;

    // 顺序：先流后源。两个队列都必须关 —— 那是唯一能把卡在 BeginGetEvent 里的
    // 线程放出来的东西，不关的话 DLL 卸载会死锁。
    if (m_stream) {
        m_stream->SetState(SourceState::Shutdown);
        m_stream->ShutdownInternal();
    }
    if (m_eventQueue) m_eventQueue->Shutdown();

    if (m_frameSource) {
        m_frameSource->Shutdown();
        m_frameSource.reset();
    }

    // ★ 断开源 <-> 流的循环引用（见 VcamStream 的注释）。
    //   必须放在两个队列都关掉之后：管线那边如果还握着流，流就继续替我们保命，
    //   等它也放了再一起走。
    m_stream.Reset();
    m_streamDescriptor.Reset();

    Log("VcamSource::Shutdown 完成");
    return S_OK;
}

// ---------------------------------------------------------------------------
// IMFMediaSourceEx
// ---------------------------------------------------------------------------

STDMETHODIMP VcamSource::GetSourceAttributes(IMFAttributes** ppAttributes) {
    if (ppAttributes == nullptr) return E_POINTER;
    *ppAttributes = nullptr;
    VCM_RETURN_IF_FAILED(CheckShutdown());

    // 入口日志。这一行回答的是「Frame Server 到底走的是 QI(IMFAttributes)
    // 还是 IMFMediaSourceEx 这条路」—— 两条我们都做了，但排查时要知道是哪条在起作用。
    Log("VcamSource::GetSourceAttributes 被调用");

    // 同样是那层壳（和 QueryInterface(IMFAttributes) 保持同一个对象，
    // 否则同一个源通过两条路问出来的属性是两个不同的东西）。
    if (m_publicAttributes == nullptr) return E_UNEXPECTED;
    *ppAttributes = m_publicAttributes.Get();
    (*ppAttributes)->AddRef();
    return S_OK;
}

STDMETHODIMP VcamSource::GetStreamAttributes(DWORD dwStreamIdentifier,
                                             IMFAttributes** ppAttributes) {
    if (ppAttributes == nullptr) return E_POINTER;
    *ppAttributes = nullptr;
    VCM_RETURN_IF_FAILED(CheckShutdown());
    if (dwStreamIdentifier != 0) return MF_E_INVALIDSTREAMNUMBER;

    Log("VcamSource::GetStreamAttributes(stream=%lu) 被调用", (unsigned long)dwStreamIdentifier);
    return CreateStreamAttributes(dwStreamIdentifier, ppAttributes);
}

STDMETHODIMP VcamSource::SetD3DManager(IUnknown* pManager) {
    // 我们产的是系统内存 NV12，不用 D3D 纹理。
    //
    // **故意返回 E_NOTIMPL 而不是假装接受它**：返回 S_OK 等于对管线承诺
    // 「我会用这个 manager 出 GPU 帧」，而我们不会 —— 那样管线可能反过来
    // 来要 DXGI buffer，再失败一次，而且失败点离原因很远。
    // 如果实测发现 Frame Server 非要它不可，日志会留下这一行。
    Log("VcamSource::SetD3DManager 被调用（manager=%p）-> E_NOTIMPL", (void*)pManager);
    return E_NOTIMPL;
}

// ---------------------------------------------------------------------------
// IMFGetService
// ---------------------------------------------------------------------------

STDMETHODIMP VcamSource::GetService(REFGUID guidService, REFIID riid, LPVOID* ppvObject) {
    if (ppvObject == nullptr) return E_POINTER;
    *ppvObject = nullptr;

    char svc[40] = {};
    GuidToString(guidService, svc);
    const char* name = InterfaceName(riid);
    if (name != nullptr) {
        Log("VcamSource::GetService %s / %s -> MF_E_UNSUPPORTED_SERVICE", svc, name);
    } else {
        char iid[40] = {};
        GuidToString(riid, iid);
        Log("VcamSource::GetService %s / %s -> MF_E_UNSUPPORTED_SERVICE", svc, iid);
    }

    // 什么都不提供。返回这个码（而不是 E_NOINTERFACE）是 IMFGetService 的约定说法。
    return MF_E_UNSUPPORTED_SERVICE;
}

// ---------------------------------------------------------------------------
// IKsControl
//
// 三个方法一律回 `HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND)` —— 这不是「还没做」，
// 而是**文档规定的正确答案**：AV Stream 的 miniport 没注册某个 KS 操作时，
// 框架返回的就是这个码，文档原话是
//     「ERROR_SET_NOT_FOUND is the standard error code returned by the AV Stream
//       driver framework when a miniport driver does not register a handler for a
//       KS operation. We want to mimic the driver behavior here if we do not
//       support controls.」
// 参数**故意不碰**：它们全是 `KSPROPERTY`/`KSMETHOD`/`KSEVENT` 指针，我们永远
// 不解引用（所以头文件里连结构体定义都不需要，见 KsControl.h）。
//
// 为什么值得为「三个直接返回错误的函数」写这么多：**接口本身是必需的**，
// 而「不给接口」（E_NOINTERFACE）和「给接口但说这个控制不存在」在 Frame Server
// 眼里是两件事。前者它记一个「这个源不合规」，后者它只是把控制项标成不可用。
// ---------------------------------------------------------------------------

namespace {

/// 三个 Ks* 方法共用的节流日志。第一次调用必须逐次看到（判断 Frame Server
/// 是不是真的在用它），之后每 100 次一行。
void LogKsControlCall(const char* which, UINT64 n) {
    if (n <= 3 || (n % 100) == 0) {
        Log("VcamSource::Ks%s #%llu -> HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND)（无控制项）",
            which, (unsigned long long)n);
    }
}

}  // namespace

STDMETHODIMP VcamSource::KsProperty(KSPROPERTY* pProperty, ULONG propertyLength,
                                    void* propertyData, ULONG dataLength, ULONG* bytesReturned) {
    (void)pProperty;
    (void)propertyLength;
    (void)propertyData;
    (void)dataLength;
    if (bytesReturned != nullptr) *bytesReturned = 0;
    LogKsControlCall("Property", ++m_ksControlCount);
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
}

STDMETHODIMP VcamSource::KsMethod(KSMETHOD* pMethod, ULONG methodLength, void* methodData,
                                  ULONG dataLength, ULONG* bytesReturned) {
    (void)pMethod;
    (void)methodLength;
    (void)methodData;
    (void)dataLength;
    if (bytesReturned != nullptr) *bytesReturned = 0;
    LogKsControlCall("Method", ++m_ksControlCount);
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
}

STDMETHODIMP VcamSource::KsEvent(KSEVENT* pEvent, ULONG eventLength, void* eventData,
                                 ULONG dataLength, ULONG* bytesReturned) {
    (void)pEvent;
    (void)eventLength;
    (void)eventData;
    (void)dataLength;
    if (bytesReturned != nullptr) *bytesReturned = 0;
    LogKsControlCall("Event", ++m_ksControlCount);
    return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
}

// ---------------------------------------------------------------------------
// 内部
// ---------------------------------------------------------------------------

HRESULT VcamSource::CheckShutdown() const {
    return m_shutdown ? MF_E_SHUTDOWN : S_OK;
}

HRESULT VcamSource::CreateSample(IUnknown* pToken, IMFSample** ppSample) {
    if (ppSample == nullptr) return E_POINTER;
    *ppSample = nullptr;
    VCM_RETURN_IF_FAILED(CheckShutdown());
    VCM_RETURN_HR_IF_NULL(m_frameSource.get(), MF_E_SHUTDOWN);

    ComPtr<IMFSample> sample;
    VCM_RETURN_IF_FAILED(MFCreateSample(&sample));

    ComPtr<IMFMediaBuffer> buffer;
    ComPtr<IMF2DBuffer2> buffer2D;  // 只有 2D 那条路才非空，用来配对 Unlock2D
    BYTE* dst = nullptr;
    UINT32 capacity = 0;   // 交给帧来源的可写字节数
    UINT32 stride = m_stride;  // 实际行跨距：2D 缓冲的 pitch 可能和 m_stride 不同

    // ---- 缓冲分配：优先 2D，且**验证过才用** ----
    //
    // 文档对 NV12 这类已知的未压缩格式的建议原话是
    //     「For known uncompressed media types (such as YUY2, NV12, and so on) using
    //       system memory, it's recommended to use MFCreate2DMediaBuffer」
    // 官方那个 SimpleMediaSource 示例也就是这么写的（`MFCreate2DMediaBuffer` +
    // `IMF2DBuffer2::Lock2DSize`），而机器上那个能用的虚拟摄像头（Iriun）走的是
    // `MFCreateVideoSampleAllocatorEx` —— 也是同一类「带 pitch 的 2D 缓冲」。
    //
    // 但我们**不盲信**：pitch 和连续长度都要当场验一遍，因为把 UV 平面写在
    // `pitch * height` 处这件事，只有在缓冲确实连续时才成立。验不过就退回上一版的
    // `MFCreateMemoryBuffer`（那条路是已知能跑的，只是「推荐」不如 2D）。
    // 决定只做一次（`m_bufferKind`），并且**必须打在日志里** —— 否则
    // 「这次出的画面是黑的」和「这次用的是哪条路」就对不上了。
    if (m_bufferKind != BufferKind::Memory) {
        HRESULT hr2d = MFCreate2DMediaBuffer(m_width, m_height, VCM_FOURCC('N', 'V', '1', '2'), FALSE,
                                             &buffer);
        if (SUCCEEDED(hr2d)) hr2d = buffer.As(&buffer2D);
        if (SUCCEEDED(hr2d)) {
            LONG pitch = 0;
            BYTE* bufferStart = nullptr;
            DWORD contiguous = 0;
            hr2d = buffer2D->Lock2DSize(MF2DBuffer_LockFlags_Write, &dst, &pitch, &bufferStart,
                                        &contiguous);
            if (SUCCEEDED(hr2d)) {
                const UINT32 need = Nv12FrameBytes(static_cast<UINT32>(pitch), m_height);
                // ★★ 只接受**和我们对外声明的一模一样**的 pitch ★★
                //
                // 以前这里写的是 `pitch >= m_width`，看起来更宽容，其实埋着一个
                // 「声明和实际对不上」的坑：媒体类型上 (MF_MT_DEFAULT_STRIDE) 写的一直
                // 是 m_stride，而 SetCurrentLength 用的是按 pitch 算出来的长度。
                // 两者一旦不等，消费端**照声明的 stride 逐行读**时，每一行都比上一行
                // 错开 (pitch - stride) 字节 —— 画面是斜的，而且不报任何错。
                //
                // 这不是理论：MF 的 2D 缓冲会把 pitch 往上对齐（实测 2160 → 2176），
                // 所以**凡是宽度不是 64 的倍数的几何都会踩到**。它一直没暴露，是因为
                // 几何上限原本正好是 1920（64 的倍数）；上限提到 4096 之后，
                // 手机竖屏 4:3（2880x2160 转 90° → 2160x2880）这种最常见的几何
                // 立刻就露出来了 —— 判据是 vcamctl/ctprobe 那条「首帧 N 字节（NV12 应为 M）」。
                //
                // 对不上就退回 MFCreateMemoryBuffer：那条路是紧密排列的，
                // 声明的 stride 就是真正的 stride，一定自洽。宁可放弃「文档推荐」
                // 的 2D 缓冲，也不能声明一个和缓冲实际排布不符的行跨距。
                // （另一条路是初始化时先建一个一次性的 2D 缓冲问出 pitch、按它声明
                //   媒体类型 —— 那样 2D 缓冲在所有宽度上都能留着。等哪天有了
                //   「非 2D 缓冲出画面不行」的实测依据再换过去。）
                if (pitch == static_cast<LONG>(m_stride) && contiguous >= need) {
                    stride = static_cast<UINT32>(pitch);
                    capacity = need;
                } else {
                    // 形状不对（或 pitch 和声明的 stride 不一致）：别硬用，退回内存缓冲。
                    Log("VcamSource::CreateSample 2D 缓冲的 pitch=%ld 和声明的 stride=%u 不一致"
                        "（连续=%lu 需要=%u），退回 MFCreateMemoryBuffer —— 不能声明一个和"
                        "缓冲实际排布对不上的行跨距（那会让画面斜切）",
                        pitch, m_stride, (unsigned long)contiguous, need);
                    buffer2D->Unlock2D();
                    buffer2D.Reset();
                    buffer.Reset();
                    hr2d = E_FAIL;
                }
            }
        }
        if (SUCCEEDED(hr2d)) {
            if (m_bufferKind != BufferKind::TwoD) {
                m_bufferKind = BufferKind::TwoD;
                Log("VcamSource::CreateSample 用 2D 媒体缓冲：%ux%u NV12 pitch=%u"
                    "（= 媒体类型里声明的那个值，两者必须一致）",
                    m_width, m_height, stride);
            }
        } else {
            m_bufferKind = BufferKind::Memory;
            buffer2D.Reset();
            buffer.Reset();
            Log("VcamSource::CreateSample 2D 缓冲不可用（hr=0x%08lX），改用 MFCreateMemoryBuffer",
                (unsigned long)hr2d);
        }
    }

    if (m_bufferKind == BufferKind::Memory) {
        capacity = Nv12FrameBytes(m_stride, m_height);
        stride = m_stride;
        VCM_RETURN_IF_FAILED(MFCreateMemoryBuffer(capacity, &buffer));
        VCM_RETURN_IF_FAILED(buffer->Lock(&dst, nullptr, nullptr));
    }

    FrameRequest req;
    req.dst = dst;
    req.dstCapacity = capacity;
    req.dstStride = stride;
    req.width = m_width;
    req.height = m_height;

    LONGLONG ptsUs = 0;
    UINT64 frameIndex = 0;
    bool isNew = false;
    const HRESULT hrFrame = m_frameSource->GetFrame(req, &ptsUs, &frameIndex, &isNew);

    // 成功失败都要解锁，而且要用**对应那一半**的解锁函数。
    if (buffer2D != nullptr) {
        buffer2D->Unlock2D();
    } else if (buffer != nullptr) {
        buffer->Unlock();
    }
    VCM_RETURN_IF_FAILED(hrFrame);

    // ★ 不调这个就是经典的「sample 是空的」：下游收到 0 字节，
    //   表现是画面全黑而且没有任何错误。锁过 buffer 已经隐含设了长度，
    //   但那是 Lock 的实现细节，显式写出来。
    VCM_RETURN_IF_FAILED(buffer->SetCurrentLength(capacity));

    VCM_RETURN_IF_FAILED(sample->AddBuffer(buffer.Get()));

    // ★★ 样本时间戳：**必须是基于 QPC 的绝对时间** ★★
    //
    // 这是文档的硬要求（见 FrameSource.h 里抄的那段原文），也是「相机 App 里
    // 一直没有画面」的最后一个嫌疑人：上一版这里写的是 `ptsUs * 10` ——
    // 一个**从 0 开始、按帧号量化**的相对时间。而 QPC 时基下「现在」是
    // 开机以来的 100ns 计数（量级 10^14~10^15），于是我们交出去的每一帧
    // 在管线的时钟眼里都是**十几年前**的时间戳，除了被丢掉没有第二种下场。
    //
    // 为什么用 `MFGetSystemTime()` 而不是「帧来源给的那个 pts」：官方示例就是
    // `SetSampleTime(MFGetSystemTime())`，而且它天然满足另一条要求 —— 真实设备
    // 是**按帧率**产出帧的，我们被拉得再快，盖下去的也是「这一刻」的 QPC 时间，
    // 媒体时钟因此永远跟着墙上的钟走，不会跑到前面也不会落在后面。
    //
    // `ptsUs`/`frameIndex`/`isNew` 仍然有用：它们是「这一帧的画面是什么时候的」，
    // 只进日志（画面内容按真时间推进，靠的就是它们）。
    const LONGLONG sampleTimeHns = MFGetSystemTime();
    VCM_RETURN_IF_FAILED(sample->SetSampleTime(sampleTimeHns));
    VCM_RETURN_IF_FAILED(sample->SetSampleDuration(10000000LL / (m_fps ? m_fps : kDefaultFps)));

    if (++m_sampleCount <= 3 || (m_sampleCount % 300) == 0) {
        Log("VcamSource::CreateSample #%llu：第 %llu 帧（%s，帧自身 pts=%.1f ms），"
            "sample time=%.1f ms（QPC 绝对），stride=%u %s",
            (unsigned long long)m_sampleCount, (unsigned long long)frameIndex,
            isNew ? "新帧" : "上一帧的副本", static_cast<double>(ptsUs) / 1000.0,
            static_cast<double>(sampleTimeHns) / 10000.0, stride,
            m_bufferKind == BufferKind::TwoD ? "（2D 缓冲）" : "（内存缓冲）");
    }

    if (pToken != nullptr) {
        // 让调用方能把「我要的那一帧」和「回来的这一帧」对上。
        VCM_RETURN_IF_FAILED(sample->SetUnknown(MFSampleExtension_Token, pToken));
    }

    *ppSample = sample.Detach();
    return S_OK;
}

}  // namespace vcam
