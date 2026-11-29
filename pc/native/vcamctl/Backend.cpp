#include "Backend.h"

#include "Guids.h"
#include "ShmemFrameSource.h"

namespace vcamctl {

namespace {

/// `RtlGetVersion` 的签名。它**不在**任何公开头里能直接拿到（`winternl.h` 里有
/// 声明，但那个头把一大堆别的东西也拖进来），所以照惯例自己声明一遍。
///
/// 用 `RTL_OSVERSIONINFOW` 的前几个字段就够 —— 那是这个结构唯一的稳定部分，
/// 而且它是 `NTSTATUS`（0 = 成功），不是 Win32 错误码。
struct OsVersionInfo {
    ULONG dwOSVersionInfoSize;
    ULONG dwMajorVersion;
    ULONG dwMinorVersion;
    ULONG dwBuildNumber;
    ULONG dwPlatformId;
    wchar_t szCSDVersion[128];
};

using RtlGetVersionFn = LONG(WINAPI*)(OsVersionInfo*);

}  // namespace

const wchar_t* BackendName(VcamBackend backend) {
    switch (backend) {
        case VcamBackend::Mf: return L"mf";
        case VcamBackend::Dshow: return L"dshow";
    }
    return L"?";
}

const wchar_t* BackendDisplayName(VcamBackend backend) {
    switch (backend) {
        case VcamBackend::Mf: return L"Media Foundation（Win11）";
        case VcamBackend::Dshow: return L"DirectShow（Win10 及老应用）";
    }
    return L"?";
}

const CLSID& BackendClsid(VcamBackend backend) {
    switch (backend) {
        case VcamBackend::Mf: return CLSID_CamTransmitterVcamSource;
        case VcamBackend::Dshow: return CLSID_CamTransmitterVcamDshow;
    }
    // 走不到。返回 MF 那个而不是静态的 GUID_NULL：真有人改了枚举又忘了改这里，
    // 「读注册表指向了 MF 那份」比「指向全零 GUID」更好查 —— 后者听起来像绑定错误。
    return CLSID_CamTransmitterVcamSource;
}

const wchar_t* BackendDllFileName(VcamBackend backend) {
    switch (backend) {
        case VcamBackend::Mf: return L"CamTransmitterVcamSource.dll";
        case VcamBackend::Dshow: return L"CamTransmitterVcamDshow.dll";
    }
    return L"?";
}

const wchar_t* BackendSectionName(VcamBackend backend) {
    switch (backend) {
        case VcamBackend::Mf: return vcam::kMfSectionName;      // Global\...
        case VcamBackend::Dshow: return vcam::kDshowSectionName;  // Local\...
    }
    return vcam::kDshowSectionName;
}

bool ParseBackend(const std::wstring& s, VcamBackend* out) {
    if (out == nullptr) return false;
    if (_wcsicmp(s.c_str(), L"mf") == 0) {
        *out = VcamBackend::Mf;
        return true;
    }
    if (_wcsicmp(s.c_str(), L"dshow") == 0) {
        *out = VcamBackend::Dshow;
        return true;
    }
    return false;
}

DWORD SystemBuildNumber() {
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll == nullptr) return 0;
    const auto rtlGetVersion = reinterpret_cast<RtlGetVersionFn>(
        reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion")));
    if (rtlGetVersion == nullptr) return 0;

    OsVersionInfo info{};
    info.dwOSVersionInfoSize = sizeof(info);
    if (rtlGetVersion(&info) != 0) return 0;   // NTSTATUS：非 0 是失败
    return info.dwBuildNumber;
}

bool IsWindows11OrGreater() {
    const DWORD build = SystemBuildNumber();
    // build 拿不到时**保守地当 Win11**。理由不是乐观而是失败方向：
    // 判成 Win11 → 默认选 MF → 万一真是 Win10，用户会在 `register` 那一步
    // 看到一句「系统不支持 MFVirtualCameraType_SoftwareCameraSource」
    // （`VcamSession.cpp` 里就有这个探测）；反过来判成 Win10 → 默认选 DShow，
    // 在 Win11 上照样能用，只是不是原生那条路。两个都不是灾难，但前者会**说出来**。
    if (build == 0) return true;
    return build >= 22000;
}

VcamBackend DefaultBackendForThisSystem() {
    return IsWindows11OrGreater() ? VcamBackend::Mf : VcamBackend::Dshow;
}

}  // namespace vcamctl
