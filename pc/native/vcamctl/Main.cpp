// vcamctl —— 虚拟摄像头的注册与生命周期管理。
//
// 这个工具存在的理由是**「注册」不是一个可以一次做完就忘掉的动作**：
// CLSID 要写进 HKLM、DLL 要住进 %ProgramFiles%、日志目录要能被 LocalService 写。
// 三处任何一处不对，系统的表现完全一样 —— 摄像头就是不出现，
// 没有错误码、没有事件日志、没有弹窗（计划里风险 3）。
// 把这个流程收进一个能报错、能自检的命令，是唯一能让它可调试的办法。

#include "Common.h"

#include "Backend.h"
#include "DshowSelfTest.h"
// `vcam::kDshowFilterName` —— DShow 设备在类别下的**实例名**（注册表里那一栏）。
// 它和 `Registration.cpp` 从 `Guids.h` 拿的是同一个值，理由见那个头的顶部注释：
// 「重装变成两个设备」和「卸载卸不干净」都源于这里有第二份字面量。
#include "Guids.h"
#include "Registration.h"
#include "SelfTest.h"
#include "VcamConfig.h"
#include "VcamSession.h"

#include <mfapi.h>

#include <algorithm>
#include <clocale>
#include <cstdio>
#include <string>
#include <vector>

using namespace vcamctl;

namespace {

const wchar_t kDefaultCameraName[] = L"CamTransmitter";

void PrintUsage() {
    wprintf(
        L"vcamctl —— CamTransmitter 虚拟摄像头的注册与生命周期\n"
        L"\n"
        L"用法：\n"
        L"  vcamctl register [--dll <路径>] [--backend mf|dshow|auto]\n"
        L"                                    装 DLL 到 %%ProgramFiles%% 并写 HKLM（要提权）\n"
        L"  vcamctl unregister [--backend mf|dshow|auto]\n"
        L"                                    清掉注册表项（要提权）\n"
        L"  vcamctl start [选项]                        让摄像头上线，按 Ctrl+C 停止\n"
        L"  vcamctl stop                                给正在跑的 start 发停止信号\n"
        L"  vcamctl list                                列出系统当前认到的所有摄像头\n"
        L"  vcamctl geometry                            打印虚拟摄像头对外声明的几何尺寸\n"
        L"  vcamctl geometry <宽>x<高> [--fps N]        改几何尺寸（普通用户即可，不用提权）\n"
        L"  vcamctl selftest [--dll <路径>]              不去注册、不提权，直接把 DLL 当媒体源\n"
        L"                                              驱动一遍（改一行验一次用这个，别用 UAC）\n"
        L"  vcamctl dshow-selftest [--dll <路径>]\n"
        L"                                              同上，但驱动的是 DirectShow 滤镜：搭一个\n"
        L"                                              **真图**（带自写的 sink）压它，同时不提权、\n"
        L"                                              不注册、不经过任何图形界面应用\n"
        L"  vcamctl --help                              这段文字\n"
        L"\n"
        L"后端（--backend）：\n"
        L"  mf      Media Foundation 虚拟摄像头（%%ProgramFiles%%\\CamTransmitter\\\n"
        L"          CamTransmitterVcamSource.dll）。**Windows 11 才有**，是原生那条路 ——\n"
        L"          系统设置、相机 App、Teams 这些按 MF 枚举的应用都看得见它。\n"
        L"  dshow   手写的 DirectShow 采集源滤镜（CamTransmitterVcamDshow.dll）。\n"
        L"          **Windows 10 唯一能走的路**。OBS / Zoom / Chrome / 微信 / 旧版 Teams\n"
        L"          这些按 DirectShow 枚举摄像头的应用看得见它；新版 Teams 和 Win10 的\n"
        L"          「相机」App 看不到 —— 那是用户态方案的硬上限，不是待修的 bug。\n"
        L"  auto    按系统挑：Windows 11 → mf，Windows 10 → dshow（默认）。\n"
        L"          register 选中的是「要装哪个」；unregister 表示「两个都卸」（幂等）。\n"
        L"  ★ 两个后端**同时只留一个**：register 装一个之后会把另一个卸掉。\n"
        L"    否则设备列表里会出现两个同名的 CamTransmitter，而写方只会往一个段里发帧。\n"
        L"\n"
        L"start / stop / list 只对 mf 后端有意义（见下面「两个后端为什么不对称」）：\n"
        L"\n"
        L"start 的选项：\n"
        L"  --name \"<显示名>\"          摄像头在列表里显示的名字（默认 %ls）\n"
        L"  --lifetime session|system   session = 进程退出即消失（默认）；\n"
        L"                              system  = 跨重启持久化，会在系统里留下东西\n"
        L"  --access user|all           user = 只有当前用户看得见（默认）；all = 所有用户\n"
        L"                              （all 需要提权：Start 会返回 0x80070005）\n"
        L"\n"
        L"start 上挂的实验开关（默认全是关的；它们不是「更好的实现」，是做 A/B 用的）：\n"
        L"  --no-callback               不给 Start 传回调。默认**传**，用来接\n"
        L"                              Frame Server 的 SOURCE_INITIALIZE / START 事件\n"
        L"  --mark-isvirtualcamera      给设备接口补 IsVirtualCamera=TRUE\n"
        L"  --device-source-info        调 AddDeviceSourceInfo(L\"CamTransmitter\")\n"
        L"  --hold-source               Start 之后 GetMediaSource 并一直握着\n"
        L"  --no-props                  不打印设备接口属性的对照表\n"
        L"\n"
        L"geometry：\n"
        L"  几何尺寸是**机器级**配置，存在 %%ProgramData%%\\CamTransmitter\\vcamrc，由 DLL 在初始化\n"
        L"  的时候读一次 —— 所以**改完要重开相机**才生效。普通用户就能改，不需要提权。\n"
        L"  手机推流的分辨率不受它影响：PC 端会把解码帧缩到这一尺寸再喂进虚拟摄像头。\n"
        L"  只有「PC 客户端根本没在跑」时才需要它 —— 那时段里没有真帧，对外声明的尺寸\n"
        L"  决定了消费端（Zoom / 相机 App）会看到多大的画面。\n"
        L"\n"
        L"两个后端为什么不对称（这是设计，不是没做完）：\n"
        L"  MF 的虚拟摄像头是**一个进程**（`vcamctl start` 起的那个），它活着设备才在，\n"
        L"  所以有 start / stop 这一对。\n"
        L"  DirectShow 没有宿主进程：**滤镜只要注册了就在**，相机被打开时由消费进程\n"
        L"  （OBS / Chrome）当场加载我们那个 DLL。所以 dshow 后端下「停止」这件事\n"
        L"  没有对应的东西 —— 要它消失就 unregister。`vcamctl start` 在 dshow 下会\n"
        L"  明确这么说一句然后退出，而不是含糊地失败。\n"
        L"\n"
        L"典型流程（mf，Windows 11）：\n"
        L"  1. 用管理员身份的终端跑一次   vcamctl register\n"
        L"  2. 普通终端跑                 vcamctl start\n"
        L"  3. 另开一个窗口               vcamctl list        ← 看它有没有出现在系统里\n"
        L"  4. 打开「相机」App，切到 CamTransmitter，应该看到彩色条纹在动\n"
        L"  5. 回到第 2 步的窗口按 Ctrl+C\n"
        L"\n"
        L"典型流程（dshow，Windows 10）：\n"
        L"  1. 用管理员身份的终端跑一次   vcamctl register --backend dshow\n"
        L"  2. 在 OBS / Chrome / ffplay 里把摄像头选成 \"CamTransmitter\"\n"
        L"     （没有常驻进程要起：滤镜是那个应用自己加载的）\n"
        L"  3. 不出画面时先看日志（下面是哪个文件），第一行找 DllGetClassObject\n"
        L"     —— 有它说明应用真的加载过我们，问题在连接/媒体类型那一侧；\n"
        L"     没有它说明是注册表/位数那一侧。\n"
        L"\n"
        L"日志：%%ProgramData%%\\CamTransmitter\\vcam.log\n"
        L"  **两个后端写同一个文件。** MF 那个跑在 session 0 的 svchost 里；DShow 那个跑在\n"
        L"  消费进程里（OBS / Chrome / ffplay）。两边都附加不上调试器、看不到\n"
        L"  OutputDebugString，那个文件是它们唯一能说话的地方 —— 日志行开头带 dshow 的那\n"
        L"  些就是滤镜写的。出问题的第一步永远是看它。\n",
        kDefaultCameraName);
}

/// 从参数里取 `--key value`。找不到返回 false，`out` 不动。
bool TakeOption(int argc, wchar_t** argv, int* i, const wchar_t* key, std::wstring* out) {
    if (_wcsicmp(argv[*i], key) != 0) return false;
    if (*i + 1 >= argc) return false;
    *out = argv[++(*i)];
    return true;
}

/// 只认十进制数字。**不接受 `0x`、正负号、尾随垃圾** —— 和 `VcamConfig.cpp` 里
/// 那个 `ParseUint32` 一个口径。两处口径不一致的话，`vcamctl geometry 1920px` 会在
/// 这里被放行、在 DLL 那边被当成废值忽略，症状是「写了但没生效」。
bool ParseDec(const std::wstring& s, UINT32* out) {
    if (s.empty() || s.size() > 9) return false;  // 9 位十进制不会溢出 32 位
    UINT32 v = 0;
    for (const wchar_t c : s) {
        if (c < L'0' || c > L'9') return false;
        v = v * 10 + static_cast<UINT32>(c - L'0');
    }
    *out = v;
    return true;
}

/// 解析 `1920x1080`。`*` 也认（有人习惯这么写）。
/// 奇数不在这里拦 —— 由 `WriteVcamConfig` 统一抹平，免得两处各写一份规则。
bool ParseSize(const std::wstring& s, UINT32* w, UINT32* h) {
    const size_t x = s.find_first_of(L"xX*");
    if (x == std::wstring::npos || x == 0 || x + 1 >= s.size()) return false;
    return ParseDec(s.substr(0, x), w) && ParseDec(s.substr(x + 1), h);
}

bool ParseLifetime(const std::wstring& s, Lifetime* out) {
    if (_wcsicmp(s.c_str(), L"session") == 0) {
        *out = Lifetime::Session;
        return true;
    }
    if (_wcsicmp(s.c_str(), L"system") == 0) {
        *out = Lifetime::System;
        return true;
    }
    return false;
}

bool ParseAccess(const std::wstring& s, Access* out) {
    if (_wcsicmp(s.c_str(), L"user") == 0 || _wcsicmp(s.c_str(), L"currentuser") == 0) {
        *out = Access::CurrentUser;
        return true;
    }
    if (_wcsicmp(s.c_str(), L"all") == 0 || _wcsicmp(s.c_str(), L"allusers") == 0) {
        *out = Access::AllUsers;
        return true;
    }
    return false;
}

/// `--backend` 在命令行上的取值。
///
/// ★ `auto` **不是一个后端**（见 `Backend.h` 的 [ParseBackend]），它是两个不同的
///   **动作**，而且 register 和 unregister 上的含义还不一样：
///     * `register --backend auto`   → 按系统挑一个装上（和不写 `--backend` 同义）
///     * `unregister --backend auto` → **两个都卸**（幂等）
///   正因为它在两个动词下含义不同，它不能混进 `VcamBackend` 枚举里 ——
///   那样每处 `switch (backend)` 都要多一个「其实不是后端」的分支。
struct BackendChoice {
    /// 没写 `--backend`，或者写的就是 `auto`。
    bool autoPick = true;
    /// `autoPick` 为真时无意义。
    VcamBackend backend = VcamBackend::Mf;

    /// 对 `register` 而言：到底装哪个。
    VcamBackend Resolve() const { return autoPick ? DefaultBackendForThisSystem() : backend; }
    /// 对 `unregister` 而言：是不是「两个都卸」。
    bool IsBoth() const { return autoPick; }
};

bool ParseBackendChoice(const std::wstring& s, BackendChoice* out) {
    if (out == nullptr) return false;
    if (_wcsicmp(s.c_str(), L"auto") == 0) {
        *out = BackendChoice{};
        return true;
    }
    VcamBackend b = VcamBackend::Mf;
    if (!ParseBackend(s, &b)) return false;
    out->autoPick = false;
    out->backend = b;
    return true;
}

/// 系统里**当前**注册了哪些后端。`register` / `unregister` / `start` 都要问这件事。
///
/// 判据是**注册表**（`InprocServer32` 在不在），不是「DLL 文件在不在」——
/// 文件在而没注册等于没装，这正是 `register` 要修的那种状态。
std::vector<VcamBackend> RegisteredBackends() {
    std::vector<VcamBackend> found;
    for (const VcamBackend b : kBackends) {
        std::wstring path;
        if (SUCCEEDED(ReadRegisteredDllPath(b, &path))) found.push_back(b);
    }
    return found;
}

/// 卸一个后端。
///
/// 返回 `S_OK` = 确实卸掉了一个（或者清掉了半截的注册）；
/// 返回 **`S_FALSE` = 它本来就没注册，什么也没做**。
///
/// 为什么要把这两种成功分开：`register` 会顺手把另一个后端卸掉，而那时候
/// 「本来就没装」是**常态**（第一次装、或者反复装同一个后端）。不分开的话，
/// 每一次 register 都会印一行听起来像出了事的输出。
/// （同一个手法在 `RequestStop` 那里也用了。）
HRESULT UnregisterBackend(VcamBackend backend) {
    std::wstring registered;
    const bool half1 = SUCCEEDED(ReadRegisteredDllPath(backend, &registered));

    // 第二半（只有 DShow 有）。**必须单独问一次**：注册中途失败留下的状态正是
    // 「①好了②没好」或者反过来，而这两种都算「有东西要卸」。
    std::wstring instanceClsid;
    const bool half2 =
        (backend == VcamBackend::Dshow) && SUCCEEDED(ReadDshowDeviceInstance(&instanceClsid));

    if (!half1 && !half2) return S_FALSE;   // 干干净净，没什么可卸的

    if (half1) {
        const HRESULT hr = CallDllUnregisterServer(registered);
        // DLL 那侧成功就说明两半都摘了（它的 DllUnregisterServer 自己会做两半）。
        if (SUCCEEDED(hr)) return S_OK;
        // DLL 可能已经被删了 / 换了 / 加载不起来。**卸载不能因为文件没了就做不成**，
        // 落到下面手动清。
        wprintf(L"   （%ls 那边失败 hr=0x%08lX，改为直接清键）\n", BackendName(backend),
                (unsigned long)hr);
    }

    HRESULT hr = DeleteClsidKey(backend);
    // 两半**各自独立地卸** —— 只摘一半的结果是「CLSID 没了但设备还挂在类别里」，
    // 那会让枚举出来的设备一连就失败，比整个没装还难查。
    if (backend == VcamBackend::Dshow) {
        const HRESULT hrCat = DeleteDshowDeviceInstance();
        if (SUCCEEDED(hr) && FAILED(hrCat)) hr = hrCat;
    }
    return hr;
}

/// 没提权时统一从这里报错退出。
///
/// **刻意不自动 ShellExecute "runas" 弹 UAC**：那会让一个构建脚本里跑的命令
/// 突然弹一个系统级对话框，而且失败时的表现（UAC 被拒 / 用户点了否）
/// 和「注册表写不进去」又长得一样。权限这件事必须由人来决定什么时候申请。
///
/// ★ 提示里要**原样带上用户敲的那一整条命令**，不能只印 `vcamctl register`：
///   他敲的是 `register --backend dshow`，而在一台 Win11 上裸的 `register`
///   挑的是 **MF**（另一个后端）。照提示跑一遍，装出来的是别的东西，
///   而屏幕上每一个字看起来都像成功了。
int NeedElevation(int argc, wchar_t** argv) {
    fwprintf(stderr,
             L"× `%ls` 要写 HKLM\\SOFTWARE\\Classes\\CLSID，必须提权。\n"
             L"  当前进程没有提权。（不是要写 HKCU —— Frame Server 以\n"
             L"  NT AUTHORITY\\LocalService 跑，它根本看不见交互用户的 HKCU。）\n"
             L"\n"
             L"  开一个**管理员**终端再跑一次：\n"
             L"      vcamctl",
             argv[1]);
    for (int i = 1; i < argc; ++i) {
        // 带空格的参数（`--dll C:\Program Files\...`）要加引号，
        // 不然那条「可以直接粘回去」的命令粘回去就是错的。
        const bool quoted = (wcschr(argv[i], L' ') != nullptr);
        fwprintf(stderr, quoted ? L" \"%ls\"" : L" %ls", argv[i]);
    }
    fwprintf(stderr, L"\n");
    return 3;
}

// ---------------------------------------------------------------------------

int DoRegister(int argc, wchar_t** argv) {
    if (!IsProcessElevated()) return NeedElevation(argc, argv);

    std::wstring src;
    BackendChoice choice;
    std::wstring backendArg;
    bool backendGiven = false;

    for (int i = 2; i < argc; ++i) {
        if (TakeOption(argc, argv, &i, L"--dll", &src)) continue;
        if (TakeOption(argc, argv, &i, L"--backend", &backendArg)) {
            if (!ParseBackendChoice(backendArg, &choice)) {
                fwprintf(stderr, L"× --backend 只认 mf、dshow 或 auto，给的是 %ls\n",
                         backendArg.c_str());
                return 2;
            }
            backendGiven = true;
            continue;
        }
        fwprintf(stderr, L"× 不认识的参数：%ls\n", argv[i]);
        return 2;
    }

    const VcamBackend backend = choice.Resolve();
    // 把「为什么是它」说出来。用户在一台 Win11 上看到默认装了 dshow（或者反过来）
    // 而不说原因的话，只能靠猜 —— 而这里恰好有一个确定的原因。
    if (!backendGiven || choice.autoPick) {
        wprintf(L"后端：%ls（按系统挑的，build %lu；要换用 --backend）\n",
                BackendName(backend), (unsigned long)SystemBuildNumber());
    } else {
        wprintf(L"后端：%ls（显式指定）\n", BackendName(backend));
        if (backend == VcamBackend::Dshow && IsWindows11OrGreater()) {
            // 不拦，只说清楚。老应用只按 DirectShow 枚举是个真实的用例。
            wprintf(L"  ! 这台机器是 Windows 11 —— MF 才是原生那条路（系统设置和相机 App\n"
                    L"    都只认它）。选 dshow 是对的，如果你想的是「让老应用也能用」。\n");
        }
        if (backend == VcamBackend::Mf && !IsWindows11OrGreater()) {
            wprintf(L"  ! 这台机器是 Windows 10，MF 没有软件摄像头源（MFCreateVirtualCamera\n"
                    L"    是 Win11 才有的）。装下去也不会出现 —— 大概率你要的是 dshow。\n");
        }
    }

    if (src.empty()) {
        // 默认就在自己旁边。三个工程的 OutDir 是同一个，构建完 DLL 和 vcamctl
        // 确实躺在一个目录里。文件名按后端定 —— 两个 DLL 名字不同。
        wchar_t self[MAX_PATH] = {};
        if (GetModuleFileNameW(nullptr, self, MAX_PATH) == 0) return 1;
        std::wstring p(self);
        const size_t slash = p.find_last_of(L'\\');
        if (slash == std::wstring::npos) return 1;
        src = p.substr(0, slash) + L"\\" + BackendDllFileName(backend);
    }

    if (GetFileAttributesW(src.c_str()) == INVALID_FILE_ATTRIBUTES) {
        fwprintf(stderr,
                 L"× 找不到要装的 DLL：%ls\n"
                 L"  先构建：build-native.cmd\n"
                 L"  或者显式指定：vcamctl register --backend %ls --dll <路径>\n",
                 src.c_str(), BackendName(backend));
        return 1;
    }

    wprintf(L"1) 装 DLL\n");
    std::wstring installed;
    HRESULT hr = InstallDll(src, backend, &installed);
    if (FAILED(hr)) {
        fwprintf(stderr, L"× 复制到 %ls 失败 hr=0x%08lX（GetLastError=%lu）\n",
                 InstallDir().c_str(), (unsigned long)hr, GetLastError());
        return 1;
    }
    wprintf(L"   %ls\n   -> %ls\n", src.c_str(), installed.c_str());

    wprintf(L"2) 建日志目录（给 LocalService 和交互用户都留写权限）\n");
    hr = EnsureDirectory(LogDir(), /*grantUsersWrite=*/true);
    if (FAILED(hr)) {
        // 日志目录建不起来不该拦住注册 —— 摄像头能不能出来和它无关，
        // 只是出问题时会瞎。所以这里是警告不是失败。
        fwprintf(stderr, L"   ! 没设成 ACL，hr=0x%08lX。摄像头还能用，但出问题时日志可能写不进去。\n",
                 (unsigned long)hr);
    } else {
        wprintf(L"   %ls\n", LogDir().c_str());
    }

    // 已有的文件要单独补一次 ACL —— 见 EnsureFileAcl 的注释。
    // 失败同样只是警告：文件写不进去不影响摄像头能不能出来。
    const std::wstring logFile = LogDir() + L"\\vcam.log";
    hr = EnsureFileAcl(logFile);
    if (FAILED(hr)) {
        fwprintf(stderr,
                 L"   ! 已有日志文件 %ls 的权限没改成，hr=0x%08lX。\n"
                 L"     Frame Server（LocalService）可能写不进去，删掉那个文件再跑一次 register 即可。\n",
                 logFile.c_str(), (unsigned long)hr);
    }

    // 几何尺寸的配置文件：**只在不存在的时候**建一份缺省的。
    //
    // 绝不覆盖已有的：register 是「装一遍」，不是「恢复出厂设置」。把用户调好的尺寸
    // 重置掉是那种当场没人发现、过几天才有人问「怎么糊了」的错。
    const std::wstring cfgFile = vcam::VcamConfigPath();
    if (GetFileAttributesW(cfgFile.c_str()) == INVALID_FILE_ATTRIBUTES) {
        const vcam::VcamGeometry d;  // 成员初值就是缺省值
        hr = vcam::WriteVcamConfig(d.width, d.height, d.fps);
        if (FAILED(hr)) {
            // 建不出来只是警告：DLL 读不到配置就回落缺省值，画面照样有。
            fwprintf(stderr, L"   ! 缺省配置没建起来（%ls），hr=0x%08lX。DLL 会回落缺省值。\n",
                     cfgFile.c_str(), (unsigned long)hr);
        } else {
            wprintf(L"   %ls（缺省 %ux%u@%u，用 vcamctl geometry 改）\n", cfgFile.c_str(),
                    d.width, d.height, d.fps);
        }
    } else {
        // 存在的话补一次 ACL —— 理由和上面日志文件那条完全一样（ACL 在建文件那一刻
        // 继承下来，之后改目录不影响它）。
        hr = EnsureFileAcl(cfgFile);
        if (FAILED(hr)) {
            fwprintf(stderr,
                     L"   ! 已有配置文件 %ls 的权限没改成，hr=0x%08lX。\n"
                     L"     多半还能用（管理员写得进去），但普通用户可能改不了。\n",
                     cfgFile.c_str(), (unsigned long)hr);
        } else {
            wprintf(L"   %ls（已有，保留）\n", cfgFile.c_str());
        }
    }

    wprintf(L"3) 写注册表（由 DLL 自己的 DllRegisterServer 决定写成什么样）\n");
    hr = CallDllRegisterServer(installed);
    if (FAILED(hr)) {
        fwprintf(stderr, L"× DllRegisterServer 失败 hr=0x%08lX\n", (unsigned long)hr);
        return 1;
    }

    // ★ 读回来验一遍。不验的话，「注册成功」这句话只是我们自己的信念 ——
    //   而写 HKCU 而不是 HKLM、或者路径被 ExpandEnvironmentStrings 之类的东西
    //   改掉，都会在很久以后才以一个完全无关的症状暴露出来。
    wprintf(L"4) 读回验证（注册分两半，缺一不可）\n");
    std::wstring readBack;
    hr = ReadRegisteredDllPath(backend, &readBack);
    if (FAILED(hr)) {
        fwprintf(stderr, L"× 注册完却读不回来 hr=0x%08lX —— 注册表写入没生效\n", (unsigned long)hr);
        return 1;
    }
    if (_wcsicmp(readBack.c_str(), installed.c_str()) != 0) {
        fwprintf(stderr, L"× 读回来的是 %ls，写进去的是 %ls\n", readBack.c_str(), installed.c_str());
        return 1;
    }
    wprintf(L"   ① HKLM\\SOFTWARE\\Classes\\CLSID\\%ls\\InprocServer32\n",
            ClsidString(backend).c_str());
    wprintf(L"      = %ls\n", readBack.c_str());

    if (backend == VcamBackend::Dshow) {
        // ★ 第二半只有 DShow 有，而**设备枚举只看这一半**。
        //   只验①就报「注册完成」，在①对了②错了的情况下会把人送上「DLL 路径不对」
        //   那条错路 —— 那是最费时间的一种失败。
        std::wstring instanceClsid;
        hr = ReadDshowDeviceInstance(&instanceClsid);
        if (FAILED(hr)) {
            fwprintf(stderr,
                     L"× 设备类别那一半没写进去 hr=0x%08lX —— **应用列表里不会出现这个设备**。\n"
                     L"  （DLL 已经装好、CoCreateInstance 也能找到它，就差枚举这一步。）\n"
                     L"  常见原因：quartz.dll 不可用、或者 DLL 的 RegisterDeviceCategory 失败，\n"
                     L"  看 %%ProgramData%%\\CamTransmitter\\vcam.log 里 RegisterDeviceCategory 那一行。\n",
                     (unsigned long)hr);
            return 1;
        }
        // 值可能是带花括号的大写或小写形式，直接做不区分大小写的比较。
        if (_wcsicmp(instanceClsid.c_str(), ClsidString(VcamBackend::Dshow).c_str()) != 0) {
            fwprintf(stderr, L"× 设备类别指向的是 %ls，应当是 %ls\n", instanceClsid.c_str(),
                     ClsidString(VcamBackend::Dshow).c_str());
            return 1;
        }
        wprintf(L"   ② HKLM\\SOFTWARE\\Classes\\CLSID\\{860BB310-5D01-11D0-BD3B-00A0C911CE86}\n"
                L"      \\Instance\\%ls\\CLSID = %ls   ← 设备枚举看的就是这一栏\n",
                vcam::kDshowFilterName, instanceClsid.c_str());
    }

    // ★★ 5) 把**另一个**后端卸掉。系统里同时只留一个 CamTransmitter。
    //
    //   为什么必须做而不是提醒一句：Win11 上两个后端能同时注册成功，于是
    //   设备列表里出现**两个同名的 CamTransmitter**，而写方只会往一个段里发帧 ——
    //   用户随手选的那个多半是没画面的那个，而且看起来像「有时好有时坏」。
    //
    //   顺序是**先装后卸**，不是反的：中途失败留下的状态是「两个都在」，
    //   比「一个都没有」好 —— 前者至少还能用，而且 `unregister` 一条命令就能收拾。
    wprintf(L"5) 卸掉另一个后端（系统里同时只留一个 CamTransmitter）\n");
    for (const VcamBackend other : kBackends) {
        if (other == backend) continue;
        // S_FALSE = 本来就没装。那是常态，别印一行听起来像出了事的输出。
        if (UnregisterBackend(other) == S_OK) {
            wprintf(L"   已卸掉 %ls（两个同名的 CamTransmitter 会让用户选中没画面的那个）\n",
                    BackendName(other));
        } else {
            wprintf(L"   %ls 本来就没装\n", BackendName(other));
        }
    }

    if (backend == VcamBackend::Dshow) {
        // ★ 这里要印的是 **FriendlyName**，不是 `kDshowFilterName`。
        //   两个名字各管一头：`kDshowFilterName`（"CamTransmitter"）是**设备类别下的实例名**，
        //   只在注册表里、只有 unregister 认它；用户在各种应用的下拉列表里看到的是
        //   FriendlyName。印错那个的后果是用户照着找一个「CamTransmitter」而列表里
        //   只有「CamTransmitter Virtual Camera (DirectShow)」—— 他会以为没装上。
        //   （实测：`ffmpeg -f dshow -i video="CamTransmitter"` 直接报
        //   "Could not find video device with name [CamTransmitter]"。）
        wprintf(L"\n√ 注册完成（DirectShow）。没有常驻进程要起 —— 直接在 OBS / Chrome /\n"
                L"  ffplay 里把摄像头选成 \"%ls\"。\n", vcam::kDshowFilterFriendlyName);
        wprintf(L"  验一遍枚举（不提权，几秒钟）：\n");
        wprintf(L"      \"%%ProgramFiles%%\\...\\ffmpeg.exe\" -f dshow -list_devices true -i dummy\n");
        wprintf(L"  或者先离线压一遍滤镜本身：vcamctl dshow-selftest\n");
    } else {
        wprintf(L"\n√ 注册完成（Media Foundation）。下一步：vcamctl start\n");
    }
    return 0;
}

int DoUnregister(int argc, wchar_t** argv) {
    BackendChoice choice;
    std::wstring backendArg;
    bool backendGiven = false;

    for (int i = 2; i < argc; ++i) {
        if (TakeOption(argc, argv, &i, L"--backend", &backendArg)) {
            if (!ParseBackendChoice(backendArg, &choice)) {
                fwprintf(stderr, L"× --backend 只认 mf、dshow 或 auto，给的是 %ls\n",
                         backendArg.c_str());
                return 2;
            }
            backendGiven = true;
            continue;
        }
        fwprintf(stderr, L"× 不认识的参数：%ls\n", argv[i]);
        return 2;
    }
    if (!IsProcessElevated()) return NeedElevation(argc, argv);

    // 默认（和不写 `--backend`）就是**两个都卸**。卸载这一侧的不对称是刻意的：
    // 这里 `auto` 的含义和 register 上不一样（那边是「按系统挑一个装」），
    // 因为「我到底装了哪个」是用户可能已经忘了的事，而幂等地全清一定是他想要的。
    const bool both = !backendGiven || choice.IsBoth();
    if (both) wprintf(L"后端：两个都卸（幂等；只卸一个用 --backend mf|dshow）\n");

    int step = 1;
    bool anythingRemoved = false;
    for (const VcamBackend backend : kBackends) {
        if (!both && backend != choice.backend) continue;

        wprintf(L"%d) 卸 %ls\n", step++, BackendName(backend));
        const HRESULT hr = UnregisterBackend(backend);
        if (hr == S_OK) {
            anythingRemoved = true;
        } else if (hr == S_FALSE) {
            wprintf(L"   本来就没注册\n");
        } else {
            fwprintf(stderr, L"× 卸载失败 hr=0x%08lX\n", (unsigned long)hr);
            return 1;
        }
    }

    // ★ 读回验证：**两半都要验**，而且**每个后端各自独立地验**。
    //   只验「DLL 路径读不回来」会漏掉 DShow 的设备类别那一半 ——
    //   那半留着的结果是「应用列表里还有一个 CamTransmitter，一连就失败」，
    //   比整个没装还难查，而 `unregister` 正是唯一能收拾它的命令。
    wprintf(L"%d) 读回验证\n", step);
    for (const VcamBackend backend : kBackends) {
        if (!both && backend != choice.backend) continue;

        std::wstring readBack;
        if (SUCCEEDED(ReadRegisteredDllPath(backend, &readBack))) {
            fwprintf(stderr, L"× %ls 的 InprocServer32 还在：%ls\n", BackendName(backend),
                     readBack.c_str());
            return 1;
        }
        if (backend == VcamBackend::Dshow) {
            std::wstring instanceClsid;
            if (SUCCEEDED(ReadDshowDeviceInstance(&instanceClsid))) {
                fwprintf(stderr,
                         L"× %ls 的设备类别那一半还在（Instance\\%ls\\CLSID = %ls）——\n"
                         L"  应用列表里那个设备还在，一连就会失败。\n",
                         BackendName(backend), vcam::kDshowFilterName, instanceClsid.c_str());
                return 1;
            }
            wprintf(L"   %ls：注册表两半都干净了\n", BackendName(backend));
        } else {
            wprintf(L"   %ls：CLSID 键已不存在\n", BackendName(backend));
        }
    }

    // DLL 文件**故意不删**。删文件是不可逆的，而且当前可能还有进程加载着它
    // （正在跑着的摄像头、或者开着它的 DShow 滤镜的消费应用），删不掉还会留下
    // 一个半吊子状态。
    wprintf(L"\n√ 注册已清除%ls。\n", anythingRemoved ? L"" : L"（本来就没有可清的）");
    wprintf(L"  DLL 还在原处，要删自己删：\n");
    for (const VcamBackend backend : kBackends) {
        if (!both && backend != choice.backend) continue;
        wprintf(L"    %ls\n", InstalledDllPath(backend).c_str());
    }
    return 0;
}

int DoStart(int argc, wchar_t** argv) {
    std::wstring name = kDefaultCameraName;
    Lifetime lifetime = Lifetime::Session;
    Access access = Access::CurrentUser;
    StartProbe probe;

    for (int i = 2; i < argc; ++i) {
        // 无值的实验开关先认。**不能另起一个循环来认它们** —— 那样它们会被
        // 这个循环再看到一次、然后当成「不认识的参数」，一眼看上去像是命令
        // 写错了。无值开关和带值开关共用一个循环，判断顺序就是这里的契约。
        const wchar_t* bare = argv[i];
        if (_wcsicmp(bare, L"--no-callback") == 0) {
            probe.listenEvents = false;
            continue;
        }
        if (_wcsicmp(bare, L"--mark-isvirtualcamera") == 0) {
            probe.markIsVirtualCamera = true;
            continue;
        }
        if (_wcsicmp(bare, L"--device-source-info") == 0) {
            probe.addDeviceSourceInfo = true;
            continue;
        }
        if (_wcsicmp(bare, L"--hold-source") == 0) {
            probe.holdMediaSource = true;
            continue;
        }
        if (_wcsicmp(bare, L"--no-props") == 0) {
            probe.dumpInterfaceProperties = false;
            continue;
        }

        std::wstring v;
        if (TakeOption(argc, argv, &i, L"--name", &v)) {
            if (v.empty()) {
                fwprintf(stderr, L"× --name 不能是空的\n");
                return 2;
            }
            name = v;
            continue;
        }
        if (TakeOption(argc, argv, &i, L"--lifetime", &v)) {
            if (!ParseLifetime(v, &lifetime)) {
                fwprintf(stderr, L"× --lifetime 只认 session 或 system，给的是 %ls\n", v.c_str());
                return 2;
            }
            continue;
        }
        if (TakeOption(argc, argv, &i, L"--access", &v)) {
            if (!ParseAccess(v, &access)) {
                fwprintf(stderr, L"× --access 只认 user 或 all，给的是 %ls\n", v.c_str());
                return 2;
            }
            continue;
        }
        fwprintf(stderr, L"× 不认识的参数：%ls\n", argv[i]);
        return 2;
    }

    // ★ 后端的检查放在**参数解析之后**：`vcamctl start --bogus` 应当报「不认识的
    //   参数」，而不是先被后端那套话挡住 —— 后者会让人以为参数是对的。
    const std::vector<VcamBackend> registered = RegisteredBackends();
    const bool mfRegistered =
        std::find(registered.begin(), registered.end(), VcamBackend::Mf) != registered.end();
    const bool dshowRegistered =
        std::find(registered.begin(), registered.end(), VcamBackend::Dshow) != registered.end();

    if (!mfRegistered) {
        // 「没有常驻进程要起」**不是错误**，所以退出码 0。
        // 含糊地失败（或者更糟：去 CoCreateInstance 一个没注册的 CLSID 然后报
        // 一个看不懂的 hr）是这一整个工具最想避免的那种输出。
        if (dshowRegistered) {
            wprintf(L"DirectShow 后端不需要常驻进程，`start` 没有东西可起。\n"
                    L"\n"
                    L"  为什么：MF 的虚拟摄像头就是 `vcamctl start` 起的那个进程，它活着设备才在；\n"
                    L"  而 DirectShow 滤镜**只要注册了就在** —— 相机被打开时由消费进程\n"
                    L"  （OBS / Chrome / ffplay）当场加载那份 DLL。所以没有「开始/停止」这一对。\n"
                    L"\n"
                    L"  接下来：在那个应用的摄像头列表里选 \"%ls\" 就行。\n"
                    L"  要它从列表里消失，用 `vcamctl unregister --backend dshow`。\n",
                    // 同上：**FriendlyName** 才是列表里显示的那个（实例名只在注册表里）。
                    vcam::kDshowFilterFriendlyName);
            return 0;
        }
        fwprintf(stderr,
                 L"× 两个后端都没注册，`start` 没法开始。\n"
                 L"  先装一个（要提权）：vcamctl register [--backend mf|dshow]\n");
        return 1;
    }
    if (dshowRegistered) {
        // 两个都在 = `register` 中途失败留下的状态（正常流程装完会把另一个卸掉）。
        // 这一句必须说出来：接下来跑起来的是 MF 那个，但设备列表里还有一个同名的
        // DShow 设备，用户选中它的话看到的是另一条路。
        wprintf(L"! 系统里**两个后端都注册着**（正常流程装完只该留一个）。\n"
                L"  这一趟起的是 MF 那个；设备列表里可能还有一个同名的 DirectShow 设备。\n"
                L"  收拾：vcamctl register --backend mf\n\n");
    }

    if (lifetime == Lifetime::System) {
        wprintf(L"! --lifetime system：摄像头会跨重启留下，而且不随进程退出消失。\n");
        wprintf(L"  清理办法见计划里那条「System 生命周期不做」—— 现在是给你手动试的。\n\n");
    }

    const HRESULT hr = RunSession(name, lifetime, access, probe);
    if (FAILED(hr)) {
        fwprintf(stderr, L"\n× 没能起来 hr=0x%08lX\n", (unsigned long)hr);
        return 1;
    }
    return 0;
}

int DoStop(int argc, wchar_t** argv) {
    if (argc > 2) {
        fwprintf(stderr, L"× stop 不接受参数\n");
        return 2;
    }

    // dshow 后端下的「停止」没有对应的东西（见 PrintUsage 里那段）。
    // **刻意在 RequestStop 之前说**，否则输出会是「没有找到在等停止信号的 start」，
    // 而那句话听起来像「start 没跑起来」，实际是「这个后端压根没有 start」。
    const std::vector<VcamBackend> registered = RegisteredBackends();
    const bool mfRegistered =
        std::find(registered.begin(), registered.end(), VcamBackend::Mf) != registered.end();
    if (!mfRegistered &&
        std::find(registered.begin(), registered.end(), VcamBackend::Dshow) != registered.end()) {
        wprintf(L"DirectShow 后端没有常驻进程，`stop` 没有东西可停。\n"
                L"  要它从应用的摄像头列表里消失：vcamctl unregister --backend dshow\n");
        // 退出码 4 = 「我说了，但没人在听」，和下面那条 MF 路径语义一致。
        return 4;
    }

    // S_FALSE = 没人在等。那不是命令本身出错，但**必须让退出码体现出来**，
    // 否则脚本里 `vcamctl stop && ...` 会以为停成功了。
    const HRESULT hr = RequestStop();
    return hr == S_OK ? 0 : 4;
}

int DoList(int argc, wchar_t** argv) {
    if (argc > 2) {
        fwprintf(stderr, L"× list 不接受参数\n");
        return 2;
    }
    // ★ 两条枚举路都走，因为**它们看见的是不同的东西**，而「摄像头没出现」
    //   这个症状下第一个要回答的问题正是「哪一侧没有」。
    //   MF 那侧（MFEnumDeviceSources）只有 Win11 上的 MF 虚拟摄像头会出现在里面；
    //   DShow 那侧（ICreateDevEnum + CLSID_VideoInputDeviceCategory）里是
    //   OBS / Chrome / ffmpeg 看到的那份名单。同一个 CamTransmitter 装到哪个后端，
    //   就只会在对应的那一份里出现。
    HRESULT hr = ListCameras();
    wprintf(L"\n");
    const HRESULT hrDshow = ListDshowCameras();
    if (FAILED(hr)) hr = hrDshow;
    return SUCCEEDED(hr) ? 0 : 1;
}

/// 读 / 写虚拟摄像头对外声明的几何尺寸。
///
/// 为什么要有这个命令：几何尺寸是机器级配置，存在 `%ProgramData%\CamTransmitter\vcamrc`。
/// **它不需要提权**（那个目录的 DACL 已经给了 BU 读写，是 `vcamctl register` 建的），
/// 所以这里没有 `NeedElevation` —— 手改也行，但手改的话 clamp 规则就只有 DLL 那边一份，
/// 而「写进去一个没生效的值」这个症状太难查了，不如给一条会验的路。
int DoGeometry(int argc, wchar_t** argv) {
    // 单独 using 这几个常量，而不是 `using namespace vcam` —— 两边都有 Vcam 开头的
    // 名字，整个命名空间拉进来容易撞出看不懂的歧义报错。using 声明没有那个风险。
    using vcam::kMaxFps;
    using vcam::kMaxHeight;
    using vcam::kMaxWidth;
    using vcam::kMinDimension;

    bool haveSize = false;
    bool haveFps = false;
    UINT32 w = 0, h = 0, fps = 0;

    for (int i = 2; i < argc; ++i) {
        std::wstring v;
        if (TakeOption(argc, argv, &i, L"--fps", &v)) {
            if (!ParseDec(v, &fps)) {
                fwprintf(stderr, L"× --fps 要一个十进制整数，给的是 %ls\n", v.c_str());
                return 2;
            }
            haveFps = true;
            continue;
        }
        // 位置参数按「想写尺寸」处理，好让 `geometry 1920*` 报的是尺寸写错了，
        // 而不是含糊的「不认识的参数」。带 `-` 的留给上面的选项分支。
        if (!haveSize && argv[i][0] != L'-') {
            if (!ParseSize(argv[i], &w, &h)) {
                fwprintf(stderr, L"× 尺寸要写成 <宽>x<高>，比如 1920x1080；给的是 %ls\n", argv[i]);
                return 2;
            }
            haveSize = true;
            continue;
        }
        fwprintf(stderr, L"× 不认识的参数：%ls\n", argv[i]);
        return 2;
    }

    const vcam::VcamGeometry cur = vcam::ReadVcamConfig();

    if (!haveSize && !haveFps) {
        wprintf(L"配置文件：%ls\n", vcam::VcamConfigPath().c_str());
        wprintf(L"  状态：%ls\n", cur.fromFile ? L"读到了" : L"不存在，用的是缺省值");
        if (cur.fromFile && cur.adjusted) {
            // 这一句很有用：手改过的文件里最常见的错就是写了个奇数或者超范围的值，
            // 而规整是**静默**的 —— 不说的话用户会以为自己写的就是生效值。
            wprintf(L"  ！文件里有值超出范围或写错了，读取时被规整过 —— 下面是规整后的结果\n");
        }
        wprintf(L"生效几何：%ux%u @ %u fps\n", cur.width, cur.height, cur.fps);
        wprintf(L"\n合法范围：宽高 %u~%u x %u~%u（奇数会被抹平成偶数），帧率 1~%u\n",
                kMinDimension, kMaxWidth, kMinDimension, kMaxHeight, kMaxFps);
        wprintf(L"改法：vcamctl geometry <宽>x<高> [--fps N]\n");
        return 0;
    }

    if (!haveSize) {
        w = cur.width;
        h = cur.height;
    }
    if (!haveFps) fps = cur.fps;

    const HRESULT hr = vcam::WriteVcamConfig(w, h, fps);
    if (FAILED(hr)) {
        fwprintf(stderr, L"× 写 %ls 失败 hr=0x%08lX（GetLastError=%lu）\n",
                 vcam::VcamConfigPath().c_str(), (unsigned long)hr, GetLastError());
        return 1;
    }

    // ★ 读回来验一遍。和 register 那边一个道理：不验的话「配置写好了」只是我们
    //   自己的信念。而且这里读的是**DLL 用的同一份实现**，所以「写进去 1921、
    //   读回来 1920」这种事会当场露出来，而不是等到重开相机发现没生效才怀疑。
    const vcam::VcamGeometry after = vcam::ReadVcamConfig();
    if (!after.fromFile) {
        fwprintf(stderr, L"× 刚写完却读不回来：%ls\n", vcam::VcamConfigPath().c_str());
        return 1;
    }

    wprintf(L"%ls\n  现在写的是 %ux%u @ %u fps\n", vcam::VcamConfigPath().c_str(), after.width,
            after.height, after.fps);
    if (after.width != w || after.height != h) {
        wprintf(L"  ！尺寸被规整成 %ux%u（合法范围 %u~%u x %u~%u，奇数抹平成偶数）\n", after.width,
                after.height, kMinDimension, kMaxWidth, kMinDimension, kMaxHeight);
    }
    if (after.fps != fps) {
        wprintf(L"  ！帧率被规整成 %u（1~%u；对外发布的相机 profile 只声明到 %u）\n", after.fps,
                kMaxFps, kMaxFps);
    }

    wprintf(L"\n√ 配置已写入。**要重开相机才生效** —— 媒体类型是源初始化的时候协商的。\n");
    if (haveSize) {
        wprintf(L"  PC 客户端下次发布时会按新尺寸发；手机推流的分辨率不受影响。\n");
    }
    return 0;
}

int DoSelfTest(int argc, wchar_t** argv) {
    std::wstring dll;
    for (int i = 2; i < argc; ++i) {
        if (TakeOption(argc, argv, &i, L"--dll", &dll)) continue;
        fwprintf(stderr, L"× 不认识的参数：%ls\n", argv[i]);
        return 2;
    }
    const HRESULT hr = RunSelfTest(dll);
    return SUCCEEDED(hr) ? 0 : 1;
}

int DoDshowSelfTest(int argc, wchar_t** argv) {
    std::wstring dll;
    bool slow = false;
    for (int i = 2; i < argc; ++i) {
        if (TakeOption(argc, argv, &i, L"--dll", &dll)) continue;
        if (_wcsicmp(argv[i], L"--slow") == 0) {
            slow = true;
            continue;
        }
        fwprintf(stderr, L"× 不认识的参数：%ls\n", argv[i]);
        return 2;
    }
    const HRESULT hr = RunDshowSelfTest(dll, slow);
    return SUCCEEDED(hr) ? 0 : 1;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    // 这一行不是可选的。
    //
    // 输出里全是中文，而 UCRT 的 wprintf 在**输出被重定向/进管道**时，
    // 走的是「宽字符按当前 locale 转窄字符」那条路。默认 locale 是 "C"，
    // 它编码不了任何非 ASCII —— 一旦碰到中文字符，整个 wprintf 直接放弃，
    // 只把它之前已经写出去的部分留下。
    //
    // 症状非常迷惑：在真实控制台里一切正常（那条路是 WriteConsoleW，
    // 宽字符原样送进去），但 `vcamctl --help > log.txt` 只剩 "vcamctl "
    // 四个词，后面全没了，而且**没有任何报错**。
    //
    // ".UTF-8" 让转换目标变成 UTF-8，重定向时输出就是合法 UTF-8 文本。
    // 控制台那条路不受影响。Windows 10 1803+ 才支持这个 locale 名字，
    // 而虚拟摄像头本身要求 Windows 11，所以这里不需要回退分支。
    setlocale(LC_ALL, ".UTF-8");

    // stdout 不缓冲。这个工具是个诊断工具，它的输出价值在于「崩之前走到哪一步了」——
    // 而全缓冲的 stdout 在进程异常终止时会把整段输出丢掉，只剩 stderr 上那几行。
    // （这不是假设：DLL 里那次中文 fastfail 就是这么表现的，stdout 一个字没留下。）
    setvbuf(stdout, nullptr, _IONBF, 0);

    if (argc < 2) {
        PrintUsage();
        return 2;
    }

    const std::wstring verb = argv[1];
    if (verb == L"--help" || verb == L"-h" || verb == L"/?" || verb == L"help") {
        PrintUsage();
        return 0;
    }

    // COM 用 MTA：这些都是短命的一次性调用，没有需要消息泵的窗口。
    // 已经被初始化成别的模式不算错误（RPC_E_CHANGED_MODE），继续跑。
    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    // MFStartup 是必需的：MFCreateAttributes / MFCreateVirtualCamera /
    // MFEnumDeviceSources 都要求 MF 平台已经起来。没起来的话它们返回 MF_E_NOT_INITIALIZED，
    // 那个错误号和「虚拟摄像头不支持」混在一起很难分辨。
    const HRESULT hrMf = MFStartup(MF_VERSION, MFSTARTUP_FULL);

    int rc = 1;
    if (FAILED(hrMf)) {
        fwprintf(stderr, L"× MFStartup 失败 hr=0x%08lX\n", (unsigned long)hrMf);
    } else if (verb == L"register") {
        rc = DoRegister(argc, argv);
    } else if (verb == L"unregister") {
        rc = DoUnregister(argc, argv);
    } else if (verb == L"start") {
        rc = DoStart(argc, argv);
    } else if (verb == L"stop") {
        rc = DoStop(argc, argv);
    } else if (verb == L"list") {
        rc = DoList(argc, argv);
    } else if (verb == L"geometry") {
        rc = DoGeometry(argc, argv);
    } else if (verb == L"selftest") {
        rc = DoSelfTest(argc, argv);
    } else if (verb == L"dshow-selftest") {
        rc = DoDshowSelfTest(argc, argv);
    } else {
        fwprintf(stderr, L"× 不认识的命令：%ls\n\n", verb.c_str());
        PrintUsage();
        rc = 2;
    }

    if (SUCCEEDED(hrMf)) MFShutdown();
    if (SUCCEEDED(hrCom)) CoUninitialize();
    return rc;
}
