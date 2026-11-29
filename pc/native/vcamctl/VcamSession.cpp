#include "VcamSession.h"

#include "Guids.h"
#include "Registration.h"

#include <mfvirtualcamera.h>

// 设备接口属性的查询（`CM_Get_Device_Interface_PropertyW`）。
//
// 这一整套东西存在的理由只有一个：**Frame Server 有没有把我们当成一个
// 「由自定义媒体源支撑的虚拟摄像头」**。它认不认，就写在设备接口的这些属性上。
// 而 `HKLM\...\DeviceClasses\...\Properties` 那个键普通权限**读不了**
// （PowerShell 直接 SecurityException），所以只能走 CM 这套 API。
#include <cfgmgr32.h>
#include <devpkey.h>

#include <cstdio>
#include <cstring>
#include <new>
#include <vector>

namespace vcamctl {

namespace {

/// 停止信号用的命名事件。
///
/// 用 `Local\` 而不是 `Global\`：创建 Global 命名对象需要 SeCreateGlobalPrivilege，
/// 默认只有管理员和服务账号有，而 `start` 是允许不提权跑的。代价是**跨会话无效** ——
/// 在会话 A 里 start、在会话 B 里 stop 走不通。同一台机器同一个人用，这个代价可以接受，
/// 而且请求停止失败时 `RequestStop` 会明确说出来，不会假装成功。
const wchar_t kStopEventName[] = L"Local\\CamTransmitter.Vcam.StopRequested";

HANDLE g_stopEvent = nullptr;
volatile LONG g_stopFromCtrlC = 0;

BOOL WINAPI CtrlHandler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        InterlockedExchange(&g_stopFromCtrlC, 1);
        if (g_stopEvent != nullptr) SetEvent(g_stopEvent);
        // 返回 TRUE = 「我处理了，别结束进程」。不这样的话默认动作会在我们来得及
        // Stop/Shutdown 之前就把进程干掉 —— 对 Session 生命周期来说结果一样，
        // 但日志里就少了「是正常停止」这句话，而排查时那句话很有用。
        return TRUE;
    }
    return FALSE;
}

// ---------------------------------------------------------------------------
// 诊断：设备接口属性
// ---------------------------------------------------------------------------

/// 「和虚拟摄像头有关」的三个属性键。
///
/// **故意不用头文件里的 `DEFINE_DEVPROPKEY` 宏**：那套宏要有一个 TU 负责
/// 实例化（`INITGUID` 那一套），少一个就是 `LNK2001`，而这里只是要三个常量。
/// 值就写在 `mfvirtualcamera.h:81-85`，照抄成字面量反而没有不确定性。
const DEVPROPKEY kPkeyIsVirtualCamera = {
    {0x6EDC630D, 0xC2E3, 0x43B7, {0xB2, 0xD1, 0x20, 0x52, 0x5A, 0x1A, 0xF1, 0x20}}, 3};
const DEVPROPKEY kPkeyIsEffectAvailable = {
    {0x6EDC630D, 0xC2E3, 0x43B7, {0xB2, 0xD1, 0x20, 0x52, 0x5A, 0x1A, 0xF1, 0x20}}, 4};
const DEVPROPKEY kPkeyAssociatedCameras = {
    {0x6EDC630D, 0xC2E3, 0x43B7, {0xB2, 0xD1, 0x20, 0x52, 0x5A, 0x1A, 0xF1, 0x20}}, 5};

/// 把一段 DEVPROP 的值渲染成人看得懂的文本。
std::wstring RenderDevProp(DEVPROPTYPE type, const BYTE* data, ULONG size) {
    switch (type) {
        case DEVPROP_TYPE_BOOLEAN:
            return (size >= 1 && data[0] != 0) ? L"TRUE" : L"FALSE";
        case DEVPROP_TYPE_STRING:
            return size >= sizeof(wchar_t) ? std::wstring(reinterpret_cast<const wchar_t*>(data))
                                          : L"(空)";
        case DEVPROP_TYPE_UINT32: {
            UINT32 v = 0;
            if (size >= sizeof(v)) memcpy(&v, data, sizeof(v));
            wchar_t buf[32] = {};
            swprintf_s(buf, L"%u", v);
            return buf;
        }
        case DEVPROP_TYPE_GUID: {
            if (size < sizeof(GUID)) return L"(GUID 长度不对)";
            wchar_t buf[64] = {};
            StringFromGUID2(*reinterpret_cast<const GUID*>(data), buf, ARRAYSIZE(buf));
            return buf;
        }
        case DEVPROP_TYPE_STRING_LIST: {
            // 多字符串：单个 \0 分隔，双 \0 结束。
            std::wstring out;
            const wchar_t* p = reinterpret_cast<const wchar_t*>(data);
            const wchar_t* end = p + size / sizeof(wchar_t);
            while (p < end && *p != L'\0') {
                if (!out.empty()) out += L" | ";
                out += p;
                p += wcslen(p) + 1;
            }
            return out.empty() ? L"(空列表)" : out;
        }
        default:
            break;
    }
    wchar_t buf[64] = {};
    swprintf_s(buf, L"<type=0x%08lX，%lu 字节>", (unsigned long)type, (unsigned long)size);
    return buf;
}

/// 读一个设备接口属性，并且**把「没有这个属性」和「读失败」分开报**。
///
/// 这两件事的意义完全不同：前者是一个结论（系统没给它挂这个属性），
/// 后者只是「我没读到，结论作废」。混在一起说，后面每一次判断都站在沙子上。
void QueryOneInterfaceProperty(const std::wstring& symlink, const DEVPROPKEY& key,
                               const wchar_t* label) {
    DEVPROPTYPE type = 0;
    ULONG size = 0;
    CONFIGRET cr =
        CM_Get_Device_Interface_PropertyW(symlink.c_str(), &key, &type, nullptr, &size, 0);
    if (cr == CR_NO_SUCH_VALUE) {
        wprintf(L"      %-32ls = （没有这个属性）\n", label);
        return;
    }
    if (cr != CR_BUFFER_SMALL) {
        wprintf(L"      %-32ls = 读失败 CR=%lu\n", label, (unsigned long)cr);
        return;
    }

    // 多留一点：STRING_LIST 的结束符也是数据，按 size 精确分配容易踩到边界。
    std::vector<BYTE> buf(size + sizeof(wchar_t) * 2);
    cr = CM_Get_Device_Interface_PropertyW(symlink.c_str(), &key, &type, buf.data(), &size, 0);
    if (cr != CR_SUCCESS) {
        wprintf(L"      %-32ls = 读失败 CR=%lu\n", label, (unsigned long)cr);
        return;
    }
    wprintf(L"      %-32ls = %ls\n", label, RenderDevProp(type, buf.data(), size).c_str());
}

/// 一个设备接口上、和虚拟摄像头相关的属性全问一遍。
void DumpOneInterface(const std::wstring& symlink) {
    wprintf(L"    %ls\n", symlink.c_str());
    QueryOneInterfaceProperty(symlink, kPkeyIsVirtualCamera, L"IsVirtualCamera");
    QueryOneInterfaceProperty(symlink, kPkeyIsEffectAvailable, L"IsWindowsCameraEffectAvailable");
    QueryOneInterfaceProperty(symlink, kPkeyAssociatedCameras, L"VirtualCameraAssociatedCameras");
    // 这里原本还问了一次 `DEVPKEY_DeviceInterface_FriendlyName`，删掉的理由是
    // 它**链接不过**：那个符号也是 DEFINE_DEVPROPKEY 出来的，需要一个 TU 负责
    // 实例化（`LNK2001`），和上面三个键一样的问题。重新按字面量写它的值当然是
    // 可以的，但那要凭记忆填 pid —— 填错就是「把另一个属性当成 FriendlyName
    // 打出来」，比不打更坏。接口自己那串 symbolic link 已经足以分辨谁是谁。
}

/// 把系统里**所有**摄像头接口的这批属性打出来 —— 这是对照组。
///
/// 只看我们自己那一份没法判断「缺了什么」：得把 Iriun 这种能用的摄像头摆在
/// 旁边比，才知道哪些属性是「大家都有的」（缺了就有问题）、哪些是
/// 「只有真正的 MF 虚拟摄像头才有的」。
void DumpAllCameraInterfaces() {
    ULONG chars = 0;
    CONFIGRET cr = CM_Get_Device_Interface_List_SizeW(
        &chars, const_cast<GUID*>(&CATEGORY_VideoCamera), nullptr,
        CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS) {
        wprintf(L"  × 量摄像头接口列表长度失败 CR=%lu\n", (unsigned long)cr);
        return;
    }

    std::vector<wchar_t> buf(chars + 2);
    cr = CM_Get_Device_Interface_ListW(const_cast<GUID*>(&CATEGORY_VideoCamera), nullptr, buf.data(),
                                       (ULONG)buf.size(), CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS) {
        wprintf(L"  × 枚举摄像头接口失败 CR=%lu\n", (unsigned long)cr);
        return;
    }

    for (const wchar_t* p = buf.data(); *p != L'\0'; p += wcslen(p) + 1) {
        DumpOneInterface(p);
    }
}

// ---------------------------------------------------------------------------
// 诊断：IMFVirtualCamera 自己的属性仓库
// ---------------------------------------------------------------------------

/// `IMFVirtualCamera` 继承自 `IMFAttributes`，所以它自己的属性可以整份枚举。
///
/// **Start 之后这里会多出系统给的 symbolic link** —— 那是「这次注册到底登记了
/// 什么」最权威的答案：它就是设备接口的全名，比在注册表里按 hash 翻直接得多。
void DumpCameraAttributes(IMFVirtualCamera* camera, const wchar_t* when) {
    UINT32 count = 0;
    if (FAILED(camera->GetCount(&count))) {
        wprintf(L"  × 读不到属性个数\n");
        return;
    }
    wprintf(L"  %ls：IMFVirtualCamera 上有 %u 个属性\n", when, count);

    for (UINT32 i = 0; i < count; ++i) {
        GUID key = GUID_NULL;
        PROPVARIANT var;
        PropVariantInit(&var);
        if (SUCCEEDED(camera->GetItemByIndex(i, &key, &var))) {
            wchar_t keyText[64] = {};
            StringFromGUID2(key, keyText, ARRAYSIZE(keyText));

            // 值只渲染几个常见类型，其它一律把 vt 打出来。
            // 猜错类型比不打印更坏 —— 那会给出一个看起来像结论的错数。
            std::wstring value;
            if (var.vt == VT_LPWSTR) {
                value = var.pwszVal;
            } else if (var.vt == VT_UI4) {
                wchar_t b[32] = {};
                swprintf_s(b, L"%lu", (unsigned long)var.ulVal);
                value = b;
            } else {
                wchar_t b[32] = {};
                swprintf_s(b, L"<vt=%u>", var.vt);
                value = b;
            }
            wprintf(L"      %ls = %ls\n", keyText, value.c_str());
        }
        PropVariantClear(&var);
    }
}

/// 从 Start 之后的属性里取本次注册的 symbolic link；没有就返回空串。
std::wstring CameraSymbolicLink(IMFVirtualCamera* camera) {
    wchar_t* s = nullptr;
    UINT32 len = 0;
    if (SUCCEEDED(camera->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
                                             &s, &len)) &&
        s != nullptr) {
        std::wstring out(s);
        CoTaskMemFree(s);
        return out;
    }
    return std::wstring();
}

// ---------------------------------------------------------------------------
// Start 的回调：Frame Server 什么时候碰过我们的摄像头
// ---------------------------------------------------------------------------

struct VcamEventName {
    const GUID* guid;
    const char* name;
};

const VcamEventName kEventNames[] = {
    {&MF_FRAMESERVER_VCAMEVENT_EXTENDED_SOURCE_INITIALIZE, "SOURCE_INITIALIZE"},
    {&MF_FRAMESERVER_VCAMEVENT_EXTENDED_SOURCE_START, "SOURCE_START"},
    {&MF_FRAMESERVER_VCAMEVENT_EXTENDED_SOURCE_STOP, "SOURCE_STOP"},
    {&MF_FRAMESERVER_VCAMEVENT_EXTENDED_SOURCE_UNINITIALIZE, "SOURCE_UNINITIALIZE"},
    {&MF_FRAMESERVER_VCAMEVENT_EXTENDED_PIPELINE_SHUTDOWN, "PIPELINE_SHUTDOWN"},
    {&MF_FRAMESERVER_VCAMEVENT_EXTENDED_CUSTOM_EVENT, "CUSTOM_EVENT"},
};

const char* EventName(const GUID& guid) {
    for (const VcamEventName& e : kEventNames) {
        if (IsEqualGUID(*e.guid, guid)) return e.name;
    }
    return nullptr;
}

/// `Start` 的回调。**这是整条链路上唯一能区分两件事的东西：**
///
///   - 「Frame Server 从来没想过要初始化我们的源」
///   - 「它试了，但失败了」
///
/// 这两种情况在相机 App 里的表现**一模一样**（都是
/// `0xA00F4241 CameraSwitchFailed (0x80070057)`），DLL 那边的日志也分不开
/// —— 源没被创建时它当然一行都不多。而 `MF_FRAMESERVER_VCAMEVENT_EXTENDED_SOURCE_INITIALIZE`
/// 的语义就是「有应用把你的自定义媒体源初始化了」，所以它响不响，
/// 就是那个答案。
///
/// 事件的取法：文档只说「回调会带一个 IMFMediaEvent」，没说从哪儿拿，
/// 所以这里从 `IMFAsyncResult::GetObject` 上取。**取不到就直接说取不到**
/// （并把 result 自己的状态打出来），不假装拿到了一个空事件。
class VcamEventCallback final : public IMFAsyncCallback {
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (ppv == nullptr) return E_POINTER;
        *ppv = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFAsyncCallback)) {
            *ppv = static_cast<IMFAsyncCallback*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override { return (ULONG)InterlockedIncrement(&m_ref); }

    STDMETHODIMP_(ULONG) Release() override {
        const LONG n = InterlockedDecrement(&m_ref);
        if (n == 0) delete this;
        return (ULONG)n;
    }

    STDMETHODIMP GetParameters(DWORD* flags, DWORD* queue) override {
        if (flags == nullptr || queue == nullptr) return E_POINTER;
        *flags = 0;
        // 多线程队列：我们这个进程是 MTA（Main.cpp 里 CoInitializeEx 用的
        // COINIT_MULTITHREADED），没有消息泵可转，走 MF 的 worker 线程最省事。
        *queue = MFASYNC_CALLBACK_QUEUE_MULTITHREADED;
        return S_OK;
    }

    STDMETHODIMP Invoke(IMFAsyncResult* result) override {
        if (result == nullptr) return E_POINTER;

        ComPtr<IUnknown> obj;
        const HRESULT hrObj = result->GetObject(&obj);
        ComPtr<IMFMediaEvent> ev;
        if (SUCCEEDED(hrObj) && obj != nullptr) obj.As(&ev);

        if (ev == nullptr) {
            wprintf(L"[回调] 事件到了，但拿不到 IMFMediaEvent"
                    L"（GetObject hr=0x%08lX，result status=0x%08lX）\n",
                    (unsigned long)hrObj, (unsigned long)result->GetStatus());
            return S_OK;
        }

        MediaEventType type = MEUnknown;
        ev->GetType(&type);
        HRESULT hrEvent = S_OK;
        ev->GetStatus(&hrEvent);

        if (type == MEExtendedType) {
            GUID ext = GUID_NULL;
            ev->GetExtendedType(&ext);
            const char* name = EventName(ext);
            if (name != nullptr) {
                wprintf(L"[回调] ★ Frame Server 事件：%hs   hr=0x%08lX\n", name,
                        (unsigned long)hrEvent);
            } else {
                wchar_t text[64] = {};
                StringFromGUID2(ext, text, ARRAYSIZE(text));
                wprintf(L"[回调] ★ Frame Server 事件：不认识的扩展类型 %ls   hr=0x%08lX\n", text,
                        (unsigned long)hrEvent);
            }
        } else {
            wprintf(L"[回调] Frame Server 事件：type=%d（不是 MEExtendedType）hr=0x%08lX\n",
                    (int)type, (unsigned long)hrEvent);
        }
        return S_OK;
    }

private:
    LONG m_ref = 1;
};

const wchar_t* LifetimeName(MFVirtualCameraLifetime l) {
    return l == MFVirtualCameraLifetime_System ? L"system（跨重启持久化）" : L"session（进程退出即消失）";
}

}  // namespace

HRESULT RunSession(const std::wstring& friendlyName, Lifetime lifetime, Access access,
                   const StartProbe& probe) {
    // ★ 这一整条路（`vcamctl start` / `stop` / `session`）**只对 MF 有意义**：
    //   它跑的都是 `IMFVirtualCamera` 那一套，而 DirectShow 的滤镜没有宿主进程
    //   —— 「启动」对它不是一个动作（装了就在，要它消失就卸载）。
    //   所以后端是**写死**的 Mf，不是从命令行传进来的。`Main.cpp` 那边在进这个函数
    //   之前就会把 `--backend dshow` 拦下来并说明原因。
    constexpr VcamBackend kSessionBackend = VcamBackend::Mf;

    // 先把「注册了吗」问清楚，再谈别的。
    //
    // 顺序是有意的：**没注册**和**注册了但别的地方坏了**在系统看来一模一样
    // （都是「摄像头就是不出现」）。在这里把它们分开，能省掉一整轮猜测
    // （计划里风险 3）。注意这个检查只读 HKLM，不需要提权。
    std::wstring registeredPath;
    const HRESULT hrReg = ReadRegisteredDllPath(kSessionBackend, &registeredPath);
    if (FAILED(hrReg)) {
        fwprintf(stderr,
                 L"× 这个 CLSID 还没注册：HKLM\\SOFTWARE\\Classes\\CLSID\\%ls 读不到\n"
                 L"  先跑（要提权）：\n"
                 L"      vcamctl register\n",
                 ClsidString(kSessionBackend).c_str());
        return hrReg;
    }
    if (GetFileAttributesW(registeredPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        fwprintf(stderr,
                 L"× 注册表指向的 DLL 不存在：%ls\n"
                 L"  重新装一遍（要提权）：vcamctl register\n",
                 registeredPath.c_str());
        return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    }
    wprintf(L"  已注册 -> %ls\n", registeredPath.c_str());

    // 这个机器到底支不支持软件摄像头源。Windows 11 22000+ 支持；
    // 不支持的话后面 MFCreateVirtualCamera 会以一个很含糊的 HRESULT 失败。
    BOOL supported = FALSE;
    if (SUCCEEDED(MFIsVirtualCameraTypeSupported(MFVirtualCameraType_SoftwareCameraSource,
                                                 &supported)) &&
        !supported) {
        fwprintf(stderr, L"× 系统不支持 MFVirtualCameraType_SoftwareCameraSource\n");
        return E_NOTIMPL;
    }

    const MFVirtualCameraLifetime mfLifetime = lifetime == Lifetime::System
                                                   ? MFVirtualCameraLifetime_System
                                                   : MFVirtualCameraLifetime_Session;
    const MFVirtualCameraAccess mfAccess =
        access == Access::AllUsers ? MFVirtualCameraAccess_AllUsers : MFVirtualCameraAccess_CurrentUser;

    // ★ sourceId 是**媒体源 CLSID 的字符串形式**，不是友好名，也不是设备实例 id。
    //   Frame Server 拿它去 CoCreateInstance —— 也就是我们那个 DllGetClassObject。
    const std::wstring sourceId = ClsidString(kSessionBackend);

    wprintf(L"  创建虚拟摄像头 \"%ls\"\n", friendlyName.c_str());
    wprintf(L"    sourceId   = %ls\n", sourceId.c_str());
    wprintf(L"    lifetime   = %ls\n", LifetimeName(mfLifetime));
    wprintf(L"    access     = %ls\n",
            mfAccess == MFVirtualCameraAccess_AllUsers ? L"all users" : L"current user");

    ComPtr<IMFVirtualCamera> camera;
    HRESULT hr = MFCreateVirtualCamera(MFVirtualCameraType_SoftwareCameraSource, mfLifetime, mfAccess,
                                       friendlyName.c_str(), sourceId.c_str(),
                                       &CATEGORY_VideoCamera, 1, &camera);
    if (FAILED(hr)) {
        fwprintf(stderr, L"× MFCreateVirtualCamera 失败 hr=0x%08lX\n", (unsigned long)hr);
        return hr;
    }

    // ---- 实验开关：Start 之前能加的东西 ----
    //
    // 顺序不可换：这两个写的都是**设备接口**上的东西，而设备接口是 Start
    // 那一刻由 CameraMonitor 建出来的。Start 之后再加就是给一个已经建好的
    // 接口补属性 —— 那是另一件事，而且大概率静默不生效。
    if (probe.markIsVirtualCamera) {
        const BOOLEAN yes = TRUE;
        const HRESULT hrAdd = camera->AddProperty(&kPkeyIsVirtualCamera, DEVPROP_TYPE_BOOLEAN,
                                                  reinterpret_cast<const BYTE*>(&yes), sizeof(yes));
        wprintf(L"  [实验] AddProperty(IsVirtualCamera=TRUE) -> 0x%08lX\n", (unsigned long)hrAdd);
    }
    if (probe.addDeviceSourceInfo) {
        const HRESULT hrInfo = camera->AddDeviceSourceInfo(L"CamTransmitter");
        wprintf(L"  [实验] AddDeviceSourceInfo -> 0x%08lX\n", (unsigned long)hrInfo);
    }
    DumpCameraAttributes(camera.Get(), L"Start 之前");
    if (probe.dumpInterfaceProperties) {
        wprintf(L"\n---- 注册之前，系统里已有的摄像头接口 ----\n");
        DumpAllCameraInterfaces();
    }

    // ---- Start ----
    //
    // 回调不是可选的装饰：`MF_FRAMESERVER_VCAMEVENT_EXTENDED_SOURCE_INITIALIZE`
    // 是唯一能证明「Frame Server 想过要初始化我们的源」的信号。传 nullptr
    // 就永远收不到它 —— 而「它没试过」和「它试了但失败」正是这一轮要分开的
    // 两件事（在相机 App 里它们长得一模一样）。
    ComPtr<VcamEventCallback> callback;
    if (probe.listenEvents) {
        callback.Attach(new (std::nothrow) VcamEventCallback());
        VCM_RETURN_HR_IF_NULL(callback.Get(), E_OUTOFMEMORY);
    }

    hr = camera->Start(callback.Get());
    if (FAILED(hr)) {
        fwprintf(stderr, L"× IMFVirtualCamera::Start 失败 hr=0x%08lX\n", (unsigned long)hr);
        camera->Shutdown();
        return hr;
    }

    // ---- Start 之后：这次注册到底登记了什么 ----
    const std::wstring symlink = CameraSymbolicLink(camera.Get());
    if (symlink.empty()) {
        wprintf(L"\n! Start 返回成功，但属性里没有 symbolic link ——"
                L" 拿不到「这次注册出来的接口是哪一个」，属性对照也就无从谈起\n");
    } else {
        wprintf(L"\n---- 本次注册出来的设备接口 ----\n");
        DumpOneInterface(symlink);
    }
    if (probe.dumpInterfaceProperties) {
        wprintf(L"\n---- 所有摄像头接口的属性（对照组：能用的摄像头长什么样）----\n");
        DumpAllCameraInterfaces();
    }
    DumpCameraAttributes(camera.Get(), L"Start 之后");

    // 握着一个媒体源引用，看它会不会改变什么。
    // 假设是「Frame Server 需要一个活着的源对象」；如果成立，相机 App 里会出现
    // 画面 —— 但**必须同时看 DLL 日志里有没有多出被调用的痕迹**，
    // 只看画面分不清「源真的被用了」还是「App 显示了缓存」。
    ComPtr<IMFMediaSource> heldSource;
    if (probe.holdMediaSource) {
        const HRESULT hrGet = camera->GetMediaSource(&heldSource);
        wprintf(L"  [实验] GetMediaSource -> 0x%08lX，源=%s\n", (unsigned long)hrGet,
                heldSource != nullptr ? L"有" : L"没有");
    }

    wprintf(L"\n");
    wprintf(L"√ 摄像头已上线，现在去「相机」App 或 Teams 的摄像头列表里选它：\n");
    wprintf(L"    %ls\n", friendlyName.c_str());
    wprintf(L"\n");
    wprintf(L"  画面取决于有没有写方在喂：PC 客户端在跑、手机在推流时是手机画面；\n");
    wprintf(L"  没有写方时退回合成彩条 + 一条走动的白条（兜底，不是错误）。\n");
    wprintf(L"  日志：%ls\\vcam.log\n", LogDir().c_str());
    wprintf(L"\n");
    wprintf(L"  按 Ctrl+C 停止（或另开一个窗口跑 vcamctl stop）。\n\n");

    // ---- 等停止信号 ----
    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, kStopEventName);
    if (g_stopEvent == nullptr) {
        fwprintf(stderr, L"× 建停止事件失败 GetLastError=%lu（vcamctl stop 就用不了了）\n",
                 GetLastError());
    }
    SetConsoleCtrlHandler(CtrlHandler, TRUE);

    // 事件建好之后**必须再查一次**有没有人已经信号过了 —— 否则存在这个竞态：
    // 用户看到提示之前别人就敲了 stop，信号落在「事件还不存在」的时候，
    // 然后我们就永远等下去了。
    if (g_stopEvent != nullptr && WaitForSingleObject(g_stopEvent, 0) == WAIT_OBJECT_0) {
        wprintf(L"（启动前就收到了停止信号，直接退出）\n");
    } else if (g_stopEvent != nullptr) {
        WaitForSingleObject(g_stopEvent, INFINITE);
    } else {
        // 事件建不起来也不能就这么把摄像头扔了 —— 至少还能用 Ctrl+C。
        wprintf(L"（停止事件不可用，只能靠 Ctrl+C）\n");
        while (InterlockedCompareExchange(&g_stopFromCtrlC, 0, 0) == 0) {
            Sleep(200);
        }
    }

    // ---- 收摊 ----
    wprintf(L"\n正在停止…\n");
    camera->Stop();
    camera->Shutdown();
    camera.Reset();

    if (g_stopEvent != nullptr) {
        SetConsoleCtrlHandler(CtrlHandler, FALSE);
        CloseHandle(g_stopEvent);
        g_stopEvent = nullptr;
    }

    wprintf(L"√ 已停止。Session 生命周期的摄像头随进程消失，`vcamctl list` 里应该已经没有了。\n");
    return S_OK;
}

HRESULT RequestStop() {
    // 不 CreateEvent —— `stop` 不该有副作用。OpenEvent 打不开就说明没人在等，
    // 而那是**信息**，不是错误：调用方需要知道「我说了，但没人听」。
    HANDLE h = OpenEventW(EVENT_MODIFY_STATE, FALSE, kStopEventName);
    if (h == nullptr) {
        const DWORD err = GetLastError();
        fwprintf(stderr,
                 L"× 没有找到在等停止信号的 start（%ls，GetLastError=%lu）\n"
                 L"  可能是：没在跑 / 跑在另一个登录会话里（停止事件是 Local 名字空间的）/\n"
                 L"  那个窗口被直接关了。\n",
                 kStopEventName, err);
        return S_FALSE;
    }

    SetEvent(h);
    CloseHandle(h);
    wprintf(L"√ 停止信号已发出。切回 start 那个窗口，它应该正在退出。\n");
    return S_OK;
}

HRESULT ListCameras() {
    ComPtr<IMFAttributes> attrs;
    HRESULT hr = MFCreateAttributes(&attrs, 1);
    if (FAILED(hr)) return hr;

    hr = attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                        MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    if (FAILED(hr)) return hr;

    IMFActivate** devices = nullptr;
    UINT32 count = 0;
    hr = MFEnumDeviceSources(attrs.Get(), &devices, &count);
    if (FAILED(hr)) {
        fwprintf(stderr, L"× MFEnumDeviceSources 失败 hr=0x%08lX\n", (unsigned long)hr);
        return hr;
    }

    wprintf(L"系统当前认到的摄像头（%u 个）：\n", count);
    for (UINT32 i = 0; i < count; ++i) {
        wchar_t* name = nullptr;
        UINT32 nameLen = 0;
        if (SUCCEEDED(devices[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name,
                                                     &nameLen)) &&
            name != nullptr) {
            // 虚拟摄像头的友好名就是我们传进去的那个，所以「有没有出现」一眼可辨。
            const bool mine = wcsstr(name, L"CamTransmitter") != nullptr;
            wprintf(L"  [%u] %ls%s\n", i, name, mine ? L"   ← 我们的" : L"");
            CoTaskMemFree(name);
        } else {
            wprintf(L"  [%u] （没有友好名）\n", i);
        }
        devices[i]->Release();
    }
    CoTaskMemFree(devices);

    if (count == 0) {
        wprintf(L"  一个都没有。如果 start 正在跑，这本身就是个信号 ——\n");
        wprintf(L"  说明 Frame Server 那边没接受这次注册（看 %ls\\vcam.log 有没有 DllGetClassObject）。\n",
                LogDir().c_str());
    }
    return S_OK;
}

}  // namespace vcamctl
