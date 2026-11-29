#include "ClassFactory.h"
#include "Common.h"
#include "Guids.h"
#include "Log.h"

#include <new>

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
    // 这个日志是**唯一**能证明 Frame Server 真的来加载过我们的东西。
    // 如果 %ProgramData%\CamTransmitter\vcam.log 里连这一行都没有，
    // 那问题在注册表/DLL 路径/session 0 权限，跟代码无关（计划里风险 3）。
    Log("=== DllGetClassObject: pid=%lu clsid=%08lX-%04X-%04X-%02X%02X",
        (unsigned long)GetCurrentProcessId(), clsid.Data1, clsid.Data2, clsid.Data3, clsid.Data4[0],
        clsid.Data4[1]);

    return ClassFactory::CreateInstance(clsid, riid, ppv);
}

STDAPI DllCanUnloadNow() {
    return (g_cDllRefs == 0) ? S_OK : S_FALSE;
}

// ---------------------------------------------------------------------------
// 自注册
//
// 写注册表这件事放在 DLL 自己身上，而不是让 vcamctl 去拼键路径 ——
// 后者意味着「注册表的形状」要有两份实现，而这两份一旦漂移，
// 症状是「摄像头就是不出现」（计划里风险 3 说得很清楚：三处任错都长一个样）。
//
// **去 HKLM，不是 HKCU**：Frame Server 以 NT AUTHORITY\LocalService 跑，
// 它看不见交互用户的 HKCU，写那边的结果是 REGDB_E_CLASSNOTREG。
// 也因此这一步必须提权 —— vcamctl 负责先检查。
// ---------------------------------------------------------------------------

namespace {

/// COM 类在注册表里的显示名。**故意全 ASCII**：这个文件里所有其他中文都在注释里，
/// 只有这里是字符串字面量，而字符串字面量的编码取决于编译器怎么读源文件
/// （见 vcxproj 里的 `/utf-8`）。注册表里那串字只影响 regedit 里看着舒不舒服，
/// 不值得为它承担一次编码事故。摄像头在系统里显示的名字由 vcamctl 传给
/// `MFCreateVirtualCamera` 的 friendlyName 决定，和这里无关。
const wchar_t kFriendlyName[] = L"CamTransmitter Virtual Camera Source";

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

/// 把 CLSID 的字符串形式拼出来给用户看。注意它和 Guids.h 里那个 CLSID 是
/// 同一个值 —— `MFCreateVirtualCamera` 的 `sourceId` 参数要的正是这个字符串。
void ClsidKeyPath(wchar_t* out, size_t cch, const wchar_t* suffix) {
    swprintf_s(out, cch, L"SOFTWARE\\Classes\\CLSID\\{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}%s",
               CLSID_CamTransmitterVcamSource.Data1, CLSID_CamTransmitterVcamSource.Data2,
               CLSID_CamTransmitterVcamSource.Data3, CLSID_CamTransmitterVcamSource.Data4[0],
               CLSID_CamTransmitterVcamSource.Data4[1], CLSID_CamTransmitterVcamSource.Data4[2],
               CLSID_CamTransmitterVcamSource.Data4[3], CLSID_CamTransmitterVcamSource.Data4[4],
               CLSID_CamTransmitterVcamSource.Data4[5], CLSID_CamTransmitterVcamSource.Data4[6],
               CLSID_CamTransmitterVcamSource.Data4[7], suffix);
}

}  // namespace

STDAPI DllRegisterServer() {
    wchar_t dllPath[MAX_PATH] = {};
    if (!GetOwnPath(dllPath, MAX_PATH)) {
        Log("DllRegisterServer: GetModuleFileName 失败 -> E_UNEXPECTED");
        return E_UNEXPECTED;
    }

    // 路径要过一遍 WideToUtf8：它可能含非 ASCII（用户名、自定义安装目录），
    // 而 Log 只吃 UTF-8 窄串。用 %ls 的话是直接崩，不是打乱码 —— 见 Log.h。
    Log("DllRegisterServer: 注册 %s", WideToUtf8(dllPath).c_str());

    wchar_t key[512] = {};
    ClsidKeyPath(key, ARRAYSIZE(key), L"");
    HRESULT hr = SetKeyValue(HKEY_LOCAL_MACHINE, key, nullptr, kFriendlyName);

    if (SUCCEEDED(hr)) {
        ClsidKeyPath(key, ARRAYSIZE(key), L"\\InprocServer32");
        hr = SetKeyValue(HKEY_LOCAL_MACHINE, key, nullptr, dllPath);
    }
    if (SUCCEEDED(hr)) {
        // Frame Server 从 session 0 来，消费应用从交互会话来，两边都可能
        // 在任意线程上调 —— 必须是 Both，不能是 Apartment。
        ClsidKeyPath(key, ARRAYSIZE(key), L"\\InprocServer32");
        hr = SetKeyValue(HKEY_LOCAL_MACHINE, key, L"ThreadingModel", L"Both");
    }

    Log("DllRegisterServer: hr=0x%08lX", (unsigned long)hr);
    return hr;
}

STDAPI DllUnregisterServer() {
    Log("DllUnregisterServer 被调用");

    // 删父键会连子键一起删，所以只删 CLSID 那个根就够了。
    wchar_t key[512] = {};
    ClsidKeyPath(key, ARRAYSIZE(key), L"");
    const LSTATUS st = RegDeleteTreeW(HKEY_LOCAL_MACHINE, key);

    // 本来就不存在不算失败 —— 卸载一个没装的东西是成功。
    if (st != ERROR_SUCCESS && st != ERROR_FILE_NOT_FOUND && st != ERROR_PATH_NOT_FOUND) {
        return HRESULT_FROM_WIN32(st);
    }
    return S_OK;
}

// ---------------------------------------------------------------------------
// DllMain
// ---------------------------------------------------------------------------

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID /*lpvReserved*/) {
    switch (fdwReason) {
        case DLL_PROCESS_ATTACH:
            g_hInstance = hinstDLL;
            // 这个 DLL 不关心线程创建/销毁。省掉每次 AttachThread 的 loader 锁开销。
            DisableThreadLibraryCalls(hinstDLL);
            // ★ 这里**故意什么都不做**：不建文件、不开句柄、不初始化临界区。
            //   DllMain 里持有 loader 锁，任何一次 I/O 或加载都可能死锁。
            //   日志的初始化是惰性的（见 Log.cpp），第一次 Log 时才真正开文件，
            //   而第一次 Log 发生在 DllGetClassObject，那已经在 loader 锁之外了。
            break;
        default:
            break;
    }
    return TRUE;
}
