#include "SelfTest.h"

#include "Guids.h"

#include <mfapi.h>
#include <mferror.h>

// IClassFactory / STDAPICALLTYPE（DllGetClassObject 的签名里用它）。
// WIN32_LEAN_AND_MEAN 把 objbase.h 从 windows.h 里摘掉了，所以显式包含。
#include <objbase.h>

#include <cstdio>
#include <cstring>
#include <vector>

namespace vcamctl {
namespace {

/// 每一轮拉几帧。5 帧足够看出「有没有帧」和「时间戳走不走」，
/// 又不至于把一秒的日志刷满（每帧一次 RequestSample + 一次事件）。
constexpr DWORD kFramesPerRound = 5;

struct RoundResult {
    HRESULT startHr = E_FAIL;
    bool restartCall = false;  ///< 这一轮是「不 Stop 直接再 Start」
    int sourceEvents = 0;
    int newStreamEvents = 0;
    int streamStartedEvents = 0;
    int sourceStartedEvents = 0;
    int requested = 0;
    int samples = 0;
    /// 收到的帧里时间戳互不相同的个数。**这一条才是「画面在动」的证据** ——
    /// 只数「收到几帧」的话，同一帧被吐 5 遍也会全绿。
    int distinctPts = 0;
    DWORD firstSampleBytes = 0;
    /// 源**自己声明的**几何尺寸，从流描述符的媒体类型上读出来的
    /// （`MF_MT_FRAME_SIZE` / `MF_MT_DEFAULT_STRIDE`）。
    ///
    /// ★ 这里**不能写死 1280x720**。几何尺寸现在是配置项
    ///   （`%ProgramData%\CamTransmitter\vcamrc`），DLL 按它协商媒体类型 ——
    ///   写死的话用户改一次配置这个自检就会红，而红的原因和共享内存契约一点关系
    ///   都没有，只是一句过期的期望值。真正的判据是「sample 的字节数等于**它自己
    ///   声明的**那个尺寸算出来的数」，也就是「buffer 里有内容」（计划里那个经典的
    ///   坑是忘了 SetCurrentLength，帧照样到达、长度却是 0，光看「收到 5 帧」看不出来）。
    UINT32 declaredW = 0;
    UINT32 declaredH = 0;
    UINT32 declaredStride = 0;
    DWORD expectedBytes = 0;
    /// 首帧前 8 个字节，原样抄出来。
    ///
    /// 为什么非要看内容：`distinctPts` 比的是**样本时间戳**，而那个值由
    /// `VcamSource::CreateSample` 用 `MFGetSystemTime()` 盖 —— 哪怕源的画面一动不动，
    /// 时间戳照样每次都不同。所以「时间戳互不相同」证明不了「帧来源真的在给新内容」，
    /// 而 `ctprobe vcam` 要验的恰恰是后者（真帧 vs 合成彩条）。
    BYTE firstPixel[8] = {};
    bool havePixelBytes = false;
    LONGLONG firstPts = 0;
    LONGLONG lastPts = 0;
    LONGLONG minStep = 0;
    LONGLONG maxStep = 0;
    bool haveStream = false;
    std::wstring note;
};

struct EventRecord {
    MediaEventType type = MEUnknown;
    ComPtr<IMFSample> sample;
    ComPtr<IMFMediaStream> stream;
};

/// 把队列里**当前已有**的事件全取出来。
///
/// 全程 `MF_EVENT_FLAG_NO_WAIT` + 自己这一侧同步调用 `RequestSample`，
/// 所以不需要 `BeginGetEvent` 那套异步回调 —— 调用返回时事件已经在队列里了。
/// 这个自检因此比真实的管线段代码短得多，而它要验的正是那段代码的契约。
void DrainEvents(IMFMediaEventGenerator* generator, std::vector<EventRecord>* out) {
    for (;;) {
        ComPtr<IMFMediaEvent> event;
        const HRESULT hr = generator->GetEvent(MF_EVENT_FLAG_NO_WAIT, &event);
        if (FAILED(hr)) return;  // MF_E_NO_EVENTS_AVAILABLE / MF_E_SHUTDOWN 都到此为止

        EventRecord record;
        if (FAILED(event->GetType(&record.type))) continue;

        PROPVARIANT value;
        PropVariantInit(&value);
        if (SUCCEEDED(event->GetValue(&value)) && value.vt == VT_UNKNOWN && value.punkVal != nullptr) {
            if (record.type == MENewStream) value.punkVal->QueryInterface(IID_PPV_ARGS(&record.stream));
            if (record.type == MEMediaSample) value.punkVal->QueryInterface(IID_PPV_ARGS(&record.sample));
        }
        PropVariantClear(&value);
        out->push_back(record);
    }
}

/// 从流描述符的媒体类型里读出源声明的几何尺寸，并算出 NV12 一帧该有多少字节。
///
/// 拿不到（缺 `MF_MT_FRAME_SIZE`）就返回 0 —— 那本身就是个该修的 bug，
/// 由 `RoundIsGood` 判它不过，而不是让这个自检拿一个猜的值去比。
DWORD ExpectedNv12Bytes(IMFStreamDescriptor* sd, RoundResult* r) {
    ComPtr<IMFMediaTypeHandler> handler;
    if (FAILED(sd->GetMediaTypeHandler(&handler))) return 0;

    // 「当前媒体类型」不是「第一个候选」。`VcamSource::BuildStreamDescriptor` 里
    // 显式调过 SetCurrentMediaType —— 不调的话这里拿到的是「有候选但没选中」。
    ComPtr<IMFMediaType> mt;
    if (FAILED(handler->GetCurrentMediaType(&mt))) return 0;

    UINT32 w = 0, h = 0;
    if (FAILED(MFGetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, &w, &h)) || w == 0 || h == 0) return 0;

    // 源声明的确实是紧密排列（`VcamSource` 里 m_stride = m_width），但 stride 本来就
    // 在媒体类型上写着，读它比假设它可靠 —— 万一哪天为了对齐把它改了，这里不用跟着改。
    const UINT32 stride = MFGetAttributeUINT32(mt.Get(), MF_MT_DEFAULT_STRIDE, w);
    if (stride < w) return 0;

    r->declaredW = w;
    r->declaredH = h;
    r->declaredStride = stride;
    return static_cast<DWORD>(static_cast<UINT64>(stride) * h * 3 / 2);  // NV12 = 1.5 字节/像素
}

/// 一轮：CreatePresentationDescriptor → SelectStream → Start → 拉 kFramesPerRound 帧。
///
/// `stream` 是跨轮传递的：Frame Server 那边也是**同一个流对象**服务所有会话
/// （MENewStream 每轮都发，但发出来的是同一个 IMFMediaStream）。
RoundResult RunRound(IMFMediaSource* source, ComPtr<IMFMediaStream>* stream, bool restartCall) {
    RoundResult r;
    r.restartCall = restartCall;

    ComPtr<IMFPresentationDescriptor> pd;
    r.startHr = source->CreatePresentationDescriptor(&pd);
    if (FAILED(r.startHr)) {
        r.note = L"CreatePresentationDescriptor 失败";
        return r;
    }

    BOOL selected = FALSE;
    ComPtr<IMFStreamDescriptor> sd;
    if (FAILED(pd->GetStreamDescriptorByIndex(0, &selected, &sd))) {
        r.note = L"PD 里连第 0 路都没有";
        return r;
    }

    // 期望的字节数从**这个源自己声明的**媒体类型上读，见 ExpectedNv12Bytes 的注释。
    r.expectedBytes = ExpectedNv12Bytes(sd.Get(), &r);
    if (r.expectedBytes == 0) {
        r.note = L"流描述符的媒体类型上没有可用的 MF_MT_FRAME_SIZE / MF_MT_DEFAULT_STRIDE";
        return r;
    }
    // **必须选一路**：这个源的 Start 要求「至少有一路被选中」，而 Frame Server
    // 在真的 Start 之前也会先选。不选的话这里量到的是我们自己的 E_INVALIDREQUEST，
    // 而不是真实路径上的行为。
    // 注意 SelectStream 只有一个参数（选了就是选了，取消要用 DeselectStream）。
    if (FAILED(pd->SelectStream(0))) {
        r.note = L"SelectStream(0) 失败";
        return r;
    }

    // 直播源：位置传 VT_EMPTY（Frame Server 就是这么传的）。
    PROPVARIANT startPosition;
    PropVariantInit(&startPosition);
    r.startHr = source->Start(pd.Get(), nullptr, &startPosition);
    PropVariantClear(&startPosition);
    if (FAILED(r.startHr)) {
        r.note = L"Start 失败";
        return r;
    }

    std::vector<EventRecord> sourceEvents;
    DrainEvents(source, &sourceEvents);
    r.sourceEvents = static_cast<int>(sourceEvents.size());
    for (const EventRecord& e : sourceEvents) {
        if (e.type == MENewStream) {
            ++r.newStreamEvents;
            if (e.stream != nullptr) {
                *stream = e.stream;
                r.haveStream = true;
            }
        } else if (e.type == MEStreamStarted) {
            ++r.streamStartedEvents;
        } else if (e.type == MESourceStarted) {
            ++r.sourceStartedEvents;
        }
    }

    if (*stream == nullptr) {
        r.note = L"没有拿到 IMFMediaStream（MENewStream 没来）";
        return r;
    }

    // 拉帧：**按 30fps 的节奏**拉，两次之间等一帧多一点。
    //
    // ★ 这里必须等一等。源的帧号和时间戳是由真实时间推出来的
    //   （见 `SyntheticFrameSource::GetFrame` 里那段），所以连着猛拉只会拿到同一帧的
    //   若干个副本 —— 那是正确行为，但那样就验不出「时间戳在走」了。按帧率拉，
    //   才是消费端真实的样子。40ms 比一帧（33.3ms）略长，保证每次都拿到新的一帧。
    for (DWORD i = 0; i < kFramesPerRound; ++i) {
        if (i > 0) Sleep(40);
        const HRESULT hr = (*stream)->RequestSample(nullptr);
        if (FAILED(hr)) {
            r.note = L"RequestSample 失败";
            return r;
        }
        ++r.requested;
    }

    std::vector<EventRecord> streamEvents;
    DrainEvents(stream->Get(), &streamEvents);
    bool first = true;
    LONGLONG prevPts = 0;
    bool havePrevPts = false;
    for (const EventRecord& e : streamEvents) {
        // MEStreamStarted 是**流队列**上的事件（MESourceStarted 才是源的），
        // 所以它只能在这里计数 —— 在源那侧数永远是 0，看起来像个 bug。
        if (e.type == MEStreamStarted) {
            ++r.streamStartedEvents;
            continue;
        }
        if (e.type != MEMediaSample || e.sample == nullptr) continue;
        ++r.samples;

        if (first) {
            first = false;
            ComPtr<IMFMediaBuffer> buffer;
            DWORD currentLength = 0;
            if (SUCCEEDED(e.sample->GetBufferByIndex(0, &buffer)) &&
                SUCCEEDED(buffer->GetCurrentLength(&currentLength))) {
                r.firstSampleBytes = currentLength;

                BYTE* pixels = nullptr;
                if (SUCCEEDED(buffer->Lock(&pixels, nullptr, nullptr)) && pixels != nullptr) {
                    memcpy(r.firstPixel, pixels, sizeof(r.firstPixel));
                    r.havePixelBytes = true;
                    buffer->Unlock();
                }
            }
            e.sample->GetSampleTime(&r.firstPts);
        }
        LONGLONG pts = 0;
        e.sample->GetSampleTime(&pts);
        if (!havePrevPts || pts != prevPts) ++r.distinctPts;
        havePrevPts = true;
        prevPts = pts;
        if (r.samples > 1) {
            const LONGLONG step = pts - r.lastPts;
            if (r.minStep == 0 || step < r.minStep) r.minStep = step;
            if (step > r.maxStep) r.maxStep = step;
        }
        r.lastPts = pts;
    }

    if (r.samples != static_cast<int>(kFramesPerRound)) {
        r.note = L"拉到的帧数和请求数对不上";
    }
    return r;
}

void ReportRound(const RoundResult& r, int index) {
    const wchar_t* what = r.restartCall ? L"不 Stop 直接再 Start（Frame Server 的会话模式）" : L"Start";
    wprintf(L"  第 %d 轮 %ls\n", index, what);
    wprintf(L"    Start hr=0x%08lX   源事件 %d（MENewStream %d / MEStreamStarted %d / MESourceStarted %d）\n",
            (unsigned long)r.startHr, r.sourceEvents, r.newStreamEvents, r.streamStartedEvents,
            r.sourceStartedEvents);
    if (r.declaredW != 0) {
        // 报出来很有用：几何尺寸是配置项，改了配置这一段就是「配置到底生效没有」的
        // 第一个证据 —— 比在相机 App 里眯着眼比尺寸快得多。
        wprintf(L"    媒体类型声明 %ux%u stride=%u（来自 %%ProgramData%%\\CamTransmitter\\vcamrc）\n",
                r.declaredW, r.declaredH, r.declaredStride);
    }
    if (!r.note.empty()) wprintf(L"    ! %ls\n", r.note.c_str());
    wprintf(L"    请求 %d 帧 / 收到 %d 帧（其中 %d 帧时间戳互不相同）", r.requested, r.samples,
            r.distinctPts);
    if (r.samples > 0) {
        wprintf(L"，首帧 %lu 字节（NV12 应为 %lu），pts %lld → %lld", r.firstSampleBytes,
                (unsigned long)r.expectedBytes, (long long)r.firstPts, (long long)r.lastPts);
        if (r.samples > 1)
            wprintf(L"，每帧步进 %lld ~ %lld（30fps 一帧是 333333；这里等了 40ms，"
                    L"所以应当是一帧，偶尔两帧）",
                    (long long)r.minStep, (long long)r.maxStep);
    }
    // 给机器读的一行。**故意全 ASCII**：这行要被 `ctprobe vcam` 按字符串抓出来，
    // 而 vcamctl 的输出是中文 + UTF-8，混在一起匹配既脆又难查。人看上面那几行，
    // 机器看这一行。
    //
    // ★ 前面这个换行不能省。上面那几行 wprintf 是以「逗号」结尾的、没有收尾换行，
    //   所以少这一句 MARKER 会**接在「每帧步进 …」后面**，而 `ctprobe` 那边是按
    //   「整行就是 MARKER …」抓的 —— 抓不到，然后报「DLL 一帧都没抄到首字节」，
    //   把人指向读方，而读方其实是好的（踩过一次）。
    wprintf(L"\n");
    if (r.havePixelBytes) {
        wprintf(L"MARKER %02X%02X%02X%02X%02X%02X%02X%02X\n", r.firstPixel[0],
                r.firstPixel[1], r.firstPixel[2], r.firstPixel[3], r.firstPixel[4],
                r.firstPixel[5], r.firstPixel[6], r.firstPixel[7]);
    }
    wprintf(L"\n");
}

bool RoundIsGood(const RoundResult& r) {
    // distinctPts 这一条不能省：帧号和时间戳是由真实时间推出来的，
    // 「5 次请求回来 5 个同一帧的副本」是合法但**没用**的结果 ——
    // 它会印出一行漂亮的「收到 5 帧」，而画面其实是静止的。
    //
    // expectedBytes 比的是「源自己声明的尺寸」，不是某个写死的常量 —— 见
    // RoundResult::expectedBytes 的注释。
    return SUCCEEDED(r.startHr) && r.expectedBytes != 0 &&
           r.samples == static_cast<int>(kFramesPerRound) &&
           r.distinctPts >= static_cast<int>(kFramesPerRound) - 1 &&
           r.firstSampleBytes == r.expectedBytes && r.newStreamEvents == 1;
}

/// 「媒体时钟不能跑在实时前面」的检查结果。
struct ClockCheck {
    int requested = 0;
    int samples = 0;
    int duplicates = 0;
    double wallSeconds = 0.0;
    double mediaSeconds = 0.0;
    double ratio = 0.0;
};

/// ★ 复现 Frame Server 的拉法：连着猛拉，量「媒体时间 / 真实时间」。
///
/// 这是整个排查的结论，所以必须有一个能在**不注册、不提权、不经过 Frame Server**
/// 的情况下跑起来的检查把它钉住。
///
/// 实测数据：Frame Server 拉 4200 次用了 6.6 秒（≈660 次/秒），而老实现每拉一次就把
/// 时间戳加 1/30 秒 —— 6.6 秒里媒体时间跑到实时前面 140 秒，它一个「到点」的帧都
/// 等不到，于是相机 App 里永远没有画面，而日志里一个错误都没有。
///
/// 正确值 ≈ 1（拉得越快，拿到的越是同一帧的副本，所以不会超过实时）；
/// 老实现 ≈ 22（660/30）。
ClockCheck RunClockCheck(IMFMediaStream* stream) {
    constexpr DWORD kRequests = 600;

    ClockCheck c;
    c.requested = static_cast<int>(kRequests);

    const ULONGLONG startMs = GetTickCount64();
    for (DWORD i = 0; i < kRequests; ++i) {
        if (FAILED(stream->RequestSample(nullptr))) break;
    }
    const ULONGLONG endMs = GetTickCount64();
    c.wallSeconds = static_cast<double>(endMs - startMs) / 1000.0;

    std::vector<EventRecord> events;
    DrainEvents(stream, &events);

    LONGLONG firstPts = 0;
    LONGLONG lastPts = 0;
    bool haveFirst = false;
    for (const EventRecord& e : events) {
        if (e.type != MEMediaSample || e.sample == nullptr) continue;
        LONGLONG pts = 0;
        if (FAILED(e.sample->GetSampleTime(&pts))) continue;
        if (!haveFirst) {
            firstPts = pts;
            haveFirst = true;
        } else if (pts == lastPts) {
            ++c.duplicates;
        }
        lastPts = pts;
        ++c.samples;
    }

    if (haveFirst) c.mediaSeconds = static_cast<double>(lastPts - firstPts) / 10000000.0;
    c.ratio = c.wallSeconds > 0.0 ? c.mediaSeconds / c.wallSeconds : 0.0;
    return c;
}

/// 默认用 vcamctl 旁边那个 DLL —— 两个工程的 OutDir 是同一个目录。
std::wstring DefaultDllPath() {
    wchar_t self[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, self, MAX_PATH) == 0) return std::wstring();
    std::wstring path(self);
    const size_t slash = path.find_last_of(L'\\');
    if (slash == std::wstring::npos) return std::wstring();
    return path.substr(0, slash) + L"\\CamTransmitterVcamSource.dll";
}

}  // namespace

HRESULT RunSelfTest(const std::wstring& dllPathIn) {
    const std::wstring dllPath = dllPathIn.empty() ? DefaultDllPath() : dllPathIn;
    if (dllPath.empty()) {
        fwprintf(stderr, L"× 拿不到自己的路径，用 --dll 显式指定\n");
        return E_FAIL;
    }

    wprintf(L"自检：把 DLL 当媒体源直接驱动一遍（不注册、不提权、不经过 Frame Server）\n");
    wprintf(L"  DLL: %ls\n\n", dllPath.c_str());

    if (GetFileAttributesW(dllPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        fwprintf(stderr, L"× 找不到 %ls\n  先构建：build-native.cmd Release\n", dllPath.c_str());
        return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    }

    const HMODULE module = LoadLibraryW(dllPath.c_str());
    if (module == nullptr) {
        fwprintf(stderr, L"× LoadLibrary 失败（GetLastError=%lu）\n", GetLastError());
        return HRESULT_FROM_WIN32(GetLastError());
    }

    // ★ 直接调 DllGetClassObject，而不是 CoCreateInstance。
    //   CoCreateInstance 要先在注册表里找到 CLSID —— 那正是我们要避开的东西：
    //   这条自检必须在**没注册、没提权**的情况下也能跑，否则它就只能用来验
    //   「已经装好了的那一份」，而装一次要一次 UAC。
    using DllGetClassObjectFn = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, void**);
    const auto getClassObject =
        reinterpret_cast<DllGetClassObjectFn>(GetProcAddress(module, "DllGetClassObject"));
    if (getClassObject == nullptr) {
        fwprintf(stderr, L"× DLL 里没有 DllGetClassObject 导出（.def 里那个 EXPORTS 是不是丢了）\n");
        FreeLibrary(module);
        return E_FAIL;
    }

    HRESULT finalHr = E_FAIL;
    {
        ComPtr<IClassFactory> factory;
        HRESULT hr = getClassObject(CLSID_CamTransmitterVcamSource, IID_PPV_ARGS(&factory));
        if (FAILED(hr) || factory == nullptr) {
            fwprintf(stderr, L"× DllGetClassObject 失败 hr=0x%08lX\n", (unsigned long)hr);
            FreeLibrary(module);
            return hr;
        }
        wprintf(L"  1) DllGetClassObject ok\n");

        ComPtr<IMFMediaSource> source;
        // 第二个参数传 nullptr：Frame Server 也是这么调的（不是聚合）。
        hr = factory->CreateInstance(nullptr, IID_PPV_ARGS(&source));
        if (FAILED(hr) || source == nullptr) {
            fwprintf(stderr, L"× CreateInstance(IMFMediaSource) 失败 hr=0x%08lX\n", (unsigned long)hr);
            FreeLibrary(module);
            return hr;
        }
        wprintf(L"  2) CreateInstance(IID_IMFMediaSource) ok\n\n");

        ComPtr<IMFMediaStream> stream;
        const RoundResult first = RunRound(source.Get(), &stream, /*restartCall=*/false);
        const RoundResult second = RunRound(source.Get(), &stream, /*restartCall=*/true);

        // 第三轮走另一条路：Stop 之后再 Start。这条路原来就通，
        // 但它是「第 2 轮改坏了」的对照 —— 两轮都过才说明改的是重复 Start，没伤到正常路径。
        const HRESULT stopHr = source->Stop();
        const RoundResult third = RunRound(source.Get(), &stream, /*restartCall=*/false);

        ReportRound(first, 1);
        ReportRound(second, 2);
        wprintf(L"  轮间 Stop hr=0x%08lX\n", (unsigned long)stopHr);
        ReportRound(third, 3);

        // 时钟检查放在最后：它把这一路上攒的帧全拉干，前面几轮的账已经结完了。
        const ClockCheck clock = RunClockCheck(stream.Get());
        wprintf(L"\n");
        wprintf(L"  时钟检查：按 Frame Server 的拉法猛拉 %d 次\n", clock.requested);
        wprintf(L"    用时 %.2f 秒，媒体时间走过 %.2f 秒 —— 媒体/实时 = %.2f（应当 ≈ 1，上限 1.2）\n",
                clock.wallSeconds, clock.mediaSeconds, clock.ratio);
        wprintf(L"    其中 %d 次拿到的是同一帧的副本（拉得比帧率快的时候这是对的）\n",
                clock.duplicates);
        const bool clockOk = clock.ratio <= 1.2 && clock.ratio >= 0.5;
        if (clockOk) {
            wprintf(L"    √ 媒体时钟跟着真实时间走 —— 这就是 Frame Server 一秒拉 660 次时\n");
            wprintf(L"      它还能拿到帧的原因。\n");
        } else if (clock.ratio > 1.2) {
            wprintf(L"    × 媒体时钟跑在实时前面 %.1f 倍。Frame Server 会**一帧都拿不到**，\n",
                    clock.ratio);
            wprintf(L"      而日志里不会有一个错误（Start 成功、hr 全 0、看门狗 2ms 就完）。\n");
            wprintf(L"      回去看 SyntheticFrameSource::GetFrame 里那段注释。\n");
        } else {
            wprintf(L"    × 媒体时间几乎没走（%.2f 秒）—— 帧号没有跟着真实时间推进。\n",
                    clock.mediaSeconds);
        }

        const bool ok = RoundIsGood(first) && RoundIsGood(second) && RoundIsGood(third) && clockOk;
        finalHr = ok ? S_OK : E_FAIL;

        wprintf(L"\n");
        if (ok) {
            wprintf(L"√ 自检通过：三轮都拉到了 %lu 字节的 NV12 帧（%ux%u stride=%u）、\n",
                    (unsigned long)first.expectedBytes, first.declaredW, first.declaredH,
                    first.declaredStride);
            wprintf(L"  时间戳在走，媒体时钟也没超前。\n");
            wprintf(L"  这意味着「源这一侧的契约」是成立的 —— 真机上再出问题，方向在 Frame Server 那侧。\n");
        } else {
            // ★ 先点名**哪几轮**没过。
            //
            // 原先这里只判「第 2 轮」，三轮全挂的时候照样只报第 2 轮 —— 于是排查方向被
            // 硬拽到「不 Stop 直接再 Start」那条路上，而真正的原因在别处。这不是假设：
            // 几何尺寸改成配置之后，三轮都因为「字节数和声明的尺寸不符」而挂，
            // 而输出只说了第 2 轮。
            const bool ok1 = RoundIsGood(first);
            const bool ok2 = RoundIsGood(second);
            const bool ok3 = RoundIsGood(third);

            wprintf(L"× 没过的轮次：%ls%ls%ls\n", ok1 ? L"" : L"1 ", ok2 ? L"" : L"2 ",
                    ok3 ? L"" : L"3 ");

            if (!ok2 && (ok1 || ok3)) {
                // 只有第 2 轮挂、旁边有一轮好的：这才是那个会话模式的形状。
                wprintf(L"  第 2 轮 = 不 Stop 直接再 Start（Frame Server 的会话模式）。这就是原来\n");
                wprintf(L"  那个 bug 的形状：第二个会话拿不到帧，真实 App 里的表现是「画面是黑的」\n");
                wprintf(L"  或者「切换摄像头失败」，而错误号会指向完全无关的地方。\n");
            } else if (!ok1 && !ok2 && !ok3) {
                // 三轮全挂 = 和会话模式无关，是每一轮都拿不到合格的帧。
                wprintf(L"  三轮全没过 —— **不是**某个会话模式的问题，是每一轮都拿不到合格的帧。\n");
                wprintf(L"  对着上面每轮那句「首帧 N 字节（NV12 应为 M）」看：\n");
                wprintf(L"    N == 0         → sample 是空的（忘了 SetCurrentLength 那一类）\n");
                wprintf(L"    N != M         → 媒体类型声明的尺寸和实际缓冲不符。几何尺寸来自\n");
                wprintf(L"                     %%ProgramData%%\\CamTransmitter\\vcamrc，\n");
                wprintf(L"                     用 `vcamctl geometry` 看当前生效值。\n");
                wprintf(L"    根本没打印那行 → 流描述符上就缺 MF_MT_FRAME_SIZE / MF_MT_DEFAULT_STRIDE。\n");
            } else if (!clockOk) {
                wprintf(L"× 帧能拿到，但时钟不对 —— 见上面的时钟检查，那是「相机 App 里永远\n");
                wprintf(L"  没有画面」最后一块拼图。\n");
            } else {
                wprintf(L"× 自检没过，看上面是哪一轮。\n");
            }
        }

        source->Shutdown();
        source.Reset();
        stream.Reset();
        factory.Reset();
    }

    FreeLibrary(module);
    return finalHr;
}

}  // namespace vcamctl
