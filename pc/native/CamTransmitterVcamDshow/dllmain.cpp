#include "ClassFactory.h"
#include "Common.h"
#include "Guids.h"
#include "Log.h"

namespace vcam {

LONG g_cDllRefs = 0;

namespace {
HINSTANCE g_hInstance = nullptr;
}

}  // namespace vcam

using namespace vcam;

// ---------------------------------------------------------------------------
// COM 入口
// ---------------------------------------------------------------------------

STDAPI DllGetClassObject(REFCLSID clsid, REFIID riid, void** ppv) {
    // 这一行是**唯一**能证明「应用真的来加载过我们」的东西。
    // 应用里那个设备列表没有 CamTransmitter 时，先看这里有没有记录：
    //   有 → 是连接/媒体类型那一侧的问题；
    //   没有 → 是注册表、DLL 路径、或者位数（x64 应用才看得见 x64 的注册）那一侧。
    Log("=== DllGetClassObject(dshow): pid=%lu clsid=%08lX-%04X-%04X-%02X%02X",
        static_cast<unsigned long>(GetCurrentProcessId()), clsid.Data1, clsid.Data2, clsid.Data3,
        clsid.Data4[0], clsid.Data4[1]);

    return ClassFactory::Create(clsid, riid, ppv);
}

STDAPI DllCanUnloadNow() {
    return (g_cDllRefs == 0) ? S_OK : S_FALSE;
}

// ---------------------------------------------------------------------------
// 自注册
//
// 写注册表这件事放在 DLL 自己身上，而不是让 vcamctl 去拼键路径 ——
// 后者意味着「注册表的形状」要有两份实现，而这两份一旦漂移，症状是
// 「摄像头就是不出现」，三条路（CLSID 键、InprocServer32、设备类别）任错一根都长一个样。
//
// **去 HKLM，不是 HKCU**：消费应用（Chrome、OBS）可能以别的用户身份、
// 甚至以提升后的身份跑，HKCU 那份它看不见。也因此这一步必须提权 —— vcamctl 负责先检查。
//
// ★ 注册**分两半**，缺一不可，而且失败时要能一眼看出是哪一半：
//     ① COM 那一半：`HKLM\SOFTWARE\Classes\CLSID\{我们那个}` —— `CoCreateInstance` 靠它
//     ② DirectShow 那一半：`CLSID_VideoInputDeviceCategory` 下的一个 Instance —— 设备枚举靠它
//   只做 ①，结果是「设备列表里没有它」；只做 ②，结果是「列表里有、一连就失败」。
// ---------------------------------------------------------------------------

namespace {

/// COM 类在注册表里的显示名。**故意全 ASCII** —— 理由和 MF 那个 DLL 一样：
/// 字符串字面量的编码取决于编译器怎么读源文件，注册表里那个字不值得冒一次编码事故。
/// （用指针而不是再抄一份数组：改名字只需要改 `DshowCommon.h` 那一处。）
const wchar_t* const kFriendlyName = kDshowFilterFriendlyName;

bool GetOwnPath(wchar_t* out, DWORD cch) {
    const DWORD n = GetModuleFileNameW(g_hInstance, out, cch);
    return n != 0 && n < cch;
}

HRESULT SetKeyValue(HKEY root, const wchar_t* subKey, const wchar_t* name, const wchar_t* value) {
    HKEY key = nullptr;
    const LSTATUS st = RegCreateKeyExW(root, subKey, 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_WRITE,
                                       nullptr, &key, nullptr);
    if (st != ERROR_SUCCESS) return HRESULT_FROM_WIN32(st);

    const DWORD cb = static_cast<DWORD>((wcslen(value) + 1) * sizeof(wchar_t));
    const LSTATUS st2 = RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value), cb);
    RegCloseKey(key);
    return st2 == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(st2);
}

void ClsidKeyPath(wchar_t* out, size_t cch, const wchar_t* suffix) {
    swprintf_s(out, cch,
               L"SOFTWARE\\Classes\\CLSID\\{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}%s",
               CLSID_CamTransmitterVcamDshow.Data1, CLSID_CamTransmitterVcamDshow.Data2,
               CLSID_CamTransmitterVcamDshow.Data3, CLSID_CamTransmitterVcamDshow.Data4[0],
               CLSID_CamTransmitterVcamDshow.Data4[1], CLSID_CamTransmitterVcamDshow.Data4[2],
               CLSID_CamTransmitterVcamDshow.Data4[3], CLSID_CamTransmitterVcamDshow.Data4[4],
               CLSID_CamTransmitterVcamDshow.Data4[5], CLSID_CamTransmitterVcamDshow.Data4[6],
               CLSID_CamTransmitterVcamDshow.Data4[7], suffix);
}

/// 把设备类别那一半注册上。
///
/// 走 `IFilterMapper2::RegisterFilter` 而不是自己拼那份二进制的 `FilterData` blob：
/// 那个 blob 的布局没有公开文档，手写等于把「注册表里的字节」当成 API —— 一旦
/// 哪天格式变了，症状会是「枚举不出来，但什么错都不报」。
HRESULT RegisterDeviceCategory() {
    ComPtr<IFilterMapper2> mapper;
    HRESULT hr = CoCreateInstance(CLSID_FilterMapper2, nullptr, CLSCTX_INPROC_SERVER,
                                 IID_PPV_ARGS(&mapper));
    if (FAILED(hr)) {
        // quartz.dll 没注册（或者被精简过的系统）时走这里。这不是我们的错，
        // 但必须**说出来** —— 否则用户看到的是「装成功了，设备列表里没有」。
        Log("RegisterDeviceCategory: 拿不到 IFilterMapper2（quartz.dll 不可用？）hr=0x%08lX",
            static_cast<unsigned long>(hr));
        return hr;
    }

    // 这些结构体里的字段大量是**指针**（`const CLSID*`），所以它们必须有确定的
    // 存储地址。`MEDIATYPE_Video` / `MEDIASUBTYPE_NV12` / `PIN_CATEGORY_CAPTURE` /
    // `CLSID_VideoInputDeviceCategory` 都是 uuids.h 里的对象，取地址没问题；
    // 下面那两个局部变量也只用在这一句调用里（RegisterFilter 会当场拷贝）。
    REGPINTYPES types[1] = {};
    types[0].clsMajorType = &MEDIATYPE_Video;
    types[0].clsMinorType = &MEDIASUBTYPE_NV12;

    // 「没有特定的传输介质」= GUID_NULL。数字直连的源就该这么报。
    REGPINMEDIUM medium = {};
    medium.clsMedium = GUID_NULL;

    REGFILTERPINS2 pin = {};
    pin.dwFlags = REG_PINFLAG_B_OUTPUT;   // 输出脚（不写这个会被当成输入脚）
    pin.cInstances = 1;
    pin.nMediaTypes = 1;
    pin.lpMediaType = types;
    pin.nMediums = 1;
    pin.lpMedium = &medium;
    // ★ 报 PIN_CATEGORY_CAPTURE 是为了让 `ICaptureGraphBuilder2::FindPin(…,
    //   PIN_CATEGORY_CAPTURE, …)` 在**不实例化**滤镜的情况下就能认出这是采集脚。
    //   不报的话，用那个接口搭图的应用（一部分老采集程序、一些 OpenCV/Qt 的封装）
    //   会报「找不到采集输出脚」—— 而它们不会去 QI 我们的 IKsPropertySet 问问看。
    pin.clsPinCategory = &PIN_CATEGORY_CAPTURE;

    REGFILTER2 rf2 = {};
    rf2.dwVersion = 2;   // 版本 2 才能带 clsPinCategory（版本 1 的 REGFILTERPINS 没有这一栏）
    // ★ MERIT_DO_NOT_USE（0x00200000）**故意压得很低**：
    //   它低于 MERIT_NORMAL(0x00600000)，所以「给我随便找个源」那种自动搭图
    //   不会把我们算进去；而按设备类别枚举（OBS、Chrome、ffmpeg 都这么干）
    //   根本不看 merit，于是照样能列出 CamTransmitter。
    //   反过来，设成 MERIT_NORMAL 会让某些应用在用户没选我们的情况下自动挑中它。
    rf2.dwMerit = MERIT_DO_NOT_USE;
    rf2.cPins2 = 1;
    rf2.rgPins2 = &pin;

    ComPtr<IMoniker> moniker;
    hr = mapper->RegisterFilter(CLSID_CamTransmitterVcamDshow, kDshowFilterFriendlyName, &moniker,
                               &CLSID_VideoInputDeviceCategory, kDshowFilterName, &rf2);
    if (FAILED(hr)) {
        Log("RegisterDeviceCategory: RegisterFilter 失败 hr=0x%08lX（设备列表里不会有它）",
            static_cast<unsigned long>(hr));
        return hr;
    }
    Log("RegisterDeviceCategory: 设备类别已注册 instance=\"%s\"（在应用里显示为 \"%s\"）",
        WideToUtf8(kDshowFilterName).c_str(), WideToUtf8(kDshowFilterFriendlyName).c_str());
    return S_OK;
}

/// 摘掉设备类别那一半。幂等：本来没注册也算成功。
HRESULT UnregisterDeviceCategory() {
    ComPtr<IFilterMapper2> mapper;
    const HRESULT hrCo = CoCreateInstance(CLSID_FilterMapper2, nullptr, CLSCTX_INPROC_SERVER,
                                         IID_PPV_ARGS(&mapper));
    if (FAILED(hrCo)) {
        Log("UnregisterDeviceCategory: 拿不到 IFilterMapper2 hr=0x%08lX",
            static_cast<unsigned long>(hrCo));
        return hrCo;
    }

    const HRESULT hr = mapper->UnregisterFilter(&CLSID_VideoInputDeviceCategory, kDshowFilterName,
                                                CLSID_CamTransmitterVcamDshow);
    if (FAILED(hr)) {
        // 最常见的失败是「这一步本来就没做过」。**不当作错误**：卸载一个
        // 半个安装是成功，回失败只会让 vcamctl 报一个用户看不懂的错。
        Log("UnregisterDeviceCategory: UnregisterFilter hr=0x%08lX（多半是本来就没注册）",
            static_cast<unsigned long>(hr));
        return S_OK;
    }
    Log("UnregisterDeviceCategory: 设备类别已摘除");
    return S_OK;
}

}  // namespace

STDAPI DllRegisterServer() {
    wchar_t dllPath[MAX_PATH] = {};
    if (!GetOwnPath(dllPath, MAX_PATH)) {
        Log("DllRegisterServer: GetModuleFileName 失败 -> E_UNEXPECTED");
        return E_UNEXPECTED;
    }

    // 路径可能含非 ASCII（用户名、自定义安装目录），而 Log 只吃 UTF-8 窄串。
    // 用 %ls 是直接崩，不是打乱码 —— 见 Log.h 顶上那两条禁令。
    Log("DllRegisterServer(dshow): 注册 %s", WideToUtf8(dllPath).c_str());

    wchar_t key[512] = {};

    // ① CLSID 根键的默认值 = 显示名（只有 regedit 里看得见）
    ClsidKeyPath(key, ARRAYSIZE(key), L"");
    HRESULT hr = SetKeyValue(HKEY_LOCAL_MACHINE, key, nullptr, kFriendlyName);

    // ② InprocServer32 的默认值 = DLL 全路径（`CoCreateInstance` 就靠它找到我们）
    if (SUCCEEDED(hr)) {
        ClsidKeyPath(key, ARRAYSIZE(key), L"\\InprocServer32");
        hr = SetKeyValue(HKEY_LOCAL_MACHINE, key, nullptr, dllPath);
    }
    if (SUCCEEDED(hr)) {
        // 图在应用的主线程上建、推流在我们的线程上跑，两边都可能在任何线程上
        // 调我们的方法 —— 必须是 Both，不能是 Apartment。
        ClsidKeyPath(key, ARRAYSIZE(key), L"\\InprocServer32");
        hr = SetKeyValue(HKEY_LOCAL_MACHINE, key, L"ThreadingModel", L"Both");
    }

    // ③ 设备类别那一半
    if (SUCCEEDED(hr)) {
        hr = RegisterDeviceCategory();
    }

    Log("DllRegisterServer(dshow): hr=0x%08lX", static_cast<unsigned long>(hr));
    return hr;
}

STDAPI DllUnregisterServer() {
    Log("DllUnregisterServer(dshow) 被调用");

    // 两半都要摘，而且**各自独立**：上面那条失败不影响下面那条。
    // （只摘一半的结果是「CLSID 没了但设备还挂在类别里」，那会让枚举出来的
    //   设备一连就失败 —— 比整个没装还难查。）
    const HRESULT hrCat = UnregisterDeviceCategory();

    wchar_t key[512] = {};
    ClsidKeyPath(key, ARRAYSIZE(key), L"");
    const LSTATUS st = RegDeleteTreeW(HKEY_LOCAL_MACHINE, key);
    // 删父键会连子键一起删，所以只删 CLSID 那个根就够了。
    if (st != ERROR_SUCCESS && st != ERROR_FILE_NOT_FOUND && st != ERROR_PATH_NOT_FOUND) {
        Log("DllUnregisterServer(dshow): 删 CLSID 键失败 status=%ld", st);
        return HRESULT_FROM_WIN32(st);
    }

    Log("DllUnregisterServer(dshow): 完成（设备类别 hr=0x%08lX）",
        static_cast<unsigned long>(hrCat));
    return S_OK;
}

// ---------------------------------------------------------------------------
// DllMain
// ---------------------------------------------------------------------------

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID /*lpvReserved*/) {
    switch (fdwReason) {
        case DLL_PROCESS_ATTACH:
            g_hInstance = hinstDLL;
            // 这个 DLL 不关心线程创建/销毁，省掉每次 AttachThread 的 loader 锁开销。
            DisableThreadLibraryCalls(hinstDLL);
            // ★ 这里**故意什么都不做**：不建文件、不开句柄、不初始化临界区。
            //   DllMain 里持有 loader 锁，任何一次 I/O 都可能死锁。日志是惰性
            //   打开的（见 Log.cpp），第一次 Log 发生在 DllGetClassObject，那已经
            //   在 loader 锁之外了。
            //
            //   而**这个 DLL 被加载进的是别人的进程**（Chrome、OBS……），
            //   DllMain 里多做的事在那边就是别人进程的稳定性问题 —— 比 MF 那侧
            //   更该守住这条。
            break;
        default:
            break;
    }
    return TRUE;
}
