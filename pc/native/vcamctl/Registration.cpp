#include "Registration.h"

#include "Guids.h"

#include <aclapi.h>
#include <sddl.h>

// DShow 那一半的读回校验要按 `CLSID_VideoInputDeviceCategory` 去查注册表，
// 而那个 GUID 的定义在 `uuids.h` 里（链接期由 strmiids.lib 提供值）。
// **不从别的头里再抄一份**：它和 `PIN_CATEGORY_CAPTURE`、`AMPROPSETID_Pin` 是
// 同一批 SDK 常量，那个 DLL 里的注册代码用的也是这一份 —— 抄一份就是给漂移留口子。
#include <dshow.h>

#include <cstdio>

namespace vcamctl {

namespace {

const wchar_t kSubDir[] = L"CamTransmitter";

/// 日志目录的 DACL。
///
///   SY  系统                     全权
///   BA  Administrators           全权
///   BU  Users（含 LocalService） 读+写+执行 —— 明确**不给** DELETE / WRITE_DAC / WRITE_OWNER
///
/// `D:P` 是 protected：不继承父目录的 ACE。ProgramData 默认那一堆继承项里
/// 有一条 CREATOR OWNER 全权，会让「谁先建了文件谁就能改它」，比这里显式的规则更难预测。
///
/// **GX 是 GENERIC_EXECUTE，不是 GE。** 写错成 GE 的话
/// `ConvertStringSecurityDescriptorToSecurityDescriptorW` 会以
/// ERROR_INVALID_ACL (1336) 失败，而失败的表现只是「日志目录权限没设上」——
/// 看起来无关紧要，所以特别容易放着不管。SDDL 里的通用权限只有
/// GA / GR / GW / GX 四个，没有 GE。
std::wstring SddlForLogDir() {
    return L"D:P(A;OICI;GA;;;SY)(A;OICI;GA;;;BA)(A;OICI;GRGWGX;;;BU)";
}

}  // namespace

bool IsProcessElevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;

    TOKEN_ELEVATION elevation = {};
    DWORD cb = sizeof(elevation);
    const BOOL ok = GetTokenInformation(token, TokenElevation, &elevation, cb, &cb);
    CloseHandle(token);
    return ok && elevation.TokenIsElevated != 0;
}

std::wstring InstallDir() {
    wchar_t pf[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return std::wstring();
    return std::wstring(pf) + L"\\" + kSubDir;
}

std::wstring InstalledDllPath(VcamBackend backend) {
    const std::wstring dir = InstallDir();
    return dir.empty() ? std::wstring() : dir + L"\\" + BackendDllFileName(backend);
}

std::wstring LogDir() {
    wchar_t pd[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"ProgramData", pd, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return std::wstring();
    return std::wstring(pd) + L"\\" + kSubDir;
}

namespace {

/// 把日志那一套 DACL 套到 `path` 上（目录或文件都行）。
///
/// ★ 用 `SetFileSecurityW` 而不是 `SetNamedSecurityInfoW`，**这不是风格问题**。
///
/// `SetNamedSecurityInfoW` 的入参是一条**裸 ACL**，不是一个完整的安全描述符 ——
/// 于是 `D:P` 里的 SE_DACL_PROTECTED 标志在传递过程中被丢掉，对象的「保护」状态
/// 保持原样（默认就是不保护），父目录 ProgramData 的继承 ACE 会全部灌回来。
/// 实测结果是：显式的三条规则和一大堆 (I) 继承项同时存在。
/// 那样虽然**功能性**没问题（Users 依然没有 DELETE / WRITE_DAC），但它不是这里
/// 想要的东西：一旦有人改了 C:\ProgramData 的权限，这个目录会跟着变，而日志目录
/// 的权限不该受那个影响。
///
/// `SetFileSecurityW` 收的是完整 SD（连控制位一起），D:P 才真正生效。
HRESULT ApplyLogDacl(const std::wstring& path) {
    const std::wstring sddl = SddlForLogDir();
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd,
                                                              nullptr)) {
        return HRESULT_FROM_WIN32(GetLastError());
    }

    // ACL 必须是 present 的，否则 SetFileSecurityW 会拿一个「无 DACL」的描述符
    // 去替换 —— 那等于把对象对所有人开放。这个检查不能省。
    PACL dacl = nullptr;
    BOOL present = FALSE;
    BOOL defaulted = FALSE;
    if (!GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) || !present) {
        LocalFree(sd);
        return E_UNEXPECTED;
    }

    // 对文件来说 SDDL 里的 OICI 标志没有意义，会被忽略 —— 所以同一个串能用在两边，
    // 不用为文件再写一份。
    const BOOL ok = SetFileSecurityW(path.c_str(), DACL_SECURITY_INFORMATION, sd);
    const DWORD err = ok ? ERROR_SUCCESS : GetLastError();
    LocalFree(sd);
    return ok ? S_OK : HRESULT_FROM_WIN32(err);
}

}  // namespace

HRESULT EnsureDirectory(const std::wstring& path, bool grantUsersWrite) {
    if (path.empty()) return E_INVALIDARG;

    // 先只建，不设 ACL —— 顺序反过来的话 SetNamedSecurityInfo 会因为路径不存在而失败。
    if (!CreateDirectoryW(path.c_str(), nullptr)) {
        const DWORD err = GetLastError();
        if (err != ERROR_ALREADY_EXISTS) return HRESULT_FROM_WIN32(err);
    }

    if (!grantUsersWrite) return S_OK;

    // ★ 顺序很关键：ACL 必须在**第一次写文件之前**设好。
    //   （这里其实还更早 —— Log.cpp 是惰性开文件的，所以只要在第一次 Log 之前就行。）
    return ApplyLogDacl(path);
}

HRESULT EnsureFileAcl(const std::wstring& path) {
    if (path.empty()) return E_INVALIDARG;

    // 文件不存在就什么都不用做 —— DLL 自己会在目录已经设好 ACL 之后建它，
    // 那时它会**继承**这套 ACL，这正是我们要的。
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return S_OK;

    // 存在的话必须显式套一遍。
    //
    // 为什么：**ACL 是建文件那一刻被继承下来的，之后改目录不影响已有的文件。**
    // 所以任何一个在「目录 ACL 设好之前」建出来的 vcam.log 都会一直保留
    // 当时那套继承来的权限（通常 Users 只读），于是 session 0 里的 LocalService
    // 打不开它 —— 日志静默失效，而那个 DLL 是唯一能说明 Frame Server 那边
    // 发生了什么的渠道。这个坑很隐蔽：目录的 icacls 看着完全正确。
    //
    // 配置文件（vcamrc）走同一条路：它也要「交互用户可写、LocalService 可读」，
    // 和日志文件的要求一模一样，所以共用这一个函数而不是再抄一份 DACL。
    return ApplyLogDacl(path);
}

HRESULT InstallDll(const std::wstring& srcDll, VcamBackend backend,
                   std::wstring* installedPath) {
    if (installedPath == nullptr) return E_POINTER;
    installedPath->clear();
    if (srcDll.empty()) return E_INVALIDARG;

    const std::wstring dir = InstallDir();
    if (dir.empty()) return E_UNEXPECTED;
    const std::wstring dst = InstalledDllPath(backend);

    VCM_RETURN_IF_FAILED(EnsureDirectory(dir, /*grantUsersWrite=*/false));

    // 源和目标是同一个文件就不用干了（重复 register 会走这里）。
    if (_wcsicmp(srcDll.c_str(), dst.c_str()) != 0) {
        if (!CopyFileW(srcDll.c_str(), dst.c_str(), FALSE)) {
            const DWORD err = GetLastError();
            if (err != ERROR_SHARING_VIOLATION && err != ERROR_ACCESS_DENIED) {
                return HRESULT_FROM_WIN32(err);
            }

            // 有进程正加载着这个 DLL。LoadLibrary 开的句柄带 FILE_SHARE_DELETE，
            // 所以**改名可以，覆盖不行**。把旧的挪走，再写一份全新的。
            // 旧的那份要等占用它的进程退出才能删，这里不装作删掉了。
            wchar_t oldName[MAX_PATH] = {};
            swprintf_s(oldName, L"%s.old-%lu", dst.c_str(), (unsigned long)GetCurrentProcessId());
            if (!MoveFileExW(dst.c_str(), oldName, MOVEFILE_REPLACE_EXISTING)) {
                return HRESULT_FROM_WIN32(GetLastError());
            }
            if (!CopyFileW(srcDll.c_str(), dst.c_str(), FALSE)) {
                return HRESULT_FROM_WIN32(GetLastError());
            }
            wprintf(L"  注意：旧的 DLL 被占用，已改名为 %ls（占用它的进程退出后可以删）\n",
                    oldName);
        }
    }

    *installedPath = dst;
    return S_OK;
}

namespace {

typedef HRESULT(WINAPI* DllSelfRegFn)(void);

HRESULT CallSelfReg(const std::wstring& dllPath, const char* procName) {
    if (dllPath.empty()) return E_INVALIDARG;

    // LOAD_WITH_ALTERED_SEARCH_PATH：这个 DLL 是 /MT 静态 CRT，本来没有依赖，
    // 但万一将来有，这个标志能让它先在自己所在目录找。
    HMODULE mod = LoadLibraryExW(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (mod == nullptr) {
        const DWORD err = GetLastError();
        fwprintf(stderr, L"  加载失败 %ls （GetLastError=%lu）\n", dllPath.c_str(), err);
        return HRESULT_FROM_WIN32(err);
    }

    const auto fn = reinterpret_cast<DllSelfRegFn>(GetProcAddress(mod, procName));
    if (fn == nullptr) {
        FreeLibrary(mod);
        // %ls 给宽字符串，%hs 给窄的。这里混着两种，写错了 MSVC 会报 C4477，
        // 而那种警告很容易被当成噪音划过去 —— 结果就是路径打成乱码。
        fwprintf(stderr, L"  %ls 没导出 %hs\n", dllPath.c_str(), procName);
        return E_FAIL;
    }

    const HRESULT hr = fn();
    FreeLibrary(mod);
    return hr;
}

/// CLSID 的注册表路径。和两个 DLL 里各自的 `ClsidKeyPath` 必须是同一个形状。
std::wstring ClsidKeyPath(VcamBackend backend, const wchar_t* suffix) {
    const CLSID clsid = BackendClsid(backend);
    wchar_t buf[512] = {};
    swprintf_s(buf,
               L"SOFTWARE\\Classes\\CLSID\\{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}%s",
               clsid.Data1, clsid.Data2, clsid.Data3, clsid.Data4[0], clsid.Data4[1],
               clsid.Data4[2], clsid.Data4[3], clsid.Data4[4], clsid.Data4[5], clsid.Data4[6],
               clsid.Data4[7], suffix ? suffix : L"");
    return buf;
}

/// DShow 设备类别下那个 Instance 的注册表路径。
///
/// 形状（`IFilterMapper2::RegisterFilter` 建出来的）：
///   `HKLM\SOFTWARE\Classes\CLSID\{860BB310-5D01-11D0-BD3B-00A0C911CE86}\Instance\<实例名>`
/// 里面 `CLSID` 那一栏指向滤镜的 CLSID，`FriendlyName` 是设备列表里显示的名字。
///
/// ★ 这一半**没有** `InprocServer32`：它只说明「类别里有这么一个设备」，
///   DLL 在哪归①那一半管。两半合起来才是一个可用的采集设备。
std::wstring DshowCategoryKeyPath(const wchar_t* suffix) {
    return std::wstring(L"SOFTWARE\\Classes\\CLSID\\{860BB310-5D01-11D0-BD3B-00A0C911CE86}"
                        L"\\Instance\\") +
           vcam::kDshowFilterName + (suffix ? suffix : L"");
}

/// 读一个注册表键的默认值（`name == nullptr`）或具名值。
/// 键或值不存在都返回 `HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)`。
HRESULT ReadRegString(const std::wstring& key, const wchar_t* name, std::wstring* out) {
    out->clear();
    HKEY hkey = nullptr;
    LSTATUS st = RegOpenKeyExW(HKEY_LOCAL_MACHINE, key.c_str(), 0, KEY_READ, &hkey);
    if (st != ERROR_SUCCESS) return HRESULT_FROM_WIN32(st);

    wchar_t buf[1024] = {};
    DWORD cb = sizeof(buf);
    DWORD type = 0;
    st = RegQueryValueExW(hkey, name, nullptr, &type, reinterpret_cast<BYTE*>(buf), &cb);
    RegCloseKey(hkey);

    if (st != ERROR_SUCCESS) return HRESULT_FROM_WIN32(st);
    // REG_EXPAND_SZ 也收 —— 谁手动改过这一步的注册表就可能留下它，
    // 而「值在、类型不对」被当成「没注册」会让读回校验报一个查不出来的错。
    if (type != REG_SZ && type != REG_EXPAND_SZ) return E_UNEXPECTED;

    *out = buf;
    return S_OK;
}

}  // namespace

HRESULT CallDllRegisterServer(const std::wstring& dllPath) {
    return CallSelfReg(dllPath, "DllRegisterServer");
}

HRESULT CallDllUnregisterServer(const std::wstring& dllPath) {
    return CallSelfReg(dllPath, "DllUnregisterServer");
}

HRESULT ReadRegisteredDllPath(VcamBackend backend, std::wstring* path) {
    if (path == nullptr) return E_POINTER;
    return ReadRegString(ClsidKeyPath(backend, L"\\InprocServer32"), nullptr, path);
}

HRESULT ReadDshowDeviceInstance(std::wstring* clsid) {
    if (clsid == nullptr) return E_POINTER;
    return ReadRegString(DshowCategoryKeyPath(nullptr), L"CLSID", clsid);
}

HRESULT DeleteClsidKey(VcamBackend backend) {
    const std::wstring key = ClsidKeyPath(backend, nullptr);
    const LSTATUS st = RegDeleteTreeW(HKEY_LOCAL_MACHINE, key.c_str());
    if (st == ERROR_FILE_NOT_FOUND || st == ERROR_PATH_NOT_FOUND) return S_OK;
    return st == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(st);
}

HRESULT DeleteDshowDeviceInstance() {
    // ★ 走 `IFilterMapper2::UnregisterFilter` 而不是直接 `RegDeleteTree` 那个 Instance 子键。
    //   直接删键**能**把设备从列表里去掉（枚举就是读那个键），但 `IFilterMapper2`
    //   自己还有一份缓存/索引，绕过它删是在赌「它之后不会因为那个索引而给出幽灵设备」。
    //   删一半的后果比整个没删还难查。DLL 那边的 DllUnregisterServer 走的也是这条路。
    ComPtr<IFilterMapper2> mapper;
    const HRESULT hrCo = CoCreateInstance(CLSID_FilterMapper2, nullptr, CLSCTX_INPROC_SERVER,
                                         IID_PPV_ARGS(&mapper));
    if (FAILED(hrCo)) {
        // quartz.dll 不可用（精简过的系统）。这不是我们的错，但**要说出来**，
        // 否则用户看到的是「卸载成功了，设备还在列表里」。
        fwprintf(stderr, L"   ! 拿不到 IFilterMapper2（quartz.dll 不可用？）hr=0x%08lX\n",
                 (unsigned long)hrCo);
        return hrCo;
    }

    const HRESULT hr = mapper->UnregisterFilter(&CLSID_VideoInputDeviceCategory,
                                                vcam::kDshowFilterName,
                                                BackendClsid(VcamBackend::Dshow));
    if (FAILED(hr)) {
        // 最常见的失败是「这一步本来就没做过」。**不当作错误** —— 和 DLL 那侧
        // `UnregisterDeviceCategory` 一个口径。
        wprintf(L"   （设备类别那一半 hr=0x%08lX，多半是本来就没注册）\n",
                (unsigned long)hr);
        return S_OK;
    }
    wprintf(L"   已摘除设备类别下的 \"%ls\"\n", vcam::kDshowFilterName);
    return S_OK;
}

std::wstring ClsidString(VcamBackend backend) {
    const CLSID clsid = BackendClsid(backend);
    wchar_t buf[64] = {};
    swprintf_s(buf, L"{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", clsid.Data1,
               clsid.Data2, clsid.Data3, clsid.Data4[0], clsid.Data4[1], clsid.Data4[2],
               clsid.Data4[3], clsid.Data4[4], clsid.Data4[5], clsid.Data4[6], clsid.Data4[7]);
    return buf;
}

}  // namespace vcamctl
